//! The swap chain's present and the command queue's submissions.
//!
//! Both are found through a small swap chain of our own (made once Larp's
//! Direct3D 12 is loaded, and kept): the swap chain's and the queue's
//! vtables are the ones Larp's objects share, and their `Present`,
//! `Present1` and `ExecuteCommandLists` slots are pointed at ours.
//!
//! The queue a thread last submitted to is the one that presents on it, so
//! at a present our copies go on that queue, after Larp's work for the
//! frame: a sample is read back from the back buffer before anything of
//! ours is drawn on it, then the menu is copied over it. Only a sample is
//! waited for; with photo mode off a present costs one flag read.

use std::cell::Cell;
use std::ffi::c_void;
use std::mem::{ManuallyDrop, transmute_copy};
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

use windows::Win32::Foundation::{HANDLE, HWND, LPARAM, LRESULT, WPARAM};
use windows::Win32::Graphics::Direct3D::D3D_FEATURE_LEVEL_11_0;
use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::Common::*;
use windows::Win32::Graphics::Dxgi::*;
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::System::Threading::{CreateEventW, WaitForSingleObject};
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, RegisterClassW, WINDOW_EX_STYLE, WNDCLASSW, WS_OVERLAPPEDWINDOW,
};
use windows::core::{HRESULT, Interface, w};

use crate::log;

static PRESENT: AtomicUsize = AtomicUsize::new(0);
static PRESENT1: AtomicUsize = AtomicUsize::new(0);
static EXECUTE: AtomicUsize = AtomicUsize::new(0);

thread_local! {
    /// The direct queue this thread last submitted to.
    static QUEUE: Cell<usize> = const { Cell::new(0) };
}

type PresentFn = unsafe extern "system" fn(*mut c_void, u32, DXGI_PRESENT) -> HRESULT;
type Present1Fn = unsafe extern "system" fn(*mut c_void, u32, DXGI_PRESENT, *const DXGI_PRESENT_PARAMETERS) -> HRESULT;
type ExecuteFn = unsafe extern "system" fn(*mut c_void, u32, *const *mut c_void);

unsafe extern "system" fn execute_hook(queue: *mut c_void, n: u32, lists: *const *mut c_void) {
    if n > 0 {
        // SAFETY: the queue the call is made on.
        if let Some(q) = unsafe { ID3D12CommandQueue::from_raw_borrowed(&queue) } {
            if unsafe { q.GetDesc() }.Type == D3D12_COMMAND_LIST_TYPE_DIRECT {
                QUEUE.with(|c| c.set(queue as usize));
            }
        }
    }
    // SAFETY: the slot's function as it was.
    let f: ExecuteFn = unsafe { std::mem::transmute(EXECUTE.load(Ordering::Acquire)) };
    unsafe { f(queue, n, lists) }
}

unsafe extern "system" fn present_hook(sc: *mut c_void, sync: u32, flags: DXGI_PRESENT) -> HRESULT {
    if flags.0 & DXGI_PRESENT_TEST.0 == 0 {
        frame(sc);
    }
    // SAFETY: as above.
    let f: PresentFn = unsafe { std::mem::transmute(PRESENT.load(Ordering::Acquire)) };
    unsafe { f(sc, sync, flags) }
}

unsafe extern "system" fn present1_hook(
    sc: *mut c_void,
    sync: u32,
    flags: DXGI_PRESENT,
    params: *const DXGI_PRESENT_PARAMETERS,
) -> HRESULT {
    if flags.0 & DXGI_PRESENT_TEST.0 == 0 {
        frame(sc);
    }
    // SAFETY: as above.
    let f: Present1Fn = unsafe { std::mem::transmute(PRESENT1.load(Ordering::Acquire)) };
    unsafe { f(sc, sync, flags, params) }
}

/// One frame's recording: reused once the card is done with it.
struct Slot {
    allocator: ID3D12CommandAllocator,
    list: ID3D12GraphicsCommandList,
    upload: Option<(ID3D12Resource, u64)>,
    /// The fence value its last submission signals.
    value: u64,
}

