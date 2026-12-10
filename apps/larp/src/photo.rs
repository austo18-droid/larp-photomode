//! Photo mode's hook on the title (`larp_photo`), game build 1.0.2.1 only.
//!
//! The title's camera update (title+0xA81940) first calls a function
//! (title+0x5489F0) and then copies the camera at `cam_mat_base` (four rows
//! of four floats, then the vertical field of view in degrees) into the
//! viewports the frame is drawn with. That callee is detoured: after it
//! returns, the camera photo mode holds is written over the title's, so
//! the frame is drawn from it. While photo mode holds time still the
//! title's time scale is kept at zero, and given back when it lets go.
//!
//! The callee has one other caller (title+0x21C6C84); writing the same
//! camera there too is harmless. Menyoo's own camera hook patches the
//! call at title+0xA81960 and still reaches the callee, so the two chain.

use std::sync::atomic::{AtomicU32, AtomicUsize, Ordering};

const BUILD: &str = "b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93";

/// The callee: `sub rsp, 48h` then `cmp dword [rip+disp32], 0` (its
/// displacement at offset 6 of the entry).
const CALLEE_RVA: usize = 0x54_89F0;
const CALLEE_ENTRY: [u8; 11] = [
    0x48, 0x83, 0xEC, 0x48, 0x83, 0x3D, 0x75, 0xE5, 0x60, 0x0A, 0x00,
];
const CALLEE_RIP_RELATIVE: [usize; 1] = [6];
/// The title's camera and field of view (degrees).
const CAM_MAT: usize = 0xA02_CF40;
const CAM_FOV: usize = 0xA02_CF90;
/// The title's time scale (a float, 1 at normal speed).
const TIME_SCALE: usize = 0x6DF_5B80;

static BASE: AtomicUsize = AtomicUsize::new(0);
static ORIGINAL: AtomicUsize = AtomicUsize::new(0);
/// The time scale as it was before photo mode held it, as bits; `u32::MAX`
/// while not held.
static HELD_FROM: AtomicU32 = AtomicU32::new(u32::MAX);

/// After the callee, on the title's camera thread.
extern "C" fn camera_after() {
    let base = BASE.load(Ordering::Acquire);
    if base == 0 {
        return;
    }
    let scale = (base + TIME_SCALE) as *mut f32;
    if !larp_photo::on() {
        let was = HELD_FROM.swap(u32::MAX, Ordering::AcqRel);
        if was != u32::MAX {
            // SAFETY: the title's time scale, a float in its image's data.
            unsafe { scale.write_volatile(f32::from_bits(was)) };
        }
        return;
    }
    let mat = (base + CAM_MAT) as *mut larp_photo::Rows;
    let fov = (base + CAM_FOV) as *mut f32;
    // SAFETY: the title's camera block and field of view, in its image's
    // data, read and written on the thread that is about to read them.
    unsafe {
        let title = mat.read_volatile();
        let title_fov = fov.read_volatile();
        let (ours, freeze) = larp_photo::with(|p| (p.camera(&title, title_fov), p.freeze()));
        if let Some((rows, f)) = ours {
            mat.write_volatile(rows);
            fov.write_volatile(f);
        }
        if freeze {
            let now = scale.read_volatile();
            if HELD_FROM.load(Ordering::Acquire) == u32::MAX {
                HELD_FROM.store(
                    if now > 0.0 {
                        now.to_bits()
                    } else {
                        1f32.to_bits()
                    },
                    Ordering::Release,
                );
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

/// In place of the callee, whose arguments are not known (it takes no more
/// than the four register ones: its caller passes none on the stack): the
/// callee runs as it was, its results are kept over [`camera_after`].
/// Entered with the stack 8 off 16; 0x48 more puts it on 16.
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

/// Detours the camera update's callee in the image at `base`, if it is the
/// build the addresses are for. Call before the title runs.
pub fn install(blake3_hex: &str, base: usize) {
    if blake3_hex != BUILD {
        tracing::warn!("photo mode: not for this game build; F8 does nothing");
        return;
    }
    // SAFETY: the mapped image of this exact build; no title thread runs yet.
    let entry =
        unsafe { std::slice::from_raw_parts((base + CALLEE_RVA) as *const u8, CALLEE_ENTRY.len()) };
    if entry != CALLEE_ENTRY {
        tracing::warn!(found = ?entry, "photo mode: the camera update is not as expected; not hooked");
        return;
    }
    BASE.store(base, Ordering::Release);
    // SAFETY: as above; the hook keeps the callee's registers and results.
    match unsafe {
        larp_loader::detour(
            base + CALLEE_RVA,
            &CALLEE_ENTRY,
            &CALLEE_RIP_RELATIVE,
            callee_hook as *const () as usize,
            &ORIGINAL,
        )
    } {
        Ok(()) => tracing::info!("photo mode: ready (F8, or R1 + d-pad right)"),
        Err(e) => {
            BASE.store(0, Ordering::Release);
            tracing::warn!("photo mode: the camera hook was not placed: {e}");
        }
    }
}
