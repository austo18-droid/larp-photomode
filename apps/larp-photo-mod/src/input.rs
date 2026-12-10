//! Input: Larp reads pads through SDL3 when `SDL3.dll` is beside it (the
//! DualSense and DualShock), else with `XInputGetState`, and keys with
//! `GetAsyncKeyState`. XInput and the keys go through larp.exe's import
//! table; SDL's functions Larp keeps in a table of its own, found in
//! memory (see [`wrap_sdl_table`]), whose `SDL_GetGamepadButton` and
//! `SDL_GetGamepadAxis` are pointed at ours. Those record what Larp reads
//! (photo mode's view of the pad) and, while photo mode takes the input,
//! give Larp an idle pad. (Wrapping `GetProcAddress` instead hid the pad
//! from Menyoo, which hooks SDL through it too.) A thread of ours runs photo mode's input
//! about 125 times a second.

use std::ffi::{c_int, c_void};
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::System::Threading::GetCurrentProcessId;
use windows::Win32::UI::Input::KeyboardAndMouse::GetAsyncKeyState;
use windows::Win32::UI::Input::XboxController::{XINPUT_GAMEPAD, XINPUT_STATE, XInputGetState};
use windows::Win32::UI::WindowsAndMessaging::{GetForegroundWindow, GetWindowThreadProcessId};

use crate::log;

static XINPUT: AtomicUsize = AtomicUsize::new(0);
static KEYSTATE: AtomicUsize = AtomicUsize::new(0);
/// Photo mode takes the input.
static BLOCK: AtomicBool = AtomicBool::new(false);

type XInputFn = unsafe extern "system" fn(u32, *mut XINPUT_STATE) -> u32;
type KeyFn = unsafe extern "system" fn(i32) -> i16;

unsafe extern "system" fn xinput_real(slot: u32, state: *mut XINPUT_STATE) -> u32 {
    unsafe { XInputGetState(slot, state) }
}
unsafe extern "system" fn key_real(vk: i32) -> i16 {
    unsafe { GetAsyncKeyState(vk) }
}

fn xinput() -> XInputFn {
    match XINPUT.load(Ordering::Acquire) {
        0 => xinput_real,
        // SAFETY: the import table's entry as it was: XInputGetState or a wrapper of it.
        f => unsafe { std::mem::transmute::<usize, XInputFn>(f) },
    }
}
fn keystate() -> KeyFn {
    match KEYSTATE.load(Ordering::Acquire) {
        0 => key_real,
        // SAFETY: as above, for GetAsyncKeyState.
        f => unsafe { std::mem::transmute::<usize, KeyFn>(f) },
    }
}

unsafe extern "system" fn xinput_hook(slot: u32, state: *mut XINPUT_STATE) -> u32 {
    let r = unsafe { xinput()(slot, state) };
    if r == 0 && BLOCK.load(Ordering::Relaxed) && !state.is_null() {
        // The packet number stays, so the pad stays connected; at rest.
        unsafe { (*state).Gamepad = XINPUT_GAMEPAD::default() };
    }
    r
}

static SDL_BUTTON: AtomicUsize = AtomicUsize::new(0);
static SDL_AXIS: AtomicUsize = AtomicUsize::new(0);

type SdlButtonFn = unsafe extern "C" fn(*mut c_void, c_int) -> bool;
type SdlAxisFn = unsafe extern "C" fn(*mut c_void, c_int) -> i16;

/// A pad as Larp last read it through SDL: buttons by SDL's numbers, the
/// six axes, and when.
struct SdlPad {
    id: usize,
    buttons: u32,
    axes: [i16; 6],
    seen: Instant,
}

static SDL_PADS: Mutex<Vec<SdlPad>> = Mutex::new(Vec::new());

fn record(pad: *mut c_void, f: impl FnOnce(&mut SdlPad)) {
    let mut pads = SDL_PADS.lock().unwrap_or_else(|e| e.into_inner());
    let id = pad as usize;
    let i = match pads.iter().position(|p| p.id == id) {
        Some(i) => i,
        None => {
            pads.push(SdlPad { id, buttons: 0, axes: [0; 6], seen: Instant::now() });
            pads.len() - 1
        }
    };
    let p = &mut pads[i];
    p.seen = Instant::now();
    f(p);
}

unsafe extern "C" fn sdl_button(pad: *mut c_void, button: c_int) -> bool {
    // SAFETY: SDL's function as GetProcAddress gave it.
    let f: SdlButtonFn = unsafe { std::mem::transmute(SDL_BUTTON.load(Ordering::Acquire)) };
    let v = unsafe { f(pad, button) };
    if (0..32).contains(&button) {
        record(pad, |p| if v { p.buttons |= 1 << button } else { p.buttons &= !(1 << button) });
    }
    v && !BLOCK.load(Ordering::Relaxed)
}

