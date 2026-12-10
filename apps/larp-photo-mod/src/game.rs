//! The game (build 1.0.2.1), as Larp maps it: found by its code, then its
//! camera update's callee wrapped (see `larp_photo` for what is written).
//!
//! The camera update (game+0xA81940) first calls game+0x5489F0, then copies
//! the camera at `cam_mat_base` (four rows of four floats; the vertical
//! field of view in degrees after it) into the viewports the frame is drawn
//! with. After the callee returns, the photo camera is written over the
//! game's.
//!
//! Time: the game keeps its pause reasons as bits of one byte (set with
//! `or`, cleared with `and not`, at game+0x2226990 / +0x22269A0); any bit
//! set pauses the world. Photo mode sets a bit of its own (0x80) while it
//! holds time, from the input thread, so it is let go even if the camera
//! update stops running while paused. (The time scale proved no good: a
//! dozen places in the game write it each frame.)

use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, AtomicU8, AtomicUsize, Ordering};
use std::time::Duration;

use windows::Win32::System::Memory::{
    MEM_COMMIT, MEMORY_BASIC_INFORMATION, PAGE_EXECUTE_READ, PAGE_EXECUTE_READWRITE, PAGE_EXECUTE_WRITECOPY, PAGE_READONLY,
    PAGE_READWRITE, VirtualQuery,
};

use crate::log;

const CALLEE_RVA: usize = 0x54_89F0;
/// `sub rsp, 48h; cmp dword [rip+disp32], 0`.
const CALLEE_ENTRY: [u8; 11] = [0x48, 0x83, 0xEC, 0x48, 0x83, 0x3D, 0x75, 0xE5, 0x60, 0x0A, 0x00];
const CALLEE_RIP: [usize; 1] = [6];
/// The camera update's entry: `push r15; push r14; push rsi; push rdi; push rbx`.
const UPDATE_RVA: usize = 0xA8_1940;
const UPDATE_ENTRY: [u8; 7] = [0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53];
const CAM_MAT: usize = 0xA02_CF40;
const CAM_FOV: usize = 0xA02_CF90;
const PAUSED: usize = 0x744_6278;
const OUR_BIT: u8 = 0x80;

static BASE: AtomicUsize = AtomicUsize::new(0);
static ORIGINAL: AtomicUsize = AtomicUsize::new(0);
/// The game's wrapper of the console's `XAppCaptureTakeScreenshot(user,
/// result)`: `mov rax, rsp; push rdi; sub rsp, 30h`. Larp answers the call
/// with "not supported", so a screenshot the game asks for is never taken.
const SHOT_RVA: usize = 0x55D_E988;
const SHOT_ENTRY: [u8; 8] = [0x48, 0x8B, 0xC4, 0x57, 0x48, 0x83, 0xEC, 0x30];
/// The game asked for a screenshot: the next present saves one.
pub static SHOT: AtomicBool = AtomicBool::new(false);

/// In place of the wrapper: the next presented frame is saved as a PNG,
/// and the game is told the screenshot was taken. Only a short id is
/// written into its result (its size differs between SDK versions).
extern "system" fn take_screenshot(_user: usize, result: *mut u8) -> i32 {
    SHOT.store(true, Ordering::Release);
    log::line("game: the game asked for a screenshot (its own photo mode or capture); saving the next frame");
    if !result.is_null() {
        let id = b"larp-photo\0";
        // SAFETY: the caller's result, larger than this id.
        unsafe { std::ptr::copy_nonoverlapping(id.as_ptr(), result, id.len()) };
    }
    0
}

static HOLDING: AtomicBool = AtomicBool::new(false);
static HOOKED_SEEN: AtomicBool = AtomicBool::new(false);

fn readable(at: usize, len: usize) -> bool {
    let mut m = MEMORY_BASIC_INFORMATION::default();
    // SAFETY: a query.
    let n = unsafe { VirtualQuery(Some(at as *const c_void), &mut m, size_of::<MEMORY_BASIC_INFORMATION>()) };
    if n == 0 || m.State != MEM_COMMIT {
        return false;
    }
    let p = m.Protect;
    let ok = [PAGE_EXECUTE_READ, PAGE_EXECUTE_READWRITE, PAGE_EXECUTE_WRITECOPY, PAGE_READONLY, PAGE_READWRITE]
        .iter()
        .any(|f| p.0 & 0xFF == f.0);
    ok && at + len <= m.BaseAddress as usize + m.RegionSize
}

fn matches(at: usize, bytes: &[u8]) -> bool {
    // SAFETY: checked readable first.
    readable(at, bytes.len()) && unsafe { std::slice::from_raw_parts(at as *const u8, bytes.len()) } == bytes
}

