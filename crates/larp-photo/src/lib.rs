//! Photo mode (milestone 1): F8, or R1 + d-pad right on a pad, freezes the
//! world and hands the camera to the player; a still is then made of many
//! frames, each drawn a fraction of a pixel apart, averaged in linear
//! light and saved as a PNG.
//!
//! This crate holds the state and the logic only. Three places call it:
//! - the input poll (`larp_hle::modules::gameinput`) gives it the pads and
//!   keys each poll ([`input`]); while it is on the title gets none;
//! - the hook after the title's camera update (`apps/larp` hooks) asks it
//!   for the camera to write ([`camera`]) and whether to hold time;
//! - the present path (`larp_gpu::host`) asks whether to read this frame
//!   back ([`presented`]) and hands it the pixels ([`add_frame`]), and
//!   draws [`menu`] over everything else.

pub mod accum;
pub mod camera;

use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

pub use accum::{Accumulator, Order};
pub use camera::{Camera, LAYOUT, Layout, Rows};

/// Pad buttons, GameInput's bits (as `larp_hle`'s poll has them).
pub mod pad {
    pub const MENU: u32 = 0x1; // Options
    pub const VIEW: u32 = 0x2; // Create
    pub const A: u32 = 0x4; // Cross
    pub const B: u32 = 0x8; // Circle
    pub const X: u32 = 0x10; // Square
    pub const Y: u32 = 0x20; // Triangle
    pub const UP: u32 = 0x40;
    pub const DOWN: u32 = 0x80;
    pub const LEFT: u32 = 0x100;
    pub const RIGHT: u32 = 0x200;
    pub const LB: u32 = 0x400; // L1
    pub const RB: u32 = 0x800; // R1
    pub const LS: u32 = 0x1000; // L3
    pub const RS: u32 = 0x2000; // R3
}

/// Virtual keys read.
mod vk {
    pub const TAB: u8 = 0x09;
    pub const ENTER: u8 = 0x0D;
    pub const SHIFT: u8 = 0x10;
    pub const CTRL: u8 = 0x11;
    pub const ESC: u8 = 0x1B;
    pub const SPACE: u8 = 0x20;
    pub const LEFT: u8 = 0x25;
    pub const UP: u8 = 0x26;
    pub const RIGHT: u8 = 0x27;
    pub const DOWN: u8 = 0x28;
    pub const A: u8 = 0x41;
    pub const C: u8 = 0x43;
    pub const D: u8 = 0x44;
    pub const E: u8 = 0x45;
    pub const F: u8 = 0x46;
    pub const H: u8 = 0x48;
    pub const Q: u8 = 0x51;
    pub const R: u8 = 0x52;
    pub const S: u8 = 0x53;
    pub const W: u8 = 0x57;
    pub const Z: u8 = 0x5A;
    pub const F8: u8 = 0x77;
    pub const LSHIFT: u8 = 0xA0;
    pub const LCTRL: u8 = 0xA2;
}

/// One pad as the poll sees it.
#[derive(Debug, Clone, Copy, Default)]
pub struct Pad {
    pub buttons: u32,
    pub left_trigger: f32,
    pub right_trigger: f32,
    pub left_x: f32,
    pub left_y: f32,
    pub right_x: f32,
    pub right_y: f32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Mode {
    /// Sticks fly the camera.
    Fly,
    /// The d-pad drives the menu; sticks still fly.
    Menu,
}

/// The menu's rows.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Item {
    Speed,
    Fov,
    Roll,
    Samples,
    Settle,
    Freeze,
    HideHud,
    Render,
    Exit,
}

pub const ITEMS: [Item; 9] = [
    Item::Speed,
    Item::Fov,
    Item::Roll,
    Item::Samples,
    Item::Settle,
    Item::Freeze,
    Item::HideHud,
    Item::Render,
    Item::Exit,
];

pub const SAMPLE_STEPS: [u32; 7] = [1, 4, 8, 16, 32, 64, 128];

#[derive(Debug, Clone)]
pub struct Settings {
    /// Metres per second at full stick.
    pub speed: f32,
    /// Degrees per second at full stick.
    pub turn: f32,
    pub samples: u32,
    /// Frames each sample is held before it is read back: the frames in
    /// flight between the camera hook and the present, plus one.
    pub settle: u32,
    pub freeze: bool,
    pub hide_hud: bool,
}