unsafe extern "C" fn sdl_axis(pad: *mut c_void, axis: c_int) -> i16 {
    // SAFETY: as above.
    let f: SdlAxisFn = unsafe { std::mem::transmute(SDL_AXIS.load(Ordering::Acquire)) };
    let v = unsafe { f(pad, axis) };
    if (0..6).contains(&axis) {
        record(pad, |p| p.axes[axis as usize] = v);
    }
    if BLOCK.load(Ordering::Relaxed) { 0 } else { v }
}

/// Larp keeps SDL's functions in one table, in this order: ...,
/// `SDL_GetGamepadName`, `SDL_GetGamepadButton`, `SDL_GetGamepadAxis`,
/// `SDL_RumbleGamepad`. Menyoo may already have pointed the two in the
/// middle at its own wrappers; the name and rumble entries stay SDL's own,
/// so they anchor the search. Every copy found has its middle two pointed
/// at ours, which call what was there: Menyoo keeps seeing the pad.
fn wrap_sdl_table() -> usize {
    use windows::Win32::System::LibraryLoader::GetProcAddress;
    use windows::Win32::System::Memory::{MEM_COMMIT, MEM_PRIVATE, MEMORY_BASIC_INFORMATION, PAGE_READWRITE, VirtualQuery};
    use windows::core::{s, w};
    // SAFETY: plain queries of a loaded module.
    let (name, rumble) = unsafe {
        let Ok(sdl) = GetModuleHandleW(w!("SDL3.dll")) else { return 0 };
        let name = GetProcAddress(sdl, s!("SDL_GetGamepadName")).map_or(0, |f| f as usize);
        let rumble = GetProcAddress(sdl, s!("SDL_RumbleGamepad")).map_or(0, |f| f as usize);
        (name, rumble)
    };
    if name == 0 || rumble == 0 {
        return 0;
    }
    let ours = [sdl_button as usize, sdl_axis as usize];
    let mut found = 0;
    let mut at = 0x1_0000usize;
    let mut m = MEMORY_BASIC_INFORMATION::default();
    while at < 0x7FFF_FFFF_0000 {
        // SAFETY: a query.
        if unsafe { VirtualQuery(Some(at as *const c_void), &mut m, size_of::<MEMORY_BASIC_INFORMATION>()) } == 0 {
            break;
        }
        let base = m.BaseAddress as usize;
        let size = m.RegionSize;
        // Larp's heap and thread stacks: private, read-write, not the game's huge pools.
        if m.State == MEM_COMMIT && m.Type == MEM_PRIVATE && m.Protect == PAGE_READWRITE && size <= 256 << 20 {
            // SAFETY: a committed read-write region, read as u64s.
            let words = unsafe { std::slice::from_raw_parts(base as *const AtomicUsize, size / 8) };
            for i in 0..words.len().saturating_sub(3) {
                if words[i].load(Ordering::Relaxed) == name && words[i + 3].load(Ordering::Relaxed) == rumble {
                    for (k, (slot, keep)) in [(&words[i + 1], &SDL_BUTTON), (&words[i + 2], &SDL_AXIS)].into_iter().enumerate() {
                        let was = slot.load(Ordering::Acquire);
                        if was != ours[k] && was != 0 {
                            keep.store(was, Ordering::Release);
                            slot.store(ours[k], Ordering::Release);
                        }
                    }
                    found += 1;
                }
            }
        }
        at = base + size.max(0x1000);
    }
    found
}

/// SDL's pads as photo mode reads them.
fn sdl_pads() -> Vec<larp_photo::Pad> {
    use larp_photo::pad;
    // SDL3's button numbers: south, east, west, north, back, guide, start,
    // left stick, right stick, left shoulder, right shoulder, d-pad up,
    // down, left, right.
    const MAP: [(u32, u32); 14] = [
        (0, pad::A),
        (1, pad::B),
        (2, pad::X),
        (3, pad::Y),
        (4, pad::VIEW),
        (6, pad::MENU),
        (7, pad::LS),
        (8, pad::RS),
        (9, pad::LB),
        (10, pad::RB),
        (11, pad::UP),
        (12, pad::DOWN),
        (13, pad::LEFT),
        (14, pad::RIGHT),
    ];
    let a = |v: i16| (v as f32 / 32767.0).clamp(-1.0, 1.0);
    let pads = SDL_PADS.lock().unwrap_or_else(|e| e.into_inner());
    pads.iter()
        .filter(|p| p.seen.elapsed() < Duration::from_millis(500))
        .map(|p| larp_photo::Pad {
            buttons: MAP.iter().filter(|(b, _)| p.buttons & (1 << b) != 0).fold(0, |all, (_, x)| all | x),
            left_x: a(p.axes[0]),
            // SDL's sticks are down-positive; photo mode's (XInput's) up-positive.
            left_y: -a(p.axes[1]),
            right_x: a(p.axes[2]),
            right_y: -a(p.axes[3]),
            left_trigger: a(p.axes[4]).max(0.0),
            right_trigger: a(p.axes[5]).max(0.0),
        })
        .collect()
}

