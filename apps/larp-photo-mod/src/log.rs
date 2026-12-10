//! `LarpPhoto.log`, beside the DLL: one line per event worth knowing.

use std::io::Write;
use std::path::PathBuf;
use std::sync::Mutex;
use std::sync::atomic::Ordering;

use windows::Win32::Foundation::HMODULE;
use windows::Win32::System::LibraryLoader::GetModuleFileNameW;

/// The folder the DLL is in.
pub fn folder() -> PathBuf {
    let module = HMODULE(crate::MODULE.load(Ordering::Acquire) as *mut _);
    let mut buf = [0u16; 1024];
    // SAFETY: our own module handle and a buffer of the length given.
    let n = unsafe { GetModuleFileNameW(Some(module), &mut buf) } as usize;
    let path = PathBuf::from(String::from_utf16_lossy(&buf[..n]));
    path.parent().map(PathBuf::from).unwrap_or_else(|| PathBuf::from("."))
}

static FILE: Mutex<Option<std::fs::File>> = Mutex::new(None);

pub fn line(text: &str) {
    let mut f = FILE.lock().unwrap_or_else(|e| e.into_inner());
    if f.is_none() {
        *f = std::fs::File::create(folder().join(if cfg!(feature = "save-only") { "PhotoStudioSave.log" } else { "LarpPhoto.log" })).ok();
    }
    if let Some(file) = f.as_mut() {
        let t = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |d| d.as_millis());
        let _ = writeln!(file, "[{t}] {text}");
        let _ = file.flush();
    }
}
