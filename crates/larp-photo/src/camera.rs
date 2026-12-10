//! The free camera: a position, yaw, pitch and roll, and a vertical field
//! of view, read from and written as the title's camera matrix.
//!
//! The title keeps its camera at `cam_mat_base` as four rows of four
//! floats. The order of the three axis rows is [`Layout`]; the world is
//! Z up. The default is RAGE's own world-matrix order (right, forward,
//! up, position); if the in-game test shows the camera looking along the
//! wrong axis, the layout is the one thing to change.

/// Which row of the matrix holds which axis. `back` rows are stored as the
/// negated forward vector.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Layout {
    /// right, forward, up, position (RAGE world matrix).
    RightForwardUp,
    /// right, up, back, position (view-style, as the viewport records).
    RightUpBack,
}

pub const LAYOUT: Layout = Layout::RightForwardUp;

pub type Rows = [[f32; 4]; 4];

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Camera {
    pub pos: [f32; 3],
    /// Radians about world Z; 0 looks along +Y.
    pub yaw: f32,
    /// Radians, up positive, kept inside ±89°.
    pub pitch: f32,
    /// Radians about the view direction.
    pub roll: f32,
    /// Vertical field of view, degrees.
    pub fov: f32,
}

pub const PITCH_LIMIT: f32 = 89.0 * std::f32::consts::PI / 180.0;
pub const FOV_MIN: f32 = 5.0;
pub const FOV_MAX: f32 = 120.0;

fn cross(a: [f32; 3], b: [f32; 3]) -> [f32; 3] {
    [
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    ]
}
fn dot(a: [f32; 3], b: [f32; 3]) -> f32 {
    a[0] * b[0] + a[1] * b[1] + a[2] * b[2]
}
fn norm(a: [f32; 3]) -> [f32; 3] {
    let l = dot(a, a).sqrt();
    if l < 1e-6 {
        a
    } else {
        [a[0] / l, a[1] / l, a[2] / l]
    }
}
fn xyz(r: [f32; 4]) -> [f32; 3] {
    [r[0], r[1], r[2]]
}
fn neg(a: [f32; 3]) -> [f32; 3] {
    [-a[0], -a[1], -a[2]]
}

/// The camera's axes: right, forward, up.
#[derive(Debug, Clone, Copy)]
pub struct Basis {
    pub right: [f32; 3],
    pub forward: [f32; 3],
    pub up: [f32; 3],
}

impl Camera {
    pub fn basis(&self) -> Basis {
        let (sy, cy) = self.yaw.sin_cos();
        let (sp, cp) = self.pitch.sin_cos();
        // yaw 0 looks along +Y, positive yaw turns left (towards -X), as RAGE headings do.
        let forward = [-sy * cp, cy * cp, sp];
        let flat_right = [cy, sy, 0.0];
        let up0 = cross(flat_right, forward);
        let (sr, cr) = self.roll.sin_cos();
        let right = [
            flat_right[0] * cr + up0[0] * sr,
            flat_right[1] * cr + up0[1] * sr,
            flat_right[2] * cr + up0[2] * sr,
        ];
        let up = cross(right, forward);
        Basis {
            right: norm(right),
            forward: norm(forward),
            up: norm(up),
        }
    }

    pub fn to_rows(&self, layout: Layout) -> Rows {
        let b = self.basis();
        let row = |v: [f32; 3]| [v[0], v[1], v[2], 0.0];
        let pos = [self.pos[0], self.pos[1], self.pos[2], 1.0];
        match layout {
            Layout::RightForwardUp => [row(b.right), row(b.forward), row(b.up), pos],
            Layout::RightUpBack => [row(b.right), row(b.up), row(neg(b.forward)), pos],
        }
    }

    pub fn from_rows(rows: &Rows, layout: Layout, fov: f32) -> Camera {
        let (right, forward) = match layout {
            Layout::RightForwardUp => (xyz(rows[0]), xyz(rows[1])),
            Layout::RightUpBack => (xyz(rows[0]), neg(xyz(rows[2]))),
        };
        let forward = norm(forward);
        let pitch = forward[2]
            .clamp(-1.0, 1.0)
            .asin()
            .clamp(-PITCH_LIMIT, PITCH_LIMIT);
        let yaw = (-forward[0]).atan2(forward[1]);
        // Roll: the angle of the matrix's right from the level right.
        let flat_right = [yaw.cos(), yaw.sin(), 0.0];
        let level_up = cross(flat_right, forward);
        let r = norm(right);
        let roll = dot(r, level_up).atan2(dot(r, flat_right));
        let fov = if fov.is_finite() && fov > 0.0 {
            fov.clamp(FOV_MIN, FOV_MAX)
        } else {
            50.0
        };
        Camera {
            pos: xyz(rows[3]),
            yaw,
            pitch,
            roll,
            fov,
        }
    }

