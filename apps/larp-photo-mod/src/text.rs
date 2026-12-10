//! The menu painted with GDI into pixels: a dark panel, one line of text a
//! row, the selected row lit.

use windows::Win32::Foundation::{COLORREF, RECT};
use windows::Win32::Graphics::Gdi::{
    BI_RGB, BITMAPINFO, BITMAPINFOHEADER, CLEARTYPE_QUALITY, CLIP_DEFAULT_PRECIS, CreateCompatibleDC, CreateDIBSection,
    CreateFontW, CreateSolidBrush, DEFAULT_CHARSET, DIB_RGB_COLORS, DeleteDC, DeleteObject, FW_SEMIBOLD, FillRect,
    GetTextExtentPoint32W, HGDIOBJ, OUT_DEFAULT_PRECIS, SelectObject, SetBkMode, SetTextColor, TRANSPARENT, TextOutW,
};
use windows::core::w;

/// Pixels, BGRA, top row first.
pub struct Painted {
    pub width: u32,
    pub height: u32,
    pub bgra: Vec<u8>,
}

/// `scale`: the output's height over 1080.
pub fn paint(lines: &[(String, bool)], scale: f32) -> Option<Painted> {
    if lines.is_empty() {
        return None;
    }
    let px = |v: f32| (v * scale).round().max(1.0) as i32;
    let (font_h, row_h, pad) = (px(20.0), px(28.0), px(12.0));
    // SAFETY: a memory DC and objects made, used and deleted here.
    unsafe {
        let dc = CreateCompatibleDC(None);
        let font = CreateFontW(
            font_h,
            0,
            0,
            0,
            FW_SEMIBOLD.0 as i32,
            0,
            0,
            0,
            DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY,
            0,
            w!("Segoe UI"),
        );
        let old_font = SelectObject(dc, HGDIOBJ(font.0));
        let wide: Vec<Vec<u16>> = lines.iter().map(|(t, _)| t.encode_utf16().collect()).collect();
        let mut widest = 0;
        for w in &wide {
            let mut size = Default::default();
            let _ = GetTextExtentPoint32W(dc, w, &mut size);
            widest = widest.max(size.cx);
        }
        let width = (widest + 2 * pad).max(px(300.0));
        let height = row_h * lines.len() as i32 + pad;
        let info = BITMAPINFO {
            bmiHeader: BITMAPINFOHEADER {
                biSize: size_of::<BITMAPINFOHEADER>() as u32,
                biWidth: width,
                biHeight: -height,
                biPlanes: 1,
                biBitCount: 32,
                biCompression: BI_RGB.0,
                ..Default::default()
            },
            ..Default::default()
        };
        let mut bits = std::ptr::null_mut();
        let Ok(bitmap) = CreateDIBSection(Some(dc), &info, DIB_RGB_COLORS, &mut bits, None, 0) else {
            SelectObject(dc, old_font);
            let _ = DeleteObject(HGDIOBJ(font.0));
            let _ = DeleteDC(dc);
            return None;
        };
        let old_bitmap = SelectObject(dc, HGDIOBJ(bitmap.0));
        let rgb = |r: u8, g: u8, b: u8| COLORREF(u32::from(r) | u32::from(g) << 8 | u32::from(b) << 16);
        let fill = |rect: RECT, c: COLORREF| {
            let brush = CreateSolidBrush(c);
            FillRect(dc, &rect, brush);
            let _ = DeleteObject(HGDIOBJ(brush.0));
        };
        fill(RECT { left: 0, top: 0, right: width, bottom: height }, rgb(18, 18, 22));
        fill(RECT { left: 0, top: 0, right: width, bottom: row_h }, rgb(40, 40, 52));
        SetBkMode(dc, TRANSPARENT);
        for (i, (w, (_, selected))) in wide.iter().zip(lines).enumerate() {
            let top = row_h * i as i32 + pad / 2;
            if *selected {
                fill(RECT { left: pad / 2, top, right: width - pad / 2, bottom: top + row_h }, rgb(220, 160, 40));
                SetTextColor(dc, rgb(10, 10, 10));
            } else if i == 0 {
                SetTextColor(dc, rgb(255, 210, 120));
            } else {
                SetTextColor(dc, rgb(235, 235, 235));
            }
            let _ = TextOutW(dc, pad, top + (row_h - font_h) / 2, w);
        }
        let len = (width * height * 4) as usize;
        let mut bgra = std::slice::from_raw_parts(bits as *const u8, len).to_vec();
        for p in bgra.chunks_exact_mut(4) {
            p[3] = 255;
        }
        SelectObject(dc, old_bitmap);
        SelectObject(dc, old_font);
        let _ = DeleteObject(HGDIOBJ(bitmap.0));
        let _ = DeleteObject(HGDIOBJ(font.0));
        let _ = DeleteDC(dc);
        Some(Painted { width: width as u32, height: height as u32, bgra })
    }
}