/// Every allocation base in the process whose game code is where the game
/// has it.
fn find() -> Option<usize> {
    let mut at = 0x1_0000usize;
    let mut m = MEMORY_BASIC_INFORMATION::default();
    while at < 0x7FFF_FFFF_0000 {
        // SAFETY: a query.
        let n = unsafe { VirtualQuery(Some(at as *const c_void), &mut m, size_of::<MEMORY_BASIC_INFORMATION>()) };
        if n == 0 {
            break;
        }
        let base = m.BaseAddress as usize;
        if base == m.AllocationBase as usize
            && (matches(base + CALLEE_RVA, &CALLEE_ENTRY) || matches(base + CALLEE_RVA, &[0xE9]))
            && matches(base + UPDATE_RVA, &UPDATE_ENTRY)
        {
            return Some(base);
        }
        at = base + m.RegionSize.max(0x1000);
    }
    None
}

extern "C" fn camera_after() {
    let base = BASE.load(Ordering::Acquire);
    if base == 0 || !larp_photo::on() {
        return;
    }
    if !HOOKED_SEEN.swap(true, Ordering::Relaxed) {
        log::line("game: the camera hook runs with photo mode on");
    }
    let mat = (base + CAM_MAT) as *mut larp_photo::Rows;
    let fov = (base + CAM_FOV) as *mut f32;
    // SAFETY: the game's camera, read and written on the thread about to copy it out.
    unsafe {
        let title = mat.read_volatile();
        let title_fov = fov.read_volatile();
        if let Some((rows, f)) = larp_photo::with(|p| p.camera(&title, title_fov)) {
            mat.write_volatile(rows);
            fov.write_volatile(f);
        }
    }
}

/// Holds the world still (`on`) or lets it go, with the game's pause bits.
pub fn hold(on: bool) {
    let base = BASE.load(Ordering::Acquire);
    if base == 0 || HOLDING.load(Ordering::Relaxed) == on {
        return;
    }
    HOLDING.store(on, Ordering::Relaxed);
    // SAFETY: the game's pause byte, in its data; changed atomically, as the game's own
    // `or`/`and` change it.
    let byte = unsafe { &*((base + PAUSED) as *const AtomicU8) };
    if on {
        byte.fetch_or(OUR_BIT, Ordering::SeqCst);
    } else {
        byte.fetch_and(!OUR_BIT, Ordering::SeqCst);
    }
    log::line(if on { "game: world held (pause bit set)" } else { "game: world let go" });
}

/// In place of the callee (four register arguments at most; its caller
/// puts none on the stack): runs it, keeps its results over
/// [`camera_after`]. Entered 8 off 16; 0x48 puts the stack on 16.
#[unsafe(naked)]
extern "C" fn callee_hook() {
    core::arch::naked_asm!(
        "sub rsp, 0x48",
        "call qword ptr [rip + {original}]",
        "mov [rsp + 0x20], rax",
        "movups [rsp + 0x30], xmm0",
        "call {after}",
        "movups xmm0, [rsp + 0x30]",
        "mov rax, [rsp + 0x20]",
        "add rsp, 0x48",
        "ret",
        original = sym ORIGINAL,
        after = sym camera_after,
    )
}

pub fn install() {
    // Larp maps the game after it loads its mods: look for it for up to ten minutes.
    for _ in 0..3000 {
        if let Some(base) = find() {
            if cfg!(feature = "save-only") {
                // SAFETY: the game's code, checked byte for byte; the replacement has the
                // wrapper's signature.
                let shot = unsafe { crate::hook::detour(base + SHOT_RVA, &SHOT_ENTRY, &[], take_screenshot as usize) };
                log::line(if shot.is_some() {
                    "game: found; screenshots the game asks for are saved to Pictures\\Larp Photos"
                } else {
                    "game: found, but the screenshot hook could not be placed (LarpPhoto.dll loaded too?)"
                });
                return;
            }
            BASE.store(base, Ordering::Release);
            // SAFETY: the game's code, checked byte for byte; the hook keeps the callee's
            // registers and results.
            match unsafe { crate::hook::detour(base + CALLEE_RVA, &CALLEE_ENTRY, &CALLEE_RIP, callee_hook as usize) } {
                Some(orig) => {
                    ORIGINAL.store(orig, Ordering::Release);
                    log::line(&format!("game: found at {base:#x}; camera hook placed"));
                    // SAFETY: as above; the replacement has the wrapper's signature.
                    let shot = unsafe { crate::hook::detour(base + SHOT_RVA, &SHOT_ENTRY, &[], take_screenshot as usize) };
                    log::line(if shot.is_some() {
                        "game: screenshots the game asks for are saved"
                    } else {
                        "game: the screenshot hook could not be placed"
                    });
                }
                None => {
                    BASE.store(0, Ordering::Release);
                    log::line("game: found, but the camera hook could not be placed");
                }
            }
            return;
        }
        std::thread::sleep(Duration::from_millis(200));
    }
    log::line("game: not found (not build 1.0.2.1?); photo mode cannot move the camera");
}