impl Default for Settings {
    fn default() -> Self {
        Self {
            speed: 6.0,
            turn: 90.0,
            samples: 32,
            settle: 4,
            freeze: true,
            hide_hud: true,
        }
    }
}

/// A still being made.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Render {
    pub sample: u32,
    pub held: u32,
}

/// What the present path is asked to do with this frame.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Present {
    /// Photo mode is off: nothing.
    Off,
    /// On, not rendering: draw the menu (unless hidden).
    Live,
    /// Rendering, the sample not settled yet: show the progress only.
    Wait,
    /// Read this frame back and give it to [`add_frame`].
    Capture { sample: u32 },
}

pub struct Photo {
    pub on: bool,
    pub mode: Mode,
    pub cam: Option<Camera>,
    pub settings: Settings,
    pub selected: usize,
    pub menu_hidden: bool,
    /// The output's size, as the present last saw it.
    pub output: (u32, u32),
    pub render: Option<Render>,
    pub accum: Option<Accumulator>,
    /// The last message for the screen and when it was set.
    pub note: Option<(String, Instant)>,
    prev_buttons: u32,
    prev_keys: Vec<u8>,
    last_poll: Option<Instant>,
    options_down: Option<Instant>,
    repeat: Option<(u32, Instant)>,
    /// Inputs held when photo mode closed, swallowed until let go.
    swallow: Option<(u32, Vec<u8>, Instant)>,
}

impl Default for Photo {
    fn default() -> Self {
        Self {
            on: false,
            mode: Mode::Fly,
            cam: None,
            settings: Settings::default(),
            selected: 0,
            menu_hidden: false,
            output: (1920, 1080),
            render: None,
            accum: None,
            note: None,
            prev_buttons: 0,
            prev_keys: Vec::new(),
            last_poll: None,
            options_down: None,
            repeat: None,
            swallow: None,
        }
    }
}

const DEAD: f32 = 0.15;
fn dz(v: f32) -> f32 {
    if v.abs() < DEAD {
        0.0
    } else {
        (v - DEAD.copysign(v)) / (1.0 - DEAD)
    }
}

const RENDER_HOLD: Duration = Duration::from_millis(800);
const REPEAT_AFTER: Duration = Duration::from_millis(350);
const REPEAT_EVERY: Duration = Duration::from_millis(90);
const SWALLOW_MAX: Duration = Duration::from_secs(2);

impl Photo {
    fn say(&mut self, s: impl Into<String>, now: Instant) {
        self.note = Some((s.into(), now));
    }

    fn open(&mut self) {
        self.on = true;
        self.mode = Mode::Fly;
        self.cam = None; // taken from the title's camera at the next camera update
        self.render = None;
        self.accum = None;
        self.menu_hidden = false;
    }

    fn close(&mut self, buttons: u32, keys: &[u8], now: Instant) {
        self.on = false;
        self.render = None;
        self.accum = None;
        self.cam = None;
        self.swallow = Some((buttons, keys.to_vec(), now + SWALLOW_MAX));
    }

    fn start_render(&mut self, now: Instant) {
        if self.cam.is_none() {
            return;
        }
        self.render = Some(Render { sample: 0, held: 0 });
        self.accum = None;
        self.say(format!("Rendering {} samples", self.settings.samples), now);
    }

    fn change(&mut self, item: Item, dir: i32, now: Instant) {
        let s = &mut self.settings;
        match item {
            Item::Speed => {
                s.speed = (s.speed * if dir > 0 { 1.5 } else { 1.0 / 1.5 }).clamp(0.25, 400.0)
            }
            Item::Fov => {
                if let Some(c) = self.cam.as_mut() {
                    c.fov = (c.fov + dir as f32 * 2.0).clamp(camera::FOV_MIN, camera::FOV_MAX);
                }
            }
            Item::Roll => {
                if let Some(c) = self.cam.as_mut() {
                    c.roll += (dir as f32 * 2.0).to_radians();
                }
            }
            Item::Samples => {
                let i = SAMPLE_STEPS
                    .iter()
                    .position(|&n| n >= s.samples)
                    .unwrap_or(0) as i32;
                s.samples =
                    SAMPLE_STEPS[(i + dir).clamp(0, SAMPLE_STEPS.len() as i32 - 1) as usize];
            }
            Item::Settle => s.settle = (s.settle as i32 + dir).clamp(1, 12) as u32,
            Item::Freeze => s.freeze = !s.freeze,
            Item::HideHud => s.hide_hud = !s.hide_hud,
            Item::Render | Item::Exit => {
                let _ = now;
            }
        }
    }

