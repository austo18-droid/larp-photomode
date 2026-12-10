//! Photo mode as a Larp add-on (`LarpPhoto.dll` in `Larp\bin\mods\`).
//!
//! Larp loads every DLL in its mods folder at start, before it maps the
//! game. This one then, from a thread of its own:
//! - wraps the controller and keyboard reads Larp makes (SDL's gamepad
//!   functions, `XInputGetState`, `GetAsyncKeyState`), so photo mode sees
//!   the input and the game gets none while it is on ([`input`]);
//! - once Larp's Direct3D 12 is up, wraps the swap chain's present and the
//!   command queue's submissions, to read samples back and draw the menu
//!   ([`present`]);
//! - once the game is mapped, wraps the function the game's camera update
//!   calls before it copies its camera out, to write the photo camera; time
//!   is held still with a pause bit of the game's own ([`game`]).
//!
//! Nothing here depends on Larp's own code, so a Larp update does not
//! replace it; it depends on the game build (1.0.2.1) only.

#![allow(clippy::missing_safety_doc)]

mod game;
mod hook;
mod input;
mod log;
mod png;
mod present;
mod text;

use std::ffi::c_void;

use windows::Win32::Foundation::HINSTANCE;
use windows::core::BOOL;

const DLL_PROCESS_ATTACH: u32 = 1;

static MODULE: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

/// Windows calls this when the DLL loads; the work goes to a thread so the
/// loader lock is not held over it.
#[unsafe(no_mangle)]
pub extern "system" fn DllMain(module: HINSTANCE, reason: u32, _reserved: *mut c_void) -> BOOL {
    if reason == DLL_PROCESS_ATTACH {
        MODULE.store(module.0 as usize, std::sync::atomic::Ordering::Release);
        // Import entries only, no loader calls.
        #[cfg(not(feature = "save-only"))]
        input::wrap_imports();
        let _ = std::thread::Builder::new().name("larp-photo".into()).spawn(start);
    }
    BOOL(1)
}

fn start() {
    #[cfg(feature = "save-only")]
    log::line("PhotoStudioSave loaded (saves the built-in photo mode's pictures)");
    #[cfg(not(feature = "save-only"))]
    log::line("LarpPhoto loaded (photo mode: F8, or R1 + D-pad Right)");
    #[cfg(not(feature = "save-only"))]
    input::install();
    std::thread::Builder::new().name("larp-photo-gpu".into()).spawn(present::install).ok();
    game::install();
}
