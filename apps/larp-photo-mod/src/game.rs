//! The game (build 1.0.2.1), as Larp maps it: found by its code, then its
//! camera update's callee wrapped (see `larp_photo` for what is written).
//!
//! The camera update (game+0xA81940) first calls game+0x5489F0, then copies
//! the camera at `cam_mat_base` (four rows of four floats; the vertical
//! field of view in degrees after it) into the viewports the frame is drawn
//! with. After the callee returns, the photo camera is written over the
//! game's. While photo mode holds time still the game's time scale is kept
//! at zero, and given back after.

use std::ffi::c_void;
use std::sync::atomic::{AtomicU32, AtomicUsize, Ordering};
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
const TIME_SCALE: usize = 0x6DF_5B80;

static BASE: AtomicUsize = AtomicUsize::new(0);
static ORIGINAL: AtomicUsize = AtomicUsize::new(0);
static HELD_FROM: AtomicU32 = AtomicU32::new(u32::MAX);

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
            && matches(base + CALLEE_RVA, &CALLEE_ENTRY)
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
    if base == 0 {
        return;
    }
    let scale = (base + TIME_SCALE) as *mut f32;
    if !larp_photo::on() {
        let was = HELD_FROM.swap(u32::MAX, Ordering::AcqRel);
        if was != u32::MAX {
            // SAFETY: the game's time scale, a float in its data.
            unsafe { scale.write_volatile(f32::from_bits(was)) };
        }
        return;
    }
    let mat = (base + CAM_MAT) as *mut larp_photo::Rows;
    let fov = (base + CAM_FOV) as *mut f32;
    // SAFETY: the game's camera, read and written on the thread about to copy it out.
    unsafe {
        let title = mat.read_volatile();
        let title_fov = fov.read_volatile();
        let (ours, freeze) = larp_photo::with(|p| (p.camera(&title, title_fov), p.freeze()));
        if let Some((rows, f)) = ours {
            mat.write_volatile(rows);
            fov.write_volatile(f);
        }
        if freeze {
            if HELD_FROM.load(Ordering::Acquire) == u32::MAX {
                let now = scale.read_volatile();
                HELD_FROM.store(if now > 0.0 { now.to_bits() } else { 1f32.to_bits() }, Ordering::Release);
            }
            scale.write_volatile(0.0);
        } else {
            let was = HELD_FROM.swap(u32::MAX, Ordering::AcqRel);
            if was != u32::MAX {
                scale.write_volatile(f32::from_bits(was));
            }
        }
    }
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
            BASE.store(base, Ordering::Release);
            // SAFETY: the game's code, checked byte for byte; the hook keeps the callee's
            // registers and results.
            match unsafe { crate::hook::detour(base + CALLEE_RVA, &CALLEE_ENTRY, &CALLEE_RIP, callee_hook as usize) } {
                Some(orig) => {
                    ORIGINAL.store(orig, Ordering::Release);
                    log::line(&format!("game: found at {base:#x}; camera hook placed"));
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
