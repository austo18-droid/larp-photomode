//! The three ways in: a module's import table entry, a slot of a COM
//! vtable, and a jump over the first instructions of a game function.
//! Each keeps what was there, so a hook placed before or after ours by
//! another add-on (Menyoo) still runs: whoever is second calls the first.

use std::ffi::c_void;
use std::sync::atomic::{AtomicU64, Ordering};

use windows::Win32::System::Diagnostics::Debug::FlushInstructionCache;
use windows::Win32::System::Memory::{
    MEM_COMMIT, MEM_RESERVE, PAGE_EXECUTE_READWRITE, PAGE_PROTECTION_FLAGS, VirtualAlloc, VirtualProtect,
};
use windows::Win32::System::Threading::GetCurrentProcess;

unsafe fn rd<T: Copy>(at: usize) -> T {
    unsafe { (at as *const T).read_unaligned() }
}

/// Writes `value` over the pointer at `slot` (made writable for it);
/// returns what was there.
pub unsafe fn swap_pointer(slot: usize, value: usize) -> Option<usize> {
    let mut old = PAGE_PROTECTION_FLAGS(0);
    unsafe {
        VirtualProtect(slot as *const c_void, 8, PAGE_EXECUTE_READWRITE, &mut old).ok()?;
        let was = (slot as *mut usize).read_volatile();
        (slot as *mut usize).write_volatile(value);
        let mut back = PAGE_PROTECTION_FLAGS(0);
        let _ = VirtualProtect(slot as *const c_void, 8, old, &mut back);
        Some(was)
    }
}

/// Points `module`'s import of `function` from `dll` at `hook`; returns the
/// function it called before.
pub unsafe fn import(module: usize, dll: &str, function: &str, hook: usize) -> Option<usize> {
    unsafe {
        let nt = module + rd::<u32>(module + 0x3C) as usize;
        if rd::<u32>(nt) != 0x4550 {
            return None;
        }
        // PE32+ optional header at nt + 24; the import directory is data directory 1.
        let imports = rd::<u32>(nt + 24 + 112 + 8) as usize;
        if imports == 0 {
            return None;
        }
        let mut desc = module + imports;
        loop {
            let names = rd::<u32>(desc) as usize;
            let name = rd::<u32>(desc + 12) as usize;
            let thunks = rd::<u32>(desc + 16) as usize;
            if name == 0 {
                return None;
            }
            if cstr(module + name).eq_ignore_ascii_case(dll) {
                let lookup = if names != 0 { names } else { thunks };
                let mut i = 0;
                loop {
                    let entry = rd::<u64>(module + lookup + i * 8);
                    if entry == 0 {
                        break;
                    }
                    if entry & (1 << 63) == 0 && cstr(module + entry as usize + 2) == function {
                        return swap_pointer(module + thunks + i * 8, hook);
                    }
                    i += 1;
                }
            }
            desc += 20;
        }
    }
}

unsafe fn cstr(at: usize) -> String {
    let mut out = String::new();
    for i in 0..256 {
        let b = unsafe { rd::<u8>(at + i) };
        if b == 0 {
            break;
        }
        out.push(b as char);
    }
    out
}

/// Memory within reach of a 32-bit displacement from `near`, executable.
unsafe fn alloc_near(near: usize, size: usize) -> Option<usize> {
    const STEP: usize = 0x1_0000;
    let mut at = (near & !(STEP - 1)).saturating_sub(STEP);
    let lowest = near.saturating_sub(0x7000_0000);
    while at > lowest && at > STEP {
        let p = unsafe { VirtualAlloc(Some(at as *const c_void), size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE) };
        if !p.is_null() {
            return Some(p as usize);
        }
        at -= STEP;
    }
    None
}

/// Jumps from `target` to `hook`. `entry` are the whole instructions the
/// jump displaces (at least 8 bytes; `target` 8-byte aligned), `rip` the
/// offsets in it of RIP-relative 32-bit displacements. Returns the address
/// to call for the function as it was.
///
/// The jump goes in with one 8-byte store, so a thread running the
/// function meanwhile sees either the old entry or the new one.
pub unsafe fn detour(target: usize, entry: &[u8], rip: &[usize], hook: usize) -> Option<usize> {
    if target % 8 != 0 || entry.len() < 8 || entry.len() > 32 {
        return None;
    }
    unsafe {
        let here = std::slice::from_raw_parts(target as *const u8, entry.len());
        // Another add-on's jump already there (Vice Recorder): ours goes first, then to theirs.
        let chained = here[0] == 0xE9;
        if !chained && here != entry {
            return None;
        }
        let first_bytes: [u8; 8] = here[..8].try_into().ok()?;
        let page = alloc_near(target, 0x1000)?;
        // relay: jmp [rip+0]; dq hook
        let relay = page;
        let mut code = vec![0xFF, 0x25, 0, 0, 0, 0];
        code.extend((hook as u64).to_le_bytes());
        code.resize(16, 0xCC);
        // the displaced instructions, then a jump back past them
        let copy = page + 16;
        if chained {
            let rel = i32::from_le_bytes(first_bytes[1..5].try_into().ok()?);
            let theirs = (target as i64 + 5 + rel as i64) as u64;
            code.extend([0xFF, 0x25, 0, 0, 0, 0]);
            code.extend(theirs.to_le_bytes());
        } else {
            let mut moved = entry.to_vec();
            for &at in rip {
                let old = i32::from_le_bytes(moved[at..at + 4].try_into().ok()?);
                let new = i32::try_from(old as i64 + target as i64 - copy as i64).ok()?;
                moved[at..at + 4].copy_from_slice(&new.to_le_bytes());
            }
            code.extend(&moved);
            code.extend([0xFF, 0x25, 0, 0, 0, 0]);
            code.extend(((target + entry.len()) as u64).to_le_bytes());
        }
        std::ptr::copy_nonoverlapping(code.as_ptr(), page as *mut u8, code.len());

        let rel = i32::try_from(relay as i64 - (target as i64 + 5)).ok()?;
        let mut first = [0u8; 8];
        first[0] = 0xE9;
        first[1..5].copy_from_slice(&rel.to_le_bytes());
        first[5..8].copy_from_slice(&first_bytes[5..8]);
        let mut old = PAGE_PROTECTION_FLAGS(0);
        VirtualProtect(target as *const c_void, 8, PAGE_EXECUTE_READWRITE, &mut old).ok()?;
        (*(target as *const AtomicU64)).store(u64::from_le_bytes(first), Ordering::SeqCst);
        let mut back = PAGE_PROTECTION_FLAGS(0);
        let _ = VirtualProtect(target as *const c_void, 8, old, &mut back);
        let _ = FlushInstructionCache(GetCurrentProcess(), Some(target as *const c_void), 8);
        Some(copy)
    }
}