    /// One poll. Returns whether the title is to be given no input.
    pub fn input(&mut self, pads: &[Pad], keys: &[u8], now: Instant) -> bool {
        let dt = self
            .last_poll
            .map_or(0.0, |t| now.saturating_duration_since(t).as_secs_f32())
            .min(0.1);
        self.last_poll = Some(now);
        let buttons = pads.iter().fold(0, |b, p| b | p.buttons);
        let pressed = buttons & !self.prev_buttons;
        let held_key = |k: u8| keys.contains(&k);
        let prev_keys = std::mem::take(&mut self.prev_keys);
        let new_key = |k: u8| keys.contains(&k) && !prev_keys.contains(&k);
        let chord = (buttons & (pad::RB | pad::RIGHT)) == (pad::RB | pad::RIGHT)
            && (pressed & (pad::RB | pad::RIGHT)) != 0;
        let toggle = chord || new_key(vk::F8);
        let result = self.step(
            pads, keys, buttons, pressed, toggle, dt, now, &held_key, &new_key,
        );
        self.prev_buttons = buttons;
        self.prev_keys = keys.to_vec();
        result
    }

    #[allow(clippy::too_many_arguments)]
    fn step(
        &mut self,
        pads: &[Pad],
        keys: &[u8],
        buttons: u32,
        pressed: u32,
        toggle: bool,
        dt: f32,
        now: Instant,
        held_key: &dyn Fn(u8) -> bool,
        new_key: &dyn Fn(u8) -> bool,
    ) -> bool {
        if !self.on {
            if let Some((b, k, until)) = &self.swallow {
                let still = (buttons & b) != 0 || k.iter().any(|x| keys.contains(x));
                if still && now < *until {
                    return true;
                }
                self.swallow = None;
            }
            if toggle {
                self.open();
                self.say("Photo mode", now);
                return true;
            }
            return false;
        }
        if toggle {
            self.close(buttons, keys, now);
            return true;
        }
        // While a still is being made, only cancelling is listened to.
        if self.render.is_some() {
            if pressed & pad::B != 0 || new_key(vk::ESC) {
                self.render = None;
                self.accum = None;
                self.say("Render cancelled", now);
            }
            return true;
        }
        if pressed & pad::X != 0 || new_key(vk::TAB) {
            self.mode = if self.mode == Mode::Fly {
                Mode::Menu
            } else {
                Mode::Fly
            };
        }
        if pressed & pad::LS != 0 || new_key(vk::H) {
            self.menu_hidden = !self.menu_hidden;
        }
        // Hold Options to render; Ctrl+Enter on the keyboard.
        if buttons & pad::MENU != 0 {
            let since = *self.options_down.get_or_insert(now);
            if now.saturating_duration_since(since) >= RENDER_HOLD {
                self.options_down = None;
                self.start_render(now);
                return true;
            }
        } else {
            self.options_down = None;
        }
        if new_key(vk::ENTER) && (held_key(vk::CTRL) || held_key(vk::LCTRL)) {
            self.start_render(now);
            return true;
        }

        // The menu: d-pad or arrows (arrows only when in menu mode).
        let menu = self.mode == Mode::Menu;
        if menu {
            let mut dirs = buttons & (pad::UP | pad::DOWN | pad::LEFT | pad::RIGHT);
            for (k, b) in [
                (vk::UP, pad::UP),
                (vk::DOWN, pad::DOWN),
                (vk::LEFT, pad::LEFT),
                (vk::RIGHT, pad::RIGHT),
            ] {
                if held_key(k) {
                    dirs |= b;
                }
            }
            let fire = match self.repeat {
                Some((d, _)) if d != dirs => {
                    self.repeat = (dirs != 0).then_some((dirs, now + REPEAT_AFTER));
                    dirs
                }
                None if dirs != 0 => {
                    self.repeat = Some((dirs, now + REPEAT_AFTER));
                    dirs
                }
                Some((d, at)) if now >= at => {
                    self.repeat = Some((d, now + REPEAT_EVERY));
                    d
                }
                _ => {
                    if dirs == 0 {
                        self.repeat = None;
                    }
                    0
                }
            };
            let n = ITEMS.len();
            if fire & pad::UP != 0 {
                self.selected = (self.selected + n - 1) % n;
            }
            if fire & pad::DOWN != 0 {
                self.selected = (self.selected + 1) % n;
            }
            let item = ITEMS[self.selected];
            if fire & pad::LEFT != 0 {
                self.change(item, -1, now);
            }
            if fire & pad::RIGHT != 0 {
                self.change(item, 1, now);
            }
            if pressed & pad::A != 0 || new_key(vk::ENTER) || new_key(vk::SPACE) {
                match item {
                    Item::Render => self.start_render(now),
                    Item::Exit => {
                        self.close(buttons, keys, now);
                        return true;
                    }
                    Item::Freeze | Item::HideHud => self.change(item, 1, now),
                    _ => {}
                }
            }
            if pressed & pad::B != 0 || new_key(vk::ESC) {
                self.mode = Mode::Fly;
            }
        } else if pressed & pad::B != 0 || new_key(vk::ESC) {
            self.close(buttons, keys, now);
            return true;
        }

        // Flying: always, in both modes.
        let Some(cam) = self.cam.as_mut() else {
            return true;
        };
        let p = pads.iter().copied().max_by(|a, b| {
            let m = |p: &Pad| {
                p.left_x.abs()
                    + p.left_y.abs()
                    + p.right_x.abs()
                    + p.right_y.abs()
                    + p.left_trigger
                    + p.right_trigger
            };
            m(a).total_cmp(&m(b))
        });
        let p = p.unwrap_or_default();
        let key = |k: u8| if held_key(k) { 1.0 } else { 0.0 };
        let mut mov = [dz(p.left_x), dz(p.left_y), p.right_trigger - p.left_trigger];
        mov[0] += key(vk::D) - key(vk::A);
        mov[1] += key(vk::W) - key(vk::S);
        mov[2] += key(vk::E) - key(vk::Q);
        let mut look = [dz(p.right_x), dz(p.right_y)];
        if !menu {
            look[0] += key(vk::RIGHT) - key(vk::LEFT);
            look[1] += key(vk::UP) - key(vk::DOWN);
        }
        let mut roll = key(vk::C) - key(vk::Z);
        let mut zoom = key(vk::R) - key(vk::F);
        if !menu {
            // D-pad in fly mode: left/right roll, up/down zoom (not while R1 is
            // held: R1 + right is the toggle).
            if buttons & pad::RB == 0 {
                roll += f32::from(buttons & pad::RIGHT != 0) - f32::from(buttons & pad::LEFT != 0);
            }
            zoom += f32::from(buttons & pad::UP != 0) - f32::from(buttons & pad::DOWN != 0);
        }
        if pressed & pad::RS != 0 {
            cam.roll = 0.0;
        }
        let fast = buttons & pad::A != 0 && !menu || held_key(vk::SHIFT) || held_key(vk::LSHIFT);
        let slow = buttons & pad::LB != 0;
        let speed = self.settings.speed
            * if fast {
                4.0
            } else if slow {
                0.25
            } else {
                1.0
            };
        cam.fly(mov, look, roll, zoom, speed, self.settings.turn, dt);
        true
    }

