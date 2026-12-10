//! Photo mode's share of the present (`larp_photo`): the samples of a
//! still read back and summed, the finished still written as a PNG, and
//! the photo menu drawn as the panel at the top.

use std::path::PathBuf;
use std::sync::Mutex;
use std::time::Instant;

use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::Common::*;

use crate::overlay::{self, Band, Panel, Row, Span, Tone};

/// Where stills go: `LARP_PHOTOS`, else `Pictures\Larp Photos` in the
/// user's profile, else `photos` in the working folder.
fn folder() -> PathBuf {
    if let Some(f) = std::env::var_os("LARP_PHOTOS") {
        return PathBuf::from(f);
    }
    if let Some(home) = std::env::var_os("USERPROFILE") {
        return PathBuf::from(home).join("Pictures").join("Larp Photos");
    }
    PathBuf::from("photos")
}

/// `YYYYMMDD-HHMMSS` in UTC.
fn stamp() -> String {
    let secs = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map_or(0, |d| d.as_secs()) as i64;
    let (days, rem) = (secs.div_euclid(86_400), secs.rem_euclid(86_400));
    // Days to a civil date (Howard Hinnant's algorithm).
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z - era * 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + i64::from(m <= 2);
    format!(
        "{y:04}{m:02}{d:02}-{:02}{:02}{:02}",
        rem / 3600,
        rem / 60 % 60,
        rem % 60
    )
}

/// A sample read back by `crate::capture::read_back`, after its list ran.
pub(crate) fn sample_read_back(
    sample: u32,
    buffer: &ID3D12Resource,
    footprint: &D3D12_PLACED_SUBRESOURCE_FOOTPRINT,
) {
    let f = footprint.Footprint;
    let order = match f.Format {
        DXGI_FORMAT_R8G8B8A8_UNORM | DXGI_FORMAT_R8G8B8A8_UNORM_SRGB => larp_photo::Order::Rgba,
        DXGI_FORMAT_B8G8R8A8_UNORM | DXGI_FORMAT_B8G8R8A8_UNORM_SRGB => larp_photo::Order::Bgra,
        other => {
            static SAID: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
            if !SAID.swap(true, std::sync::atomic::Ordering::Relaxed) {
                tracing::warn!(
                    format = other.0,
                    "photo: the output is not 8-bit colour; no still is made (HDR output is not supported yet)"
                );
            }
            larp_photo::with(|p| p.render = None);
            return;
        }
    };
    let mut data = std::ptr::null_mut();
    // SAFETY: the copy's list was executed and waited for (a read-now
    // present); the mapping spans the footprint's rows.
    let still = unsafe {
        if buffer.Map(0, None, Some(&mut data)).is_err() {
            return;
        }
        let len = f.RowPitch as usize * f.Height as usize;
        let rows = std::slice::from_raw_parts(data.cast::<u8>(), len);
        let still = larp_photo::with(|p| {
            p.add_frame(
                sample,
                f.Width,
                f.Height,
                rows,
                f.RowPitch as usize,
                order,
                Instant::now(),
            )
        });
        buffer.Unmap(0, None);
        still
    };
    if let Some((rgba, w, h)) = still {
        save(rgba, w, h);
    }
}

/// Writes a still as an 8-bit RGB PNG on a thread of its own.
fn save(rgba: Vec<u8>, w: u32, h: u32) {
    let dir = folder();
    let path = dir.join(format!("larp-{}.png", stamp()));
    let write = move || {
        if let Err(e) = std::fs::create_dir_all(&dir) {
            tracing::warn!(error = %e, dir = %dir.display(), "photo: no folder for the still");
            return;
        }
        let mut raw = Vec::with_capacity((w as usize * 3 + 1) * h as usize);
        for row in rgba.chunks_exact(w as usize * 4) {
            raw.push(0);
            for px in row.chunks_exact(4) {
                raw.extend_from_slice(&px[..3]);
            }
        }
        let mut png = b"\x89PNG\r\n\x1a\n".to_vec();
        let mut header = Vec::new();
        header.extend(w.to_be_bytes());
        header.extend(h.to_be_bytes());
        header.extend([8, 2, 0, 0, 0]);
        crate::capture::chunk(&mut png, b"IHDR", &header);
        let mut compressed = vec![0u8; zlib_rs::compress_bound(raw.len())];
        let (idat, _) =
            zlib_rs::compress_slice(&mut compressed, &raw, zlib_rs::DeflateConfig::new(6));
        crate::capture::chunk(&mut png, b"IDAT", idat);
        crate::capture::chunk(&mut png, b"IEND", &[]);
        match std::fs::write(&path, png) {
            Ok(()) => tracing::info!(path = %path.display(), "photo: still saved"),
            Err(e) => tracing::warn!(error = %e, path = %path.display(), "photo: still not saved"),
        }
    };
    if let Err(e) = std::thread::Builder::new()
        .name("photo".into())
        .spawn(write)
    {
        tracing::warn!(error = %e, "photo: still not saved; no thread for it");
    }
}

/// The menu's lines as last shown, to show a panel only when they change.
static SHOWN_LINES: Mutex<Option<Vec<(String, bool)>>> = Mutex::new(None);

/// Once a present: the photo menu as the panel at the top (the middle
/// of the picture stays clear for framing), or none.
pub(crate) fn panel() {
    let lines = larp_photo::with(|p| p.menu(Instant::now()));
    let mut last = SHOWN_LINES.lock().unwrap_or_else(|e| e.into_inner());
    if last.as_ref() == Some(&lines) {
        return;
    }
    if lines.is_empty() {
        if last.as_ref().is_some_and(|l| !l.is_empty()) {
            overlay::hide_top();
        }
    } else {
        let rows = lines
            .iter()
            .enumerate()
            .map(|(i, (text, selected))| Row {
                band: if i == 0 {
                    Band::Title
                } else if *selected {
                    Band::Selected
                } else {
                    Band::Plain
                },
                spans: vec![Span {
                    column: 1,
                    text: text.clone(),
                    tone: if i == 0 { Tone::Heading } else { Tone::Text },
                }],
            })
            .collect();
        overlay::show_at_top(Panel { columns: 40, rows }.fit(40));
    }
    *last = Some(lines);
}