    /// One step of flying. `mov` is (strafe right, forward, rise) in -1..1,
    /// `look` is (turn right, look up) in -1..1, `speed` metres per second,
    /// `turn` degrees per second at full stick.
    pub fn fly(
        &mut self,
        mov: [f32; 3],
        look: [f32; 2],
        roll: f32,
        zoom: f32,
        speed: f32,
        turn: f32,
        dt: f32,
    ) {
        let k = turn.to_radians() * dt;
        // Slower turning when zoomed in, so a long lens stays controllable.
        let k = k * (self.fov / 50.0).clamp(0.1, 2.0);
        self.yaw -= look[0] * k;
        self.pitch = (self.pitch + look[1] * k).clamp(-PITCH_LIMIT, PITCH_LIMIT);
        self.roll += roll * k * 0.5;
        self.fov = (self.fov * (1.0 - zoom * dt)).clamp(FOV_MIN, FOV_MAX);
        let b = self.basis();
        let flat_fwd = norm([b.forward[0], b.forward[1], 0.0]);
        let flat_right = norm([b.right[0], b.right[1], 0.0]);
        for i in 0..3 {
            self.pos[i] += (flat_right[i] * mov[0] + flat_fwd[i] * mov[1]) * speed * dt;
        }
        self.pos[2] += mov[2] * speed * dt;
        let tau = std::f32::consts::TAU;
        self.yaw = (self.yaw + std::f32::consts::PI).rem_euclid(tau) - std::f32::consts::PI;
    }

    /// This camera turned by a fraction of a pixel: `jx`, `jy` in pixels
    /// (right, up) on an image `height` pixels tall. Used to jitter the
    /// frames that make one supersampled still.
    pub fn jittered(&self, jx: f32, jy: f32, height: u32) -> Camera {
        let rad_per_px = self.fov.to_radians() / height.max(1) as f32;
        let mut c = *self;
        // Rotate in the camera's own frame: about its up for x, its right for y.
        let b = self.basis();
        let ax = -jx * rad_per_px;
        let ay = jy * rad_per_px;
        let f = b.forward;
        let f = [
            f[0] + b.right[0] * -ax + b.up[0] * ay,
            f[1] + b.right[1] * -ax + b.up[1] * ay,
            f[2] + b.right[2] * -ax + b.up[2] * ay,
        ];
        let f = norm(f);
        c.pitch = f[2].clamp(-1.0, 1.0).asin();
        c.yaw = (-f[0]).atan2(f[1]);
        c
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn close(a: f32, b: f32) -> bool {
        (a - b).abs() < 1e-4
    }

    #[test]
    fn rows_round_trip_in_both_layouts() {
        let c = Camera {
            pos: [10.0, -4.0, 30.0],
            yaw: 0.7,
            pitch: -0.3,
            roll: 0.2,
            fov: 40.0,
        };
        for layout in [Layout::RightForwardUp, Layout::RightUpBack] {
            let back = Camera::from_rows(&c.to_rows(layout), layout, c.fov);
            assert!(
                close(back.yaw, c.yaw) && close(back.pitch, c.pitch) && close(back.roll, c.roll),
                "{layout:?}: {back:?}"
            );
            assert_eq!(back.pos, c.pos);
        }
    }

    #[test]
    fn the_basis_is_right_handed_and_orthonormal() {
        let b = Camera {
            pos: [0.0; 3],
            yaw: 1.1,
            pitch: 0.4,
            roll: -0.5,
            fov: 50.0,
        }
        .basis();
        assert!(
            close(dot(b.right, b.forward), 0.0)
                && close(dot(b.up, b.forward), 0.0)
                && close(dot(b.right, b.up), 0.0)
        );
        let c = cross(b.right, b.forward);
        assert!(close(dot(c, b.up), 1.0));
    }

    #[test]
    fn flying_forward_at_yaw_zero_goes_along_y_and_rising_ignores_pitch() {
        let mut c = Camera {
            pos: [0.0; 3],
            yaw: 0.0,
            pitch: 0.5,
            roll: 0.0,
            fov: 50.0,
        };
        c.fly([0.0, 1.0, 0.0], [0.0, 0.0], 0.0, 0.0, 10.0, 90.0, 1.0);
        assert!(close(c.pos[0], 0.0) && close(c.pos[1], 10.0) && close(c.pos[2], 0.0));
        c.fly([0.0, 0.0, 1.0], [0.0, 0.0], 0.0, 0.0, 2.0, 90.0, 1.0);
        assert!(close(c.pos[2], 2.0));
    }

    #[test]
    fn pitch_stops_short_of_straight_up() {
        let mut c = Camera {
            pos: [0.0; 3],
            yaw: 0.0,
            pitch: 0.0,
            roll: 0.0,
            fov: 50.0,
        };
        c.fly([0.0; 3], [0.0, 1.0], 0.0, 0.0, 1.0, 90.0, 10.0);
        assert!(c.pitch <= PITCH_LIMIT);
    }

    #[test]
    fn a_pixel_of_jitter_turns_by_a_pixel_of_angle() {
        let c = Camera {
            pos: [0.0; 3],
            yaw: 0.0,
            pitch: 0.0,
            roll: 0.0,
            fov: 60.0,
        };
        let j = c.jittered(1.0, 0.0, 1080);
        let want = 60f32.to_radians() / 1080.0;
        assert!((j.yaw.abs() - want).abs() < 1e-6, "{} vs {}", j.yaw, want);
        // Right jitter turns right: yaw decreases.
        assert!(j.yaw < 0.0);
    }
}