/// What we keep on Larp's device. Three slots, so drawing the menu never
/// waits for the card; only a sample being read back does.
struct Gpu {
    device: ID3D12Device,
    slots: Vec<Slot>,
    next: usize,
    fence: ID3D12Fence,
    value: u64,
    event: HANDLE,
    readback: Option<(ID3D12Resource, u64)>,
    panel: Option<(Vec<(String, bool)>, crate::text::Painted)>,
}

struct Held(Option<Gpu>);
// SAFETY: used under the mutex only, from whichever thread presents.
unsafe impl Send for Held {}

static GPU: Mutex<Held> = Mutex::new(Held(None));

fn once(flag: &AtomicBool, text: &str) {
    if !flag.swap(true, Ordering::Relaxed) {
        log::line(text);
    }
}

fn frame(sc: *mut c_void) {
    if !larp_photo::on() && !crate::game::SHOT.load(Ordering::Relaxed) {
        return;
    }
    // Never unwind into the caller's frame.
    let _ = std::panic::catch_unwind(|| {
        // SAFETY: the swap chain being presented, on the presenting thread.
        unsafe { frame_inner(sc) };
    });
}

fn buffer(device: &ID3D12Device, size: u64, heap: D3D12_HEAP_TYPE, state: D3D12_RESOURCE_STATES) -> Option<ID3D12Resource> {
    let props = D3D12_HEAP_PROPERTIES { Type: heap, ..Default::default() };
    let desc = D3D12_RESOURCE_DESC {
        Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
        Width: size,
        Height: 1,
        DepthOrArraySize: 1,
        MipLevels: 1,
        SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
        Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        ..Default::default()
    };
    let mut r: Option<ID3D12Resource> = None;
    // SAFETY: plain creation.
    unsafe { device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, None, &mut r) }.ok()?;
    r
}

fn transition(res: &ID3D12Resource, before: D3D12_RESOURCE_STATES, after: D3D12_RESOURCE_STATES) -> D3D12_RESOURCE_BARRIER {
    D3D12_RESOURCE_BARRIER {
        Type: D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        Flags: D3D12_RESOURCE_BARRIER_FLAG_NONE,
        Anonymous: D3D12_RESOURCE_BARRIER_0 {
            Transition: ManuallyDrop::new(D3D12_RESOURCE_TRANSITION_BARRIER {
                // SAFETY: a borrowed pointer, not released by the barrier.
                pResource: unsafe { transmute_copy(res) },
                Subresource: D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                StateBefore: before,
                StateAfter: after,
            }),
        },
    }
}

fn placed(res: &ID3D12Resource, footprint: D3D12_PLACED_SUBRESOURCE_FOOTPRINT) -> D3D12_TEXTURE_COPY_LOCATION {
    D3D12_TEXTURE_COPY_LOCATION {
        // SAFETY: as above.
        pResource: unsafe { transmute_copy(res) },
        Type: D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
        Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { PlacedFootprint: footprint },
    }
}

fn whole(res: &ID3D12Resource) -> D3D12_TEXTURE_COPY_LOCATION {
    D3D12_TEXTURE_COPY_LOCATION {
        // SAFETY: as above.
        pResource: unsafe { transmute_copy(res) },
        Type: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
        Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { SubresourceIndex: 0 },
    }
}

fn footprint(device: &ID3D12Device, desc: &D3D12_RESOURCE_DESC) -> (D3D12_PLACED_SUBRESOURCE_FOOTPRINT, u64) {
    let mut f = D3D12_PLACED_SUBRESOURCE_FOOTPRINT::default();
    let mut total = 0u64;
    // SAFETY: outputs for one subresource.
    unsafe { device.GetCopyableFootprints(desc, 0, 1, 0, Some(&mut f), None, None, Some(&mut total)) };
    (f, total)
}