    /// At the camera update. `title` is the camera the title computed this
    /// frame; returns the camera to write instead, if any, already
    /// jittered for the sample being made.
    pub fn camera(&mut self, title: &Rows, title_fov: f32) -> Option<(Rows, f32)> {
        let height = self.output.1;
        if !self.on {
            return None;
        }
        let cam = *self
            .cam
            .get_or_insert_with(|| Camera::from_rows(title, LAYOUT, title_fov));
        let cam = match self.render {
            Some(r) if self.settings.samples > 1 => {
                let (jx, jy) = accum::jitter(r.sample);
                cam.jittered(jx, jy, height)
            }
            _ => cam,
        };
        Some((cam.to_rows(LAYOUT), cam.fov))
    }

    /// Whether time is to be held still now.
    pub fn freeze(&self) -> bool {
        self.on && (self.settings.freeze || self.render.is_some())
    }

    /// At each present.
    pub fn presented(&mut self) -> Present {
        if !self.on {
            return Present::Off;
        }
        let Some(r) = self.render.as_mut() else {
            return Present::Live;
        };
        r.held += 1;
        if r.held >= self.settings.settle {
            Present::Capture { sample: r.sample }
        } else {
            Present::Wait
        }
    }

    /// The frame read back for `sample`. Returns the finished still (RGBA8,
    /// width, height) when it was the last.
    #[allow(clippy::too_many_arguments)]
    pub fn add_frame(
        &mut self,
        sample: u32,
        width: u32,
        height: u32,
        data: &[u8],
        pitch: usize,
        order: Order,
        now: Instant,
    ) -> Option<(Vec<u8>, u32, u32)> {
        let r = self.render?;
        if r.sample != sample {
            return None;
        }
        let a = self
            .accum
            .get_or_insert_with(|| Accumulator::new(width, height));
        if a.width != width || a.height != height {
            // The output was resized mid-render: start over.
            self.render = Some(Render { sample: 0, held: 0 });
            self.accum = None;
            return None;
        }
        a.add(data, pitch, order);
        let next = sample + 1;
        if next >= self.settings.samples.max(1) {
            let still = a.resolve();
            self.render = None;
            self.accum = None;
            self.say("Saved", now);
            Some((still, width, height))
        } else {
            self.render = Some(Render {
                sample: next,
                held: 0,
            });
            None
        }
    }