unsafe extern "system" fn key_hook(vk: i32) -> i16 {
    if BLOCK.load(Ordering::Relaxed) { 0 } else { unsafe { keystate()(vk) } }
}

/// The keys photo mode reads.
const KEYS: [u8; 26] = [
    0x09, 0x0D, 0x10, 0x11, 0x1B, 0x20, 0x25, 0x26, 0x27, 0x28, 0x41, 0x43, 0x44, 0x45, 0x46, 0x48, 0x51, 0x52, 0x53,
    0x57, 0x5A, 0x77, 0xA0, 0xA1, 0xA2, 0xA3,
];

fn pad_of(g: &XINPUT_GAMEPAD) -> larp_photo::Pad {
    use larp_photo::pad;
    let b = g.wButtons.0;
    let map: [(u16, u32); 14] = [
        (0x0001, pad::UP),
        (0x0002, pad::DOWN),
        (0x0004, pad::LEFT),
        (0x0008, pad::RIGHT),
        (0x0010, pad::MENU),
        (0x0020, pad::VIEW),
        (0x0040, pad::LS),
        (0x0080, pad::RS),
        (0x0100, pad::LB),
        (0x0200, pad::RB),
        (0x1000, pad::A),
        (0x2000, pad::B),
        (0x4000, pad::X),
        (0x8000, pad::Y),
    ];
    let stick = |v: i16| (v as f32 / 32767.0).clamp(-1.0, 1.0);
    larp_photo::Pad {
        buttons: map.iter().filter(|(x, _)| b & x != 0).fold(0, |all, (_, p)| all | p),
        left_trigger: g.bLeftTrigger as f32 / 255.0,
        right_trigger: g.bRightTrigger as f32 / 255.0,
        left_x: stick(g.sThumbLX),
        left_y: stick(g.sThumbLY),
        right_x: stick(g.sThumbRX),
        right_y: stick(g.sThumbRY),
    }
}

/// Whether one of this process' windows has the keyboard.
fn focused() -> bool {
    let mut pid = 0u32;
    // SAFETY: plain queries.
    unsafe {
        let w = GetForegroundWindow();
        GetWindowThreadProcessId(w, Some(&mut pid));
        pid == GetCurrentProcessId()
    }
}

fn poll() {
    let mut next_look = Instant::now() + Duration::from_secs(5);
    let mut wrapped = 0;
    loop {
        // SDL's table: looked for once Larp (and Menyoo) have set it up, then
        // checked now and then in case it was pointed elsewhere again.
        if Instant::now() >= next_look {
            let n = wrap_sdl_table();
            if n != wrapped {
                log::line(&format!("input: Larp's SDL gamepad functions wrapped ({n} table(s))"));
                wrapped = n;
            }
            next_look = Instant::now() + Duration::from_secs(if n == 0 { 3 } else { 10 });
        }
        let mut pads = sdl_pads();
        for slot in 0..4 {
            let mut s = XINPUT_STATE::default();
            // SAFETY: a state to fill.
            if unsafe { xinput()(slot, &mut s) } == 0 {
                pads.push(pad_of(&s.Gamepad));
            }
        }
        let keys: Vec<u8> = if focused() {
            // SAFETY: a plain query.
            KEYS.iter().copied().filter(|&k| unsafe { keystate()(i32::from(k)) } < 0).collect()
        } else {
            Vec::new()
        };
        let was = BLOCK.load(Ordering::Relaxed);
        let block = larp_photo::with(|p| p.input(&pads, &keys, Instant::now()));
        BLOCK.store(block, Ordering::Relaxed);
        crate::game::hold(larp_photo::with(|p| p.freeze()));
        if block != was {
            log::line(if block { "input: photo mode takes the pad and keys" } else { "input: back to the game" });
        }
        std::thread::sleep(Duration::from_millis(8));
    }
}

/// Wraps larp.exe's imports. Called from `DllMain`, before Larp looks up
/// SDL's functions.
pub fn wrap_imports() {
    // SAFETY: the main module (larp.exe), mapped for the process' life.
    let exe = unsafe { GetModuleHandleW(None) }.map_or(0, |m| m.0 as usize);
    if exe != 0 {
        // SAFETY: larp.exe's own import table; the hooks have the functions' signatures.
        unsafe {
            if let Some(f) = crate::hook::import(exe, "xinput1_4.dll", "XInputGetState", xinput_hook as usize) {
                XINPUT.store(f, Ordering::Release);
                log::line("input: XInputGetState wrapped");
            } else {
                log::line("input: XInputGetState not found in larp.exe's imports; the game will still see the pad in photo mode");
            }
            if let Some(f) = crate::hook::import(exe, "user32.dll", "GetAsyncKeyState", key_hook as usize) {
                KEYSTATE.store(f, Ordering::Release);
                log::line("input: GetAsyncKeyState wrapped");
            } else {
                log::line("input: GetAsyncKeyState not found in larp.exe's imports");
            }
        }
    }
}

pub fn install() {
    std::thread::Builder::new().name("larp-photo-input".into()).spawn(poll).ok();
}