fn new_gpu(device: ID3D12Device) -> Option<Gpu> {
    // SAFETY: plain creation on a live device.
    unsafe {
        let mut slots = Vec::new();
        for _ in 0..3 {
            let allocator: ID3D12CommandAllocator = device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT).ok()?;
            let list: ID3D12GraphicsCommandList =
                device.CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, &allocator, None).ok()?;
            list.Close().ok()?;
            slots.push(Slot { allocator, list, upload: None, value: 0 });
        }
        let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE).ok()?;
        let event = CreateEventW(None, false, false, None).ok()?;
        Some(Gpu { device, slots, next: 0, fence, value: 0, event, readback: None, panel: None })
    }
}

/// Waits until the card has passed fence value `value`.
unsafe fn wait(fence: &ID3D12Fence, event: HANDLE, value: u64) {
    unsafe {
        if fence.GetCompletedValue() < value && fence.SetEventOnCompletion(value, event).is_ok() {
            WaitForSingleObject(event, 2000);
        }
    }
}

unsafe fn frame_inner(raw: *mut c_void) -> Option<()> {
    static NO_QUEUE: AtomicBool = AtomicBool::new(false);
    static FORMAT: AtomicBool = AtomicBool::new(false);
    static FIRST: AtomicBool = AtomicBool::new(false);
    unsafe {
        let sc = IDXGISwapChain::from_raw_borrowed(&raw)?.cast::<IDXGISwapChain3>().ok()?;
        let queue_raw = QUEUE.with(|c| c.get()) as *mut c_void;
        let Some(queue) = ID3D12CommandQueue::from_raw_borrowed(&queue_raw) else {
            once(&NO_QUEUE, "present: no queue seen on the presenting thread yet");
            return None;
        };
        let back: ID3D12Resource = sc.GetBuffer(sc.GetCurrentBackBufferIndex()).ok()?;
        let desc = back.GetDesc();
        let (w, h) = (desc.Width as u32, desc.Height);
        let order = match desc.Format {
            DXGI_FORMAT_R8G8B8A8_UNORM | DXGI_FORMAT_R8G8B8A8_UNORM_SRGB => larp_photo::Order::Rgba,
            DXGI_FORMAT_B8G8R8A8_UNORM | DXGI_FORMAT_B8G8R8A8_UNORM_SRGB => larp_photo::Order::Bgra,
            other => {
                once(&FORMAT, &format!("present: output format {} is not 8-bit colour (HDR?); photo mode cannot draw or save", other.0));
                larp_photo::with(|p| p.render = None);
                return None;
            }
        };
        once(&FIRST, &format!("present: photo mode drawing on a {w}x{h} output"));
        let (present, lines) = larp_photo::with(|p| {
            p.output = (w, h);
            (p.presented(), p.menu(Instant::now()))
        });
        let sample = match present {
            larp_photo::Present::Capture { sample } => Some(sample),
            _ => None,
        };
        // A screenshot the game asked for: this frame, as it is.
        let shot = sample.is_none() && crate::game::SHOT.swap(false, Ordering::AcqRel);

        let mut device: Option<ID3D12Device> = None;
        back.GetDevice(&mut device).ok()?;
        let device = device?;
        let mut held = GPU.lock().unwrap_or_else(|e| e.into_inner());
        if held.0.as_ref().is_none_or(|g| g.device.as_raw() != device.as_raw()) {
            held.0 = new_gpu(device);
        }
        let g = held.0.as_mut()?;

        // The panel, painted again only when its lines change.
        if g.panel.as_ref().is_none_or(|(l, _)| *l != lines) {
            g.panel = crate::text::paint(&lines, h as f32 / 1080.0).map(|p| (lines.clone(), p));
        }
        let panel = g.panel.as_ref().map(|(_, p)| p).filter(|p| !lines.is_empty() && p.width <= w && p.height <= h);

        let i = g.next;
        g.next = (g.next + 1) % g.slots.len();
        wait(&g.fence, g.event, g.slots[i].value);
        let slot = &mut g.slots[i];
        slot.allocator.Reset().ok()?;
        slot.list.Reset(&slot.allocator, None).ok()?;
        let list = &slot.list;
        let mut state = D3D12_RESOURCE_STATE_PRESENT;
        let to = |state: &mut D3D12_RESOURCE_STATES, next: D3D12_RESOURCE_STATES| {
            list.ResourceBarrier(&[transition(&back, *state, next)]);
            *state = next;
        };

        let mut read = None;
        if sample.is_some() || shot {
            let (f, total) = footprint(&g.device, &desc);
            if g.readback.as_ref().is_none_or(|(_, s)| *s < total) {
                g.readback = buffer(&g.device, total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST).map(|b| (b, total));
            }
            if let Some((rb, _)) = g.readback.as_ref() {
                to(&mut state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                list.CopyTextureRegion(&placed(rb, f), 0, 0, 0, &whole(&back), None);
                read = Some(f);
            }
        }

        if let Some(p) = panel {
            let pdesc = D3D12_RESOURCE_DESC {
                Dimension: D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                Width: u64::from(p.width),
                Height: p.height,
                DepthOrArraySize: 1,
                MipLevels: 1,
                Format: desc.Format,
                SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                ..Default::default()
            };
            let (f, total) = footprint(&g.device, &pdesc);
            if slot.upload.as_ref().is_none_or(|(_, s)| *s < total) {
                slot.upload = buffer(&g.device, total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ).map(|b| (b, total));
            }
            if let Some((up, _)) = slot.upload.as_ref() {
                let mut data = std::ptr::null_mut();
                if up.Map(0, None, Some(&mut data)).is_ok() {
                    let pitch = f.Footprint.RowPitch as usize;
                    let row = p.width as usize * 4;
                    for y in 0..p.height as usize {
                        let dst = std::slice::from_raw_parts_mut((data as *mut u8).add(y * pitch), row);
                        dst.copy_from_slice(&p.bgra[y * row..(y + 1) * row]);
                        if order == larp_photo::Order::Rgba {
                            for px in dst.chunks_exact_mut(4) {
                                px.swap(0, 2);
                            }
                        }
                    }
                    up.Unmap(0, None);
                    to(&mut state, D3D12_RESOURCE_STATE_COPY_DEST);
                    let x = (w - p.width) / 2;
                    let y = (h / 60).min(h - p.height);
                    list.CopyTextureRegion(&whole(&back), x, y, 0, &placed(up, f), None);
                }
            }
        }
        if state != D3D12_RESOURCE_STATE_PRESENT {
            to(&mut state, D3D12_RESOURCE_STATE_PRESENT);
        }
        list.Close().ok()?;
        queue.ExecuteCommandLists(&[Some(list.cast::<ID3D12CommandList>().ok()?)]);
        g.value += 1;
        let value = g.value;
        queue.Signal(&g.fence, value).ok()?;
        g.slots[i].value = value;
        if read.is_some() {
            wait(&g.fence, g.event, value);
        }

        if let (true, Some(f), Some((rb, _))) = (shot, read, g.readback.as_ref()) {
            let mut data = std::ptr::null_mut();
            if rb.Map(0, None, Some(&mut data)).is_ok() {
                let pitch = f.Footprint.RowPitch as usize;
                let mut rgba = Vec::with_capacity(w as usize * h as usize * 4);
                for y in 0..h as usize {
                    let row = std::slice::from_raw_parts((data as *const u8).add(y * pitch), w as usize * 4);
                    for px in row.chunks_exact(4) {
                        match order {
                            larp_photo::Order::Rgba => rgba.extend_from_slice(&[px[0], px[1], px[2], 255]),
                            larp_photo::Order::Bgra => rgba.extend_from_slice(&[px[2], px[1], px[0], 255]),
                        }
                    }
                }
                rb.Unmap(0, None);
                crate::png::save(rgba, w, h);
            }
        }
        if let (Some(sample), Some(f), Some((rb, _))) = (sample, read, g.readback.as_ref()) {
            let mut data = std::ptr::null_mut();
            if rb.Map(0, None, Some(&mut data)).is_ok() {
                let pitch = f.Footprint.RowPitch as usize;
                let rows = std::slice::from_raw_parts(data as *const u8, pitch * f.Footprint.Height as usize);
                let still = larp_photo::with(|p| p.add_frame(sample, w, h, rows, pitch, order, Instant::now()));
                rb.Unmap(0, None);
                if let Some((rgba, sw, sh)) = still {
                    crate::png::save(rgba, sw, sh);
                }
            }
        }
        Some(())
    }
}

unsafe extern "system" fn wndproc(h: HWND, m: u32, w: WPARAM, l: LPARAM) -> LRESULT {
    unsafe { DefWindowProcW(h, m, w, l) }
}

/// Reads a vtable slot of `object` and points it at `hook`.
unsafe fn slot(object: &impl Interface, index: usize, hook: usize, keep: &AtomicUsize) -> bool {
    unsafe {
        let vtable = *(object.as_raw() as *const usize);
        match crate::hook::swap_pointer(vtable + index * 8, hook) {
            Some(was) if was != hook => {
                keep.store(was, Ordering::Release);
                true
            }
            _ => false,
        }
    }
}

pub fn install() {
    // Wait for Larp to load Direct3D 12 (so its own choice of runtime stands).
    let mut waited = 0;
    // SAFETY: plain queries.
    while unsafe { GetModuleHandleW(w!("D3D12Core.dll")) }.is_err() {
        std::thread::sleep(Duration::from_millis(250));
        waited += 1;
        if waited > 2400 {
            log::line("present: Direct3D 12 never loaded; photo mode cannot draw");
            return;
        }
    }
    std::thread::sleep(Duration::from_millis(500));
    // SAFETY: a hidden window and a small swap chain of our own, kept for the process'
    // life so the vtables they point at stay loaded.
    let r = unsafe {
        (|| -> windows::core::Result<()> {
            let instance = GetModuleHandleW(None)?;
            let class = WNDCLASSW {
                lpfnWndProc: Some(wndproc),
                hInstance: instance.into(),
                lpszClassName: w!("LarpPhotoProbe"),
                ..Default::default()
            };
            RegisterClassW(&class);
            let hwnd = CreateWindowExW(
                WINDOW_EX_STYLE(0),
                w!("LarpPhotoProbe"),
                w!(""),
                WS_OVERLAPPEDWINDOW,
                0,
                0,
                64,
                64,
                None,
                None,
                Some(instance.into()),
                None,
            )?;
            let factory: IDXGIFactory2 = CreateDXGIFactory2(DXGI_CREATE_FACTORY_FLAGS(0))?;
            let mut device: Option<ID3D12Device> = None;
            D3D12CreateDevice(None, D3D_FEATURE_LEVEL_11_0, &mut device)?;
            let device = device.ok_or_else(windows::core::Error::empty)?;
            let queue: ID3D12CommandQueue = device
                .CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC { Type: D3D12_COMMAND_LIST_TYPE_DIRECT, ..Default::default() })?;
            let desc = DXGI_SWAP_CHAIN_DESC1 {
                Width: 64,
                Height: 64,
                Format: DXGI_FORMAT_R8G8B8A8_UNORM,
                SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                BufferUsage: DXGI_USAGE_RENDER_TARGET_OUTPUT,
                BufferCount: 2,
                SwapEffect: DXGI_SWAP_EFFECT_FLIP_DISCARD,
                ..Default::default()
            };
            let sc = factory.CreateSwapChainForHwnd(&queue, hwnd, &desc, None, None)?;
            // IDXGISwapChain::Present is slot 8, IDXGISwapChain1::Present1 slot 22,
            // ID3D12CommandQueue::ExecuteCommandLists slot 10.
            let a = slot(&queue, 10, execute_hook as usize, &EXECUTE);
            let b = slot(&sc, 8, present_hook as usize, &PRESENT);
            let c = slot(&sc, 22, present1_hook as usize, &PRESENT1);
            log::line(&format!("present: hooks placed (submit {a}, present {b}, present1 {c})"));
            std::mem::forget((factory, device, queue, sc));
            Ok(())
        })()
    };
    if let Err(e) = r {
        log::line(&format!("present: hooks not placed: {e}"));
    }
}