    /// The menu's lines: (text, selected). Empty when nothing is to be shown.
    pub fn menu(&self, now: Instant) -> Vec<(String, bool)> {
        if !self.on {
            return Vec::new();
        }
        let note = self
            .note
            .as_ref()
            .filter(|(_, t)| now.saturating_duration_since(*t) < Duration::from_secs(3));
        if let Some(r) = self.render {
            return vec![(
                format!(
                    "Rendering {}/{}   Circle / Esc: cancel",
                    r.sample + 1,
                    self.settings.samples
                ),
                false,
            )];
        }
        if self.menu_hidden {
            return Vec::new();
        }
        let mut lines = vec![(
            match self.mode {
                Mode::Fly => "PHOTO MODE  - Fly   Square/Tab: menu   L3/H: hide   hold Options / Ctrl+Enter: render".to_string(),
                Mode::Menu => "PHOTO MODE  - Menu  Square/Tab: fly    Cross: select   Circle: back".to_string(),
            },
            false,
        )];
        if self.mode == Mode::Menu {
            let s = &self.settings;
            let fov = self.cam.map_or(0.0, |c| c.fov);
            let roll = self.cam.map_or(0.0, |c| c.roll.to_degrees());
            let onoff = |b: bool| if b { "On" } else { "Off" };
            for (i, item) in ITEMS.iter().enumerate() {
                let text = match item {
                    Item::Speed => format!("Speed        < {:.1} m/s >", s.speed),
                    Item::Fov => format!("Field of view < {fov:.0} deg >"),
                    Item::Roll => format!("Roll         < {roll:.0} deg >"),
                    Item::Samples => format!("Samples      < {} >", s.samples),
                    Item::Settle => format!("Settle frames < {} >", s.settle),
                    Item::Freeze => format!("Freeze world  {}", onoff(s.freeze)),
                    Item::HideHud => format!("Hide HUD      {} (not yet)", onoff(s.hide_hud)),
                    Item::Render => "Render".to_string(),
                    Item::Exit => "Exit photo mode".to_string(),
                };
                lines.push((text, i == self.selected));
            }
        }
        if let Some((n, _)) = note {
            lines.push((n.clone(), false));
        }
        lines
    }
}

static STATE: Mutex<Option<Photo>> = Mutex::new(None);
static ON: AtomicBool = AtomicBool::new(false);
static HIDE_HUD: AtomicBool = AtomicBool::new(false);

/// The shared state, made on first use.
pub fn with<R>(f: impl FnOnce(&mut Photo) -> R) -> R {
    let mut g = STATE.lock().unwrap_or_else(|e| e.into_inner());
    let p = g.get_or_insert_with(Photo::default);
    let r = f(p);
    ON.store(p.on, Ordering::Relaxed);
    HIDE_HUD.store(p.on && p.settings.hide_hud, Ordering::Relaxed);
    r
}

/// Whether photo mode is on, without the lock (for every draw).
pub fn on() -> bool {
    ON.load(Ordering::Relaxed)
}

