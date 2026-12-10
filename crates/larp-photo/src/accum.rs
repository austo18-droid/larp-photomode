//! Stills made of many frames: the sub-pixel offsets each frame is drawn
//! at, and the running sum of the frames in linear light.

/// The `i`th point of the Halton sequence in base `b`, in 0..1.
pub fn halton(mut i: u32, b: u32) -> f32 {
    let mut f = 1.0f32;
    let mut r = 0.0f32;
    i += 1; // skip 0, which every base gives as 0
    while i > 0 {
        f /= b as f32;
        r += f * (i % b) as f32;
        i /= b;
    }
    r
}

/// The offset of sample `i`, in pixels, centred on 0 (-0.5..0.5).
pub fn jitter(i: u32) -> (f32, f32) {
    (halton(i, 2) - 0.5, halton(i, 3) - 0.5)
}

fn to_linear(c: u8) -> f32 {
    let c = c as f32 / 255.0;
    if c <= 0.04045 {
        c / 12.92
    } else {
        ((c + 0.055) / 1.055).powf(2.4)
    }
}

fn to_srgb(l: f32) -> u8 {
    let l = l.clamp(0.0, 1.0);
    let c = if l <= 0.003_130_8 {
        l * 12.92
    } else {
        1.055 * l.powf(1.0 / 2.4) - 0.055
    };
    (c * 255.0 + 0.5) as u8
}

/// The sum of the frames of one still.
pub struct Accumulator {
    pub width: u32,
    pub height: u32,
    sum: Vec<f32>,
    pub frames: u32,
    lut: [f32; 256],
}

/// How a read-back frame's channels are laid out.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Order {
    Rgba,
    Bgra,
}

impl Accumulator {
    pub fn new(width: u32, height: u32) -> Self {
        let mut lut = [0.0; 256];
        for (i, v) in lut.iter_mut().enumerate() {
            *v = to_linear(i as u8);
        }
        Self {
            width,
            height,
            sum: vec![0.0; width as usize * height as usize * 3],
            frames: 0,
            lut,
        }
    }

    /// Adds one frame of 8-bit sRGB pixels, `pitch` bytes a row.
    pub fn add(&mut self, data: &[u8], pitch: usize, order: Order) {
        let (w, h) = (self.width as usize, self.height as usize);
        let (r, b) = match order {
            Order::Rgba => (0, 2),
            Order::Bgra => (2, 0),
        };
        for y in 0..h {
            let Some(row) = data.get(y * pitch..y * pitch + w * 4) else {
                return;
            };
            let out = &mut self.sum[y * w * 3..(y + 1) * w * 3];
            for (px, o) in row.chunks_exact(4).zip(out.chunks_exact_mut(3)) {
                o[0] += self.lut[px[r] as usize];
                o[1] += self.lut[px[1] as usize];
                o[2] += self.lut[px[b] as usize];
            }
        }
        self.frames += 1;
    }

    /// The average so far, as tightly packed 8-bit sRGB RGBA.
    pub fn resolve(&self) -> Vec<u8> {
        let n = self.frames.max(1) as f32;
        let mut out = Vec::with_capacity(self.sum.len() / 3 * 4);
        for p in self.sum.chunks_exact(3) {
            out.extend_from_slice(&[to_srgb(p[0] / n), to_srgb(p[1] / n), to_srgb(p[2] / n), 255]);
        }
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn halton_points_are_spread_and_inside() {
        let pts: Vec<_> = (0..16).map(jitter).collect();
        assert!(
            pts.iter()
                .all(|&(x, y)| (-0.5..0.5).contains(&x) && (-0.5..0.5).contains(&y))
        );
        let mx = pts.iter().map(|p| p.0).sum::<f32>() / 16.0;
        assert!(mx.abs() < 0.05);
    }

    #[test]
    fn averaging_black_and_white_gives_linear_mid_grey() {
        let mut a = Accumulator::new(1, 1);
        a.add(&[0, 0, 0, 255], 4, Order::Rgba);
        a.add(&[255, 255, 255, 255], 4, Order::Rgba);
        let px = a.resolve();
        // Half the light is sRGB 188, not 128.
        assert_eq!(px[0], 188);
    }

    #[test]
    fn bgra_is_swapped() {
        let mut a = Accumulator::new(1, 1);
        a.add(&[255, 0, 0, 255], 4, Order::Bgra);
        assert_eq!(&a.resolve()[..3], &[0, 0, 255]);
    }

    #[test]
    fn row_pitch_padding_is_skipped() {
        let mut a = Accumulator::new(1, 2);
        a.add(
            &[10, 10, 10, 255, 9, 9, 9, 9, 200, 200, 200, 255],
            8,
            Order::Rgba,
        );
        let px = a.resolve();
        assert_eq!(px[0], 10);
        assert_eq!(px[4], 200);
    }
}
