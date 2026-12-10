//! Input: Larp reads pads with `XInputGetState` and keys with
//! `GetAsyncKeyState`, through its import table. Both are wrapped: a
//! thread of ours polls the real state about 125 times a second for photo
//! mode, and while photo mode takes the input Larp is given an idle pad
//! and no keys.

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
    loop {
        let mut pads = Vec::new();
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
        if block != was {
            log::line(if block { "input: photo mode takes the pad and keys" } else { "input: back to the game" });
        }
        std::thread::sleep(Duration::from_millis(8));
    }
}

pub fn install() {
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
    std::thread::Builder::new().name("larp-photo-input".into()).spawn(poll).ok();
}