/// Whether the title's interface is to be left out, without the lock.
pub fn hides_hud() -> bool {
    HIDE_HUD.load(Ordering::Relaxed)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn rows() -> Rows {
        Camera {
            pos: [1.0, 2.0, 3.0],
            yaw: 0.0,
            pitch: 0.0,
            roll: 0.0,
            fov: 50.0,
        }
        .to_rows(LAYOUT)
    }

    #[test]
    fn f8_opens_and_the_title_gets_nothing_then_f8_closes_and_is_swallowed() {
        let mut p = Photo::default();
        let t = Instant::now();
        assert!(!p.input(&[], &[], t));
        assert!(p.input(&[], &[vk::F8], t));
        assert!(p.on);
        assert!(p.input(&[], &[], t));
        assert!(p.input(&[], &[vk::F8], t));
        assert!(!p.on);
        // F8 still held: swallowed.
        assert!(p.input(&[], &[vk::F8], t));
        assert!(!p.input(&[], &[], t));
    }

    #[test]
    fn r1_then_right_is_the_chord_but_right_alone_is_not() {
        let mut p = Photo::default();
        let t = Instant::now();
        let pad = |b| Pad {
            buttons: b,
            ..Default::default()
        };
        assert!(!p.input(&[pad(pad::RIGHT)], &[], t));
        assert!(!p.input(&[pad(0)], &[], t));
        assert!(!p.input(&[pad(pad::RB)], &[], t));
        assert!(p.input(&[pad(pad::RB | pad::RIGHT)], &[], t));
        assert!(p.on);
    }

    #[test]
    fn the_camera_starts_where_the_title_was_and_flies() {
        let mut p = Photo::default();
        let t = Instant::now();
        p.input(&[], &[vk::F8], t);
        let (r, _) = p.camera(&rows(), 50.0).unwrap();
        assert_eq!(r[3][..3], [1.0, 2.0, 3.0]);
        p.input(&[], &[vk::W], t);
        p.input(&[], &[vk::W], t + Duration::from_millis(100));
        let (r, _) = p.camera(&rows(), 50.0).unwrap();
        assert!(r[3][1] > 2.0);
    }

    #[test]
    fn a_render_holds_each_sample_and_ends_with_a_still() {
        let mut p = Photo::default();
        let t = Instant::now();
        p.input(&[], &[vk::F8], t);
        p.camera(&rows(), 50.0);
        p.settings.samples = 4;
        p.settings.settle = 2;
        p.input(&[], &[vk::CTRL, vk::ENTER], t);
        assert!(p.render.is_some());
        let px = [128u8; 4 * 4 * 4];
        let mut done = None;
        for _ in 0..20 {
            match p.presented() {
                Present::Capture { sample } => {
                    if let Some(s) = p.add_frame(sample, 4, 4, &px, 16, Order::Rgba, t) {
                        done = Some(s);
                        break;
                    }
                }
                Present::Wait => {}
                other => panic!("{other:?}"),
            }
        }
        let (img, w, h) = done.expect("a still");
        assert_eq!((w, h), (4, 4));
        assert_eq!(img[0], 128);
        assert!(p.render.is_none());
    }

    #[test]
    fn jittered_samples_differ_from_the_live_camera() {
        let mut p = Photo::default();
        let t = Instant::now();
        p.input(&[], &[vk::F8], t);
        let (live, _) = p.camera(&rows(), 50.0).unwrap();
        p.render = Some(Render { sample: 3, held: 0 });
        let (j, _) = p.camera(&rows(), 50.0).unwrap();
        assert_ne!(live[1], j[1]);
        assert_eq!(live[3], j[3]);
    }

    #[test]
    fn menu_mode_changes_samples_with_the_dpad() {
        let mut p = Photo::default();
        let t = Instant::now();
        let pad = |b| Pad {
            buttons: b,
            ..Default::default()
        };
        p.input(&[], &[vk::F8], t);
        p.input(&[pad(pad::X)], &[], t);
        assert_eq!(p.mode, Mode::Menu);
        p.selected = ITEMS.iter().position(|&i| i == Item::Samples).unwrap();
        p.input(&[pad(0)], &[], t);
        p.input(&[pad(pad::RIGHT)], &[], t);
        assert_eq!(p.settings.samples, 64);
    }

    #[test]
    fn holding_options_starts_a_render() {
        let mut p = Photo::default();
        let t = Instant::now();
        let pad = |b| Pad {
            buttons: b,
            ..Default::default()
        };
        p.input(&[], &[vk::F8], t);
        p.camera(&rows(), 50.0);
        p.input(&[pad(pad::MENU)], &[], t);
        assert!(p.render.is_none());
        p.input(&[pad(pad::MENU)], &[], t + Duration::from_secs(1));
        assert!(p.render.is_some());
    }
}
