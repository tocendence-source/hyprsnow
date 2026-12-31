//! Снежинки, шапки на окнах и осыпание. Всё в логических пикселях монитора.

use std::{collections::HashMap, f32::consts::TAU};

use fastrand::Rng;

use crate::{
    config::Config,
    niri::{Rect, Scene},
};

/// Ширина ячейки карты высот, px.
const CELL: f32 = 3.0;
/// Сдвиг окна больше этого срывает снег.
const MOVE_THRESHOLD: f32 = 1.5;
/// Пока niri анимирует переезд окна, снег на новом месте не копится.
const SETTLE_TIME: f32 = 0.35;
const GRAVITY: f32 = 650.0;
const MAX_DEBRIS: usize = 2500;
const MAX_HOLIDAY_CAP_PACKETS: usize = 512;
const HOLIDAY_LEAD: f32 = 0.7;
const HOLIDAY_FORMED: f32 = 4.1;
const HOLIDAY_RELEASE: f32 = 8.1;
pub const HOLIDAY_DURATION: f32 = 11.6;
const HOLIDAY_MIN_FLAKES: usize = 64;
const RIPPLE_DURATION: f32 = 1.05;
const MAX_RIPPLES: usize = 3;
const BURST_DURATION: f32 = 0.98;
const COMET_DURATION: f32 = 0.22;
const BURSTS: [(f32, f32, f32, HolidayTint); 3] = [
    (-1.0, 4.45 + COMET_DURATION, 0.38, HolidayTint::Ice),
    (1.0, 5.61 + COMET_DURATION, 0.49, HolidayTint::Champagne),
    (-1.0, 6.77 + COMET_DURATION, 0.74, HolidayTint::Rose),
];

/// Festive-only tints, multiplied against the user's configured snow
/// palette. The ordinary path keeps its original colour and alpha exactly.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HolidayTint { Frost, Pearl, Ice, Champagne, Rose }

impl HolidayTint {
    pub const ALL: [Self; 5] = [Self::Frost, Self::Pearl, Self::Ice, Self::Champagne, Self::Rose];

    pub fn color(self, base: [f32; 4], amount: f32) -> [f32; 4] {
        let multiplier = match self {
            Self::Frost => [0.72, 0.88, 1.0],
            Self::Pearl => [1.0, 0.985, 0.94],
            Self::Ice => [0.74, 0.91, 1.0],
            Self::Champagne => [1.0, 0.87, 0.64],
            Self::Rose => [1.0, 0.76, 0.85],
        };
        let strength = amount.clamp(0.0, 1.0);
        [base[0] * mix(1.0, multiplier[0], strength),
         base[1] * mix(1.0, multiplier[1], strength),
         base[2] * mix(1.0, multiplier[2], strength), base[3]]
    }
}

/// Одна точка для отрисовки.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Sprite {
    pub x: f32,
    pub y: f32,
    pub radius: f32,
    pub alpha: f32,
    pub tint: Option<(HolidayTint, f32)>,
}

struct Flake {
    x: f32,
    y: f32,
    radius: f32,
    alpha: f32,
    speed: f32,
    phase: f32,
    freq: f32,
}

// Normal cap physics is a continuous 3px heightfield. A festive packet
// carries measured height units (multiply by CELL for area), not invented
// snowfall. Its provenance is retained until cancellation or normal release.
struct CapShare {
    id: u64,
    rect: Rect,
    cell: usize,
    mass: f32,
    debited: f32,
}

struct CapPacket {
    flake: Flake,
    mass: f32,
    original_mass: f32,
    harvested_mass: f32,
    shares: Vec<CapShare>,
    max_height: f32,
    roof: (f32, f32),
    return_to_roof: bool,
    path: Option<HolidayFlake>,
}

#[derive(Clone, Copy, Debug)]
struct HolidayFlake {
    from: (f32, f32),
    to: (f32, f32),
    phase: f32,
    lead: (f32, f32),
    turn: f32,
    delay: f32,
    release_delay: f32,
    radius_scale: f32,
    formed_alpha: f32,
    core: bool,
}

#[derive(Clone, Copy, Debug)]
struct HolidayBounds {
    left: f32,
    top: f32,
    width: f32,
    height: f32,
}

struct Holiday {
    elapsed: f32,
    // One entry per original flake: None means it was offscreen and stays
    // dormant until the full existing field has completed the choreography.
    targets: Vec<Option<HolidayFlake>>,
    bounds: HolidayBounds,
    harvested_caps: Vec<u64>,
    bursts: [Option<HolidayBurst>; 3],
    interaction: bool,
    ripples: Vec<HolidayRipple>,
}

#[derive(Clone, Copy, Debug)]
struct HolidayBurst {
    center: (f32, f32),
    radius: f32,
    ascent: f32,
    start: f32,
    side: f32,
    tint: HolidayTint,
}

impl HolidayBurst {
    fn extent(self) -> Rect {
        let r = self.radius + 7.0;
        let bottom = (r + 16.0).max(self.ascent + 6.0);
        Rect { x: self.center.0 - r, y: self.center.1 - r,
            w: 2.0 * r, h: r + bottom }
    }
}

fn rect_disjoint(a: Rect, b: Rect) -> bool {
    a.x + a.w <= b.x || b.x + b.w <= a.x || a.y + a.h <= b.y || b.y + b.h <= a.y
}

fn festive_bursts(bounds: HolidayBounds, w: f32, h: f32, reserved_top: f32, bands: &[Rect]) -> [Option<HolidayBurst>; 3] {
    let pad = holiday_padding(bounds.height);
    let left = bounds.left - pad;
    let right = bounds.left + bounds.width + pad;
    let top = reserved_top.max(0.0) + 5.0;
    BURSTS.map(|(side, start, vertical, tint)| {
        let available = if side < 0.0 { left } else { w - right };
        let desired = (bounds.height * 0.36).clamp(42.0, 62.0);
        let radius_limit = ((available - 20.0) * 0.5).min(desired);
        // Compact blooms only in the actual free side margin. Never put a
        // firework on the lettering or a bright accumulated snowcap.
        for scale in [1.0, 0.84, 0.68, 0.52] {
            let radius = radius_limit * scale;
            if radius < 19.0 { continue; }
            let ascent = (radius * 0.72).clamp(20.0, 45.0);
            let cx = if side < 0.0 { left - radius - 11.0 } else { right + radius + 11.0 };
            let min_y = top + radius + 7.0;
            let max_y = h - 5.0 - (radius + 23.0).max(ascent + 6.0);
            if min_y > max_y { continue; }
            for offset in [0.0, -0.18, 0.18, -0.34, 0.34] {
                let cy = (bounds.top + bounds.height * (vertical + offset)).clamp(min_y, max_y);
                let burst = HolidayBurst { center: (cx, cy), radius, ascent, start, side, tint };
                let extent = burst.extent();
                if extent.x >= 2.0 && extent.x + extent.w <= w - 2.0
                    && bands.iter().all(|&band| rect_disjoint(extent, band))
                {
                    return Some(burst);
                }
            }
        }
        None
    })
}

#[derive(Clone, Copy, Debug)]
struct HolidayRipple {
    center: (f32, f32),
    started: f32,
    strength: f32,
}

// A single-stroke typeface with deliberately rounded zero and rounded shoulders
// on the twos. Coordinates are normalized to a glyph of width .70 and height 1.
const DIGIT_2: &[(f32, f32)] = &[
    (0.035, 0.23), (0.045, 0.15), (0.10, 0.08), (0.19, 0.025),
    (0.32, 0.0), (0.46, 0.02), (0.56, 0.075), (0.63, 0.16),
    (0.65, 0.25), (0.63, 0.34), (0.58, 0.43), (0.49, 0.52),
    (0.36, 0.64), (0.22, 0.76), (0.07, 0.92), (0.04, 0.97),
    (0.67, 0.97),
];
const DIGIT_0: &[(f32, f32)] = &[
    (0.35, 0.0), (0.46, 0.018), (0.56, 0.07), (0.63, 0.16),
    (0.68, 0.29), (0.70, 0.45), (0.70, 0.55), (0.68, 0.71),
    (0.63, 0.84), (0.56, 0.93), (0.46, 0.982), (0.35, 1.0),
    (0.24, 0.982), (0.14, 0.93), (0.07, 0.84), (0.02, 0.71),
    (0.0, 0.55), (0.0, 0.45), (0.02, 0.29), (0.07, 0.16),
    (0.14, 0.07), (0.24, 0.018), (0.35, 0.0),
];
const DIGIT_7: &[(f32, f32)] = &[(0.025, 0.025), (0.675, 0.025), (0.24, 0.98)];
const TEXT_WIDTH: f32 = 3.40;

fn ease(t: f32) -> f32 {
    let t = t.clamp(0.0, 1.0);
    t * t * (3.0 - 2.0 * t)
}

fn mix(a: f32, b: f32, t: f32) -> f32 {
    a + (b - a) * t
}

fn holiday_padding(height: f32) -> f32 {
    // Thickest grain + soft sprite edge + breathing and bounded ripple.
    (height * 0.075).clamp(3.0, 18.0) + 22.0
}

fn holiday_clear(bounds: HolidayBounds, bands: &[Rect]) -> bool {
    let pad = holiday_padding(bounds.height);
    bands.iter().all(|b| bounds.left - pad >= b.x + b.w
        || bounds.left + bounds.width + pad <= b.x
        || bounds.top - pad >= b.y + b.h
        || bounds.top + bounds.height + pad <= b.y)
}

fn holiday_layout(w: f32, h: f32, reserved_top: f32, bands: &[Rect], sparse: f32) -> Option<HolidayBounds> {
    if !w.is_finite() || !h.is_finite() || w < 320.0 || h < 220.0 {
        return None;
    }
    let full_w = (w * 0.62).min(1050.0);
    // independent x/y scaling preserves a substantial silhouette on wide
    // screens while refusing skinny, distorted lettering on portrait ones.
    let full_h = (h * 0.215).min(full_w / 3.0).min(275.0);
    let sparse = sparse.clamp(0.0, 1.0);
    // Prefer the large silhouette only when it fits entirely in clear space.
    // Narrower centered variants often clear a window cap at 44–50% width,
    // even on very wide outputs whose nominal size is already capped.
    for scale in [1.0, (w * 0.50 / full_w).min(0.86), (w * 0.46 / full_w).min(0.78),
        (w * 0.44 / full_w).min(0.72)] {
        let width = full_w * scale * sparse;
        let height = full_h * scale * sparse;
        let pad = holiday_padding(height);
        let low = 42.0_f32.max(reserved_top.max(0.0) + pad + 5.0);
        let high = h * 0.45 - height;
        if height < 30.0 || high < low {
            continue;
        }
        let preferred = (h * 0.11).clamp(low, high);
        let left = (w - width) * 0.5;
        let mut blocked = Vec::with_capacity(bands.len());
        for band in bands {
            if left - pad < band.x + band.w && left + width + pad > band.x {
                // Forbidden Y origins for this band including a small seam.
                let start = band.y - height - pad - 1.0;
                let end = band.y + band.h + pad + 1.0;
                if start < high && end > low {
                    blocked.push((start, end));
                }
            }
        }
        // Merge forbidden intervals; the nearest point of each remaining
        // gap is a candidate. This is O(n log n) once, even with many windows.
        blocked.sort_by(|a, b| a.0.total_cmp(&b.0).then(a.1.total_cmp(&b.1)));
        let mut best = None::<f32>;
        let mut cursor = low;
        let mut consider = |a: f32, b: f32| {
            if b < a { return; }
            let top = preferred.clamp(a, b);
            if best.is_none_or(|old| (top - preferred).abs() < (old - preferred).abs()) {
                best = Some(top);
            }
        };
        for (start, end) in blocked {
            if start > cursor {
                consider(cursor, start.min(high));
            }
            cursor = cursor.max(end);
            if cursor > high { break; }
        }
        consider(cursor, high);
        if let Some(top) = best {
            let bounds = HolidayBounds { left, top, width, height };
            if holiday_clear(bounds, bands) { return Some(bounds); }
        }
    }
    // A narrow unobstructed upper gap is preferable to putting a bright
    // horizontal snowcap through the script, then simply skip if impossible.
    None
}

// Equally spaced points along the entire collection of glyph paths, not across
// the gaps. Density-adaptive transverse offsets form a rounded crystal stroke
// with a bright center and softer edges instead of opaque piles of snow.
fn holiday_points(count: usize, bounds: HolidayBounds) -> Vec<((f32, f32), bool)> {
    let mut segments = Vec::new();
    let mut total = 0.0;
    let scale_x = bounds.width / TEXT_WIDTH;
    for (i, path) in [DIGIT_2, DIGIT_0, DIGIT_2, DIGIT_7].iter().enumerate() {
        let dx = i as f32 * 0.9;
        for pair in path.windows(2) {
            let a = (bounds.left + (pair[0].0 + dx) * scale_x, bounds.top + pair[0].1 * bounds.height);
            let b = (bounds.left + (pair[1].0 + dx) * scale_x, bounds.top + pair[1].1 * bounds.height);
            let len = (b.0 - a.0).hypot(b.1 - a.1);
            if len > 0.0001 {
                segments.push((a, b, total, len));
                total += len;
            }
        }
    }
    let mut out = Vec::with_capacity(count);
    let mut seg = 0;
    let density = (count as f32 / 400.0).sqrt();
    let halfwidth = (bounds.height * 0.028 * density).clamp(2.5, (bounds.height * 0.075).clamp(3.0, 18.0));
    for i in 0..count {
        let d = total * (i as f32 + 0.5) / count as f32;
        while seg + 1 < segments.len() && d > segments[seg].2 + segments[seg].3 {
            seg += 1;
        }
        let (a, b, start, len) = segments[seg];
        let t = ((d - start) / len).clamp(0.0, 1.0);
        let normal = (-(b.1 - a.1) / len, (b.0 - a.0) / len);
        let core = count <= 500 || (i + 1) * 500 / count != i * 500 / count;
        // Irrational-step stratification avoids repeated rows even for 5000
        // particles. Core points stay near the centerline of each stroke.
        let grain = ((i as f32 * 0.618034).fract() * 2.0 - 1.0) * halfwidth
            * if core { 0.46 } else { 1.0 };
        out.push(((mix(a.0, b.0, t) + normal.0 * grain,
                  mix(a.1, b.1, t) + normal.1 * grain), core));
    }
    out
}

impl Holiday {
    fn hold_position(&self, path: HolidayFlake, elapsed: f32) -> (f32, f32) {
        let s = (elapsed - HOLIDAY_FORMED).max(0.0);
        let (x, y) = (path.to.0 + (s * 2.2).sin() * path.phase.cos() * 1.8,
                      path.to.1 + (s * 1.7).sin() * path.phase.sin() * 1.3);
        let mut delta: (f32, f32) = (0.0, 0.0);
        let mut add = |center: (f32, f32), displacement: f32| {
            let (dx, dy) = (x - center.0, y - center.1);
            let distance = dx.hypot(dy).max(0.5);
            delta.0 += dx / distance * displacement;
            delta.1 += dy / distance * displacement;
        };
        // Each visible starburst sends a delicate traveling wave through the
        // nearby crystal script. No pointer or compositor polling is needed.
        for burst in self.bursts.iter().flatten() {
            let p = (elapsed - burst.start) / BURST_DURATION;
            if !(0.0..1.0).contains(&p) {
                continue;
            }
            let center = burst.center;
            let d = (x - center.0).hypot(y - center.1);
            let wave = p * (self.bounds.width * 0.68 + 35.0);
            let band = (self.bounds.height * 0.19).clamp(20.0, 47.0);
            let envelope = (-((d - wave) / band).powi(2)).exp();
            add(center, envelope * (p * std::f32::consts::PI).sin() * 8.0);
        }
        // Only genuine existing Niri window-motion events can add these waves.
        for ripple in &self.ripples {
            let p = (elapsed - ripple.started) / RIPPLE_DURATION;
            if !(0.0..1.0).contains(&p) {
                continue;
            }
            let distance = (x - ripple.center.0).hypot(y - ripple.center.1);
            let radius = (self.bounds.height * 0.52).clamp(45.0, 100.0);
            let spatial = (1.0 - distance / radius).max(0.0).powi(2);
            let temporal = ease((p * 5.0).min(1.0)) * (1.0 - ease(((p - 0.2) / 0.8).max(0.0)));
            add(ripple.center, ripple.strength * spatial * temporal);
        }
        let extent = delta.0.hypot(delta.1);
        if extent > 14.0 {
            delta.0 *= 14.0 / extent;
            delta.1 *= 14.0 / extent;
        }
        (x + delta.0, y + delta.1)
    }

    fn point_at(&self, flake: &Flake, path: HolidayFlake, w: f32, h: f32) -> (f32, f32) {
        let t = self.elapsed;
        let (x, y) = if t < HOLIDAY_LEAD {
            let p = ease(t / HOLIDAY_LEAD);
            (mix(path.from.0, path.lead.0, p), mix(path.from.1, path.lead.1, p))
        } else if t < HOLIDAY_FORMED {
            let p = ease((t - HOLIDAY_LEAD - path.delay) / (HOLIDAY_FORMED - HOLIDAY_LEAD - path.delay));
            // A broad coiling trajectory around each destination. The angle
            // vanishes at both phase boundaries, retaining exact continuity.
            let bow = (p * std::f32::consts::PI).sin();
            let theta = path.turn * bow;
            let (sin, cos) = theta.sin_cos();
            let dx = (path.lead.0 - path.to.0) * (1.0 - p);
            let dy = (path.lead.1 - path.to.1) * (1.0 - p);
            (path.to.0 + dx * cos - dy * sin,
             path.to.1 + dx * sin + dy * cos - 22.0 * bow)
        } else {
            let release = HOLIDAY_RELEASE + path.release_delay;
            if t < release {
                self.hold_position(path, t)
            } else {
                let duration = HOLIDAY_DURATION - release;
                let s = (t - release).clamp(0.0, duration);
                let p = s / duration;
                let (hx, hy) = self.hold_position(path, release);
                // Peel the ice script apart from left to right, spreading it
                // across the original field. Smooth landing in regular fall:
                // the Hermite Y derivative at the endpoint equals flake.speed.
                let end_x = mix(hx, path.from.0, 0.92);
                let end_y = (mix(hy, path.from.1, 0.88) + flake.speed * duration * 0.30)
                    .max(hy + flake.speed * duration * 0.40);
                (mix(hx, end_x, ease(p)) + path.phase.cos() * 16.0 * (p * std::f32::consts::PI).sin().powi(2),
                 mix(hy, end_y, ease(p)) - flake.speed * duration * p * p * (1.0 - p))
            }
        };
        let margin = flake.radius + 1.0;
        // During gathering, keep even the flakes grazing an edge in the
        // visible field; ordinary exits are allowed only at the final peel.
        let min_x = path.from.0.min(0.0);
        let max_x = path.from.0.max(w);
        let min_y = path.from.1.min(0.0);
        let max_y = if t < HOLIDAY_RELEASE { path.from.1.max(h) } else { h + margin };
        (x.clamp(min_x, max_x), y.clamp(min_y, max_y))
    }

    fn appearance(&self, flake: &Flake, path: HolidayFlake) -> (f32, f32) {
        let t = self.elapsed;
        let release = HOLIDAY_RELEASE + path.release_delay;
        let blend = if t < HOLIDAY_FORMED {
            ease((t - HOLIDAY_LEAD) / (HOLIDAY_FORMED - HOLIDAY_LEAD))
        } else if t < release {
            1.0
        } else {
            1.0 - ease((t - release) / (HOLIDAY_DURATION - release))
        };
        let twinkle = 0.97 + (t * 1.7 + path.phase).sin() * 0.03;
        // A single narrow shimmer passes through the formed crystal, then
        // returns to calm breathing; no whole-screen flash.
        let sweep = ((t - HOLIDAY_FORMED) / 0.48).clamp(0.0, 1.0);
        let nx = (path.to.0 - self.bounds.left) / self.bounds.width;
        let glint = if path.core && (0.0..1.0).contains(&sweep) && t >= HOLIDAY_FORMED {
            let wave = 1.28 * sweep - 0.14;
            (-((nx - wave) / 0.11).powi(2)).exp() * 0.065
                * ease(sweep / 0.10) * ease((1.0 - sweep) / 0.10)
        } else { 0.0 };
        let alpha = (path.formed_alpha * twinkle * (1.0 + glint)).min(1.0);
        (mix(flake.radius, flake.radius * path.radius_scale, blend),
         mix(flake.alpha, alpha, blend).clamp(0.0, 1.0))
    }

    fn register_window_motion(&mut self, old: Rect, new: Rect) {
        if !self.interaction || self.elapsed < HOLIDAY_FORMED || self.elapsed > HOLIDAY_RELEASE - RIPPLE_DURATION {
            return;
        }
        let dx = new.x - old.x;
        let dy = new.y - old.y;
        let distance = dx.abs().max(dy.abs());
        if !distance.is_finite() || distance < 30.0 {
            return;
        }
        // Only a genuine leading edge sweeping near the digits can interact.
        // A detached/far-away animation or layout change does nothing here.
        let (x0, y0, x1, y1) = if dx.abs() >= dy.abs() {
            let old_edge = if dx > 0.0 { old.x + old.w } else { old.x };
            let new_edge = if dx > 0.0 { new.x + new.w } else { new.x };
            (old_edge.min(new_edge), old.y.min(new.y), old_edge.max(new_edge),
             (old.y + old.h).max(new.y + new.h))
        } else {
            let old_edge = if dy > 0.0 { old.y + old.h } else { old.y };
            let new_edge = if dy > 0.0 { new.y + new.h } else { new.y };
            (old.x.min(new.x), old_edge.min(new_edge), (old.x + old.w).max(new.x + new.w),
             old_edge.max(new_edge))
        };
        let left = self.bounds.left;
        let right = left + self.bounds.width;
        let top = self.bounds.top;
        let bottom = top + self.bounds.height;
        let near = 30.0;
        let ix0 = (x0 - near).max(left);
        let ix1 = (x1 + near).min(right);
        let iy0 = (y0 - near).max(top);
        let iy1 = (y1 + near).min(bottom);
        if ix1 <= ix0 || iy1 <= iy0 || ![ix0, ix1, iy0, iy1].iter().all(|v| v.is_finite()) {
            return;
        }
        // Repeated compositor animation frames must not stack unbounded force.
        if self.ripples.last().is_some_and(|r| self.elapsed - r.started < 0.24) {
            return;
        }
        self.ripples.retain(|r| self.elapsed - r.started < RIPPLE_DURATION);
        if self.ripples.len() >= MAX_RIPPLES {
            return;
        }
        self.ripples.push(HolidayRipple {
            center: ((ix0 + ix1) * 0.5, (iy0 + iy1) * 0.5),
            started: self.elapsed,
            strength: (distance * 0.12).clamp(5.0, 14.0),
        });
    }

    fn tint(&self, path: HolidayFlake) -> Option<(HolidayTint, f32)> {
        let t = self.elapsed;
        let blend = ease((t - HOLIDAY_LEAD) / (HOLIDAY_FORMED - HOLIDAY_LEAD))
            * (1.0 - ease((t - HOLIDAY_RELEASE) / (HOLIDAY_DURATION - HOLIDAY_RELEASE)));
        if blend <= 0.001 { return None; }
        // Shared strengths per group allow the original uniform shader and
        // original four-float instanced sprite stream to stay untouched.
        Some(if path.core { (HolidayTint::Pearl, blend * 0.74) }
            else { (HolidayTint::Frost, blend * 0.78) })
    }

    fn append_sparks(&self, out: &mut Vec<Sprite>, screen_w: f32, screen_h: f32) {
        for burst in self.bursts.iter().flatten().copied() {
            let age = self.elapsed - burst.start;
            if !(-COMET_DURATION..BURST_DURATION).contains(&age) { continue; }
            let (cx, cy) = burst.center;
            let mut push = |x: f32, y: f32, radius: f32, alpha: f32| {
                if x >= radius + 1.0 && x <= screen_w - radius - 1.0
                    && y >= radius + 1.0 && y <= screen_h - radius - 1.0
                    && alpha > 0.001
                {
                    out.push(Sprite { x, y, radius, alpha,
                        tint: Some((burst.tint, 0.90)) });
                }
            };
            if age < 0.0 {
                let p = (age + COMET_DURATION) / COMET_DURATION;
                let launch = |u: f32| {
                    (cx - burst.side * 8.0 * (1.0 - u).powi(2),
                     cy + burst.ascent * (1.0 - u))
                };
                let opacity = ease(p / 0.20);
                for j in (1..=4).rev() {
                    let u = p - 0.085 * j as f32;
                    if u >= 0.0 {
                        let (x, y) = launch(u);
                        push(x, y, 2.1 - j as f32 * 0.29,
                            opacity * 0.38 * (1.0 - j as f32 / 5.0));
                    }
                }
                let (x, y) = launch(p);
                push(x, y, 2.9, opacity * 0.69);
                continue;
            }
            let p = age / BURST_DURATION;
            // Small initial pearl and soft halo, only at the centre. The
            // radial heads appear promptly rather than reading as falling dots.
            if p < 0.20 {
                let a = 1.0 - ease(p / 0.20);
                push(cx, cy, 7.5, 0.10 * a);
                push(cx, cy, 2.7, 0.64 * a);
            }
            let pulse = ease(p / 0.13) * (1.0 - ease((p - 0.25) / 0.75));
            for i in 0..24 {
                let accent = i >= 16;
                let spoke = if accent { (i - 16) as f32 / 8.0 + 0.037 } else { i as f32 / 16.0 };
                let angle = spoke * TAU + burst.side * 0.17 + burst.start * 0.13;
                let reach = if accent { 0.58 + 0.06 * (i % 3) as f32 }
                    else { 0.86 + 0.14 * (i % 3) as f32 / 2.0 };
                let head_alpha = pulse * if accent { 0.48 } else { 0.74 };
                let point = |u: f32| {
                    let dist = burst.radius * reach * (1.0 - (1.0 - u).powi(3));
                    (cx + angle.cos() * dist,
                     cy + angle.sin() * dist + 13.0 * u * u)
                };
                // Historical positions on each radial trajectory make real
                // tapered streaks; they fade progressively behind the head.
                let tail_count = if accent { 2 } else { 3 };
                for j in (1..=tail_count).rev() {
                    let u = p - (0.043 + p * 0.025) * j as f32;
                    if u >= 0.0 {
                        let (x, y) = point(u);
                        let tail_radius = if accent { 1.45 } else { 2.3 } - j as f32 * 0.39;
                        let tail_alpha = head_alpha * 0.50 * (1.0 - j as f32 / (tail_count + 1) as f32);
                        push(x, y, tail_radius, tail_alpha);
                    }
                }
                let (x, y) = point(p);
                let radius = if accent { 1.85 } else { 3.1 };
                push(x, y, radius * (1.0 - p * 0.29), head_alpha);
            }
        }
    }

}

struct Debris {
    x: f32,
    y: f32,
    vx: f32,
    vy: f32,
    radius: f32,
    life: f32,
}

/// Сосулька под нижней кромкой окна.
#[derive(Debug, Clone, Copy)]
pub struct Icicle {
    /// Положение от левого края окна, px.
    pub x: f32,
    /// Ширина у основания, px.
    pub w: f32,
    /// Текущая длина, px.
    pub len: f32,
    /// Во сколько раз эта сосулька короче максимальной (0.35..1).
    pub scale: f32,
}

pub struct Cap {
    pub icicles: Vec<Icicle>,
    icicles_ready: bool,
    pub rect: Rect,
    pub floating: bool,
    pub heights: Vec<f32>,
    /// Ячейки, накрытые плавающим окном: там не копим и не рисуем.
    pub hidden: Vec<bool>,
    /// Радиус скругления верхних углов окна, px.
    pub corner: f32,
    /// Развёрнутое окно: снег на нём не копится.
    pub no_snow: bool,
    settle: f32,
}

impl Cap {
    fn new(rect: Rect, floating: bool, settle: f32, corner: f32, no_snow: bool) -> Self {
        let n = (rect.w / CELL).ceil().max(1.0) as usize;
        Cap {
            icicles: Vec::new(),
            icicles_ready: false,
            rect,
            floating,
            heights: vec![0.0; n],
            hidden: vec![false; n],
            corner: Self::clamp_corner(corner, rect),
            no_snow,
            settle,
        }
    }

    /// Раскладывает места для сосулек вдоль нижней кромки (один раз на окно).
    fn place_icicles(&mut self, rng: &mut Rng, corner_margin: f32) {
        self.icicles_ready = true;
        let (lo, hi) = (corner_margin + 4.0, self.rect.w - corner_margin - 4.0);
        let mut x = lo;
        while x < hi {
            self.icicles.push(Icicle {
                x,
                w: range(rng, 2.5, 5.0),
                len: 0.0,
                scale: range(rng, 0.35, 1.0),
            });
            x += range(rng, 14.0, 34.0);
        }
    }

    /// Высота снега над сосулькой: чем толще шапка, тем длиннее сосулька.
    fn snow_above(&self, x: f32) -> f32 {
        let i = ((x / CELL) as usize).min(self.heights.len() - 1);
        let lo = i.saturating_sub(3);
        let hi = (i + 4).min(self.heights.len());
        self.heights[lo..hi].iter().sum::<f32>() / (hi - lo) as f32
    }

    fn clamp_corner(corner: f32, rect: Rect) -> f32 {
        corner.min(rect.w / 2.0).min(rect.h / 2.0).max(0.0)
    }

    /// Geometry that can actually draw a bright snow/ice band. Caps stay in
    /// the normal renderer; the celebration finds clear space around them.
    fn holiday_bands(&self, cfg: &Config, out: &mut Vec<Rect>) {
        let mut lo = f32::INFINITY;
        let mut hi = f32::NEG_INFINITY;
        let mut peak = 0.0_f32;
        for (i, &height) in self.heights.iter().enumerate() {
            // Renderer accepts a visible corner with 0.3 px procedural bump;
            // slightly lower raw heights can draw the same soft edge.
            if self.hidden.get(i).copied().unwrap_or(false) || height < 0.24 {
                continue;
            }
            let x = self.cell_x(i);
            lo = lo.min(x);
            hi = hi.max(x);
            peak = peak.max(height);
        }
        if peak > 0.0 {
            // Procedural profile bump can raise snow by 17%; edge AA + a
            // conservative horizontal diffusion/geometry margin are included.
            let x0 = (lo - 12.0 * CELL).max(self.rect.x - 2.0);
            let x1 = (hi + 12.0 * CELL).min(self.rect.x + self.rect.w + 2.0);
            let y0 = self.rect.y - peak * 1.17 - 2.5;
            let y1 = self.rect.y + self.corner + 3.5;
            if x1 > x0 && y1 > y0 && [x0, x1, y0, y1].iter().all(|v| v.is_finite()) {
                out.push(Rect { x: x0, y: y0, w: x1 - x0, h: y1 - y0 });
            }
        }
        // Actual icicles can continue growing from existing snow even when
        // no new flakes deposit. Reserve their possible visible extent too.
        let mut lo = f32::INFINITY;
        let mut hi = f32::NEG_INFINITY;
        let mut length = 0.0_f32;
        for ic in &self.icicles {
            let potential = cfg.icicles && cfg.max_snow_height > 0.0
                && self.snow_above(ic.x) >= cfg.max_snow_height * 0.15;
            let len = if potential { ic.len.max(cfg.icicle_max_len * ic.scale) } else { ic.len };
            if len < 1.5 {
                continue;
            }
            lo = lo.min(self.rect.x + ic.x - ic.w * 0.5 - 2.0);
            hi = hi.max(self.rect.x + ic.x + ic.w * 0.5 + 2.0);
            length = length.max(len);
        }
        let bottom = self.rect.y + self.rect.h;
        if length > 0.0 && hi > lo && [lo, hi, bottom, length].iter().all(|v| v.is_finite()) {
            out.push(Rect { x: lo, y: bottom - 2.0, w: hi - lo, h: length + 4.0 });
        }
    }

    /// На сколько верхняя кромка окна опускается из-за скругления угла
    /// в точке `local` (px от левого края окна). Снег лежит на этой кривой.
    pub fn drop_at(&self, local: f32) -> f32 {
        let edge = local.min(self.rect.w - local).max(0.0);
        if edge >= self.corner {
            return 0.0;
        }
        let k = self.corner - edge;
        self.corner - (self.corner * self.corner - k * k).max(0.0).sqrt()
    }

    /// Горизонтальная середина ячейки.
    pub fn cell_x(&self, i: usize) -> f32 {
        self.rect.x + ((i as f32 + 0.5) * CELL).min(self.rect.w)
    }

    /// Предел высоты: у скруглённых углов сугроб сходит на нет.
    fn limit(&self, i: usize, max: f32) -> f32 {
        let from_left = (i as f32 + 0.5) * CELL;
        let edge = from_left.min(self.rect.w - from_left).max(0.0);
        let t = (edge / (self.corner + max * 1.5).max(1.0)).min(1.0);
        max * t * (2.0 - t)
    }

    fn deposit(&mut self, i: usize, amount: f32, max: f32) {
        for (offset, share) in [(-2i32, 0.1), (-1, 0.22), (0, 0.36), (1, 0.22), (2, 0.1)] {
            let j = i as i32 + offset;
            if j >= 0 && (j as usize) < self.heights.len() {
                let j = j as usize;
                let limit = self.limit(j, max);
                self.heights[j] = (self.heights[j] + amount * share).min(limit);
            }
        }
    }

    /// Диффузия между соседями: вместо «пилы» получаются плавные склоны.
    fn smooth(&mut self, k: f32, max: f32) {
        for i in 1..self.heights.len() {
            let flow = (self.heights[i - 1] - self.heights[i]) * k;
            self.heights[i - 1] -= flow;
            self.heights[i] += flow;
        }
        // Диффузия не знает про углы и дотекает до самого края: срезаем лишнее,
        // иначе сугроб выходит за скруглённый контур окна.
        for i in 0..self.heights.len() {
            let limit = self.limit(i, max);
            self.heights[i] = self.heights[i].min(limit);
        }
    }
}

pub struct Snow {
    width: f32,
    height: f32,
    time: f32,
    rng: Rng,
    flakes: Vec<Flake>,
    debris: Vec<Debris>,
    pub caps: HashMap<u64, Cap>,
    /// Шапки окон с других воркспейсов ждут возвращения.
    stored: HashMap<(u64, u64), Cap>,
    workspace: Option<u64>,
    holiday: Option<Holiday>,
    cap_packets: Vec<CapPacket>,
}

fn range(rng: &mut Rng, lo: f32, hi: f32) -> f32 {
    lo + rng.f32() * (hi - lo)
}

fn new_flake(rng: &mut Rng, width: f32, y: f32, fall_speed: f32) -> Flake {
    // depth: дальние снежинки мельче, бледнее и медленнее.
    let depth = rng.f32() * rng.f32();
    Flake {
        x: rng.f32() * width,
        y,
        radius: 1.0 + depth * 2.6,
        alpha: 0.35 + depth * 0.6,
        speed: fall_speed * (0.55 + depth) * range(rng, 0.85, 1.15),
        phase: rng.f32() * TAU,
        freq: range(rng, 0.5, 1.6),
    }
}

fn visible_flake(f: &Flake, w: f32, h: f32) -> bool {
    // Same extent as the instanced soft sprite shader (radius + 1 px).
    let r = f.radius + 1.0;
    f.x + r > 0.0 && f.x - r < w && f.y + r > 0.0 && f.y - r < h
}

fn cap_top_exposed(caps: &HashMap<u64, Cap>, id: u64, cell: usize, w: f32, h: f32) -> bool {
    let Some(cap) = caps.get(&id) else { return false; };
    if cap.no_snow || cap.hidden.get(cell).copied().unwrap_or(true) { return false; }
    let x = cap.cell_x(cell);
    let roof = cap.rect.y + cap.drop_at(x - cap.rect.x);
    if x < 0.0 || x >= w || roof < 2.0 || roof >= h { return false; }
    // Niri does not expose reliable full z-order for overlapping floats.
    // Conservatively refuse a roof covered by another visible window.
    !caps.iter().any(|(&other_id, other)| id != other_id
        && x >= other.rect.x && x < other.rect.x + other.rect.w
        && roof - 0.5 >= other.rect.y && roof - 0.5 < other.rect.y + other.rect.h)
}

fn packet_hit(caps: &HashMap<u64, Cap>, old: (f32, f32), new: (f32, f32), w: f32, h: f32) -> Option<(u64, usize)> {
    if new.1 <= old.1 { return None; }
    let mut hit: Option<(u64, usize, f32)> = None;
    for (&id, cap) in caps {
        if cap.settle > 0.0 || cap.no_snow { continue; }
        let x = new.0;
        let local = x - cap.rect.x;
        if local < 0.0 || local >= cap.rect.w { continue; }
        let i = ((local / CELL) as usize).min(cap.heights.len() - 1);
        if !cap_top_exposed(caps, id, i, w, h) { continue; }
        let surface = cap.rect.y + cap.drop_at((i as f32 + 0.5) * CELL) - cap.heights[i];
        // Check interpolated crossing X, not only the endpoint.
        if old.1 >= surface || new.1 < surface { continue; }
        let cross_x = mix(old.0, new.0, (surface - old.1) / (new.1 - old.1));
        if cross_x < cap.rect.x || cross_x >= cap.rect.x + cap.rect.w { continue; }
        let cross_i = ((cross_x-cap.rect.x) / CELL) as usize;
        if cross_i >= cap.heights.len() || !cap_top_exposed(caps, id, cross_i, w, h) { continue; }
        let crossed_surface = cap.rect.y + cap.drop_at((cross_i as f32 + 0.5) * CELL) - cap.heights[cross_i];
        if old.1 >= crossed_surface || new.1 < crossed_surface { continue; }
        if hit.is_none_or(|v| crossed_surface < v.2) { hit = Some((id, cross_i, crossed_surface)); }
    }
    hit.map(|(id, i, _)| (id, i))
}

// Credit only room in exposed cells, never the hidden neighbours of a
// landing. The caller retains any unaccepted mass in the falling packet.
fn deposit_packet(caps: &mut HashMap<u64, Cap>, id: u64, cell: usize, amount: f32, max: f32, w: f32, h: f32) -> f32 {
    let mut remaining = amount;
    for offset in [0i32, -1, 1, -2, 2] {
        let j = cell as i32 + offset;
        if j < 0 { continue; }
        let j = j as usize;
        if !cap_top_exposed(caps, id, j, w, h) { continue; }
        let Some(cap) = caps.get_mut(&id) else { continue; };
        let credit = (cap.limit(j, max) - cap.heights[j]).max(0.0).min(remaining);
        cap.heights[j] += credit;
        remaining -= credit;
        if remaining <= 0.00001 { break; }
    }
    amount - remaining.max(0.0)
}

impl Snow {
    pub fn new(width: f32, height: f32, cfg: &Config, seed: u64) -> Self {
        let mut rng = Rng::with_seed(seed);
        let flakes = (0..cfg.flake_count)
            .map(|_| {
                let y = rng.f32() * height;
                new_flake(&mut rng, width, y, cfg.fall_speed)
            })
            .collect();
        Snow {
            width,
            height,
            time: 0.0,
            rng,
            flakes,
            debris: Vec::new(),
            caps: HashMap::new(),
            stored: HashMap::new(),
            workspace: None,
            holiday: None,
            cap_packets: Vec::new(),
        }
    }

    pub fn size(&self) -> (f32, f32) {
        (self.width, self.height)
    }

    /// A few seconds of normal accumulation make the roof lift visible, but
    /// never force a window or snow-cap requirement on sparse layouts.
    pub fn has_exposed_roof(&self, cfg: &Config) -> bool {
        cfg.max_snow_height > 0.0 && cfg.catch_chance > 0.0 && self.caps.iter().any(|(&id, cap)| {
            !cap.no_snow && cap.rect.y >= 2.0 && cap.rect.y < self.height
                && cap.heights.iter().enumerate().step_by(18).any(|(i, _)| cap_top_exposed(&self.caps, id, i, self.width, self.height))
        })
    }

    fn plan_cap_packets(&self, cfg: &Config) -> Vec<CapPacket> {
        if cfg.max_snow_height <= 0.0 { return Vec::new(); }
        let mut ids: Vec<_> = self.caps.keys().copied().collect();
        ids.sort_unstable();
        // Keep the original geometry and whole positive exposed height cells;
        // hidden/offscreen/covered mass and icicles are not harvested.
        let mut cells = Vec::new();
        let mut total = 0.0_f64;
        for id in ids {
            let cap = &self.caps[&id];
            for (i, &mass) in cap.heights.iter().enumerate() {
                if !mass.is_finite() || mass <= 0.0
                    || !cap_top_exposed(&self.caps, id, i, self.width, self.height) { continue; }
                let x = cap.cell_x(i);
                let roof = cap.rect.y + cap.drop_at(x - cap.rect.x);
                // A physically invisible tall mound is not a visible source.
                if roof - mass >= self.height { continue; }
                cells.push((CapShare { id, rect: cap.rect, cell: i, mass, debited: 0.0 }, x, (roof-mass).max(0.0), roof));
                total += mass as f64;
            }
        }
        if total < 0.24 { return Vec::new(); }
        let windows = 1 + cells.windows(2).filter(|pair| pair[0].0.id != pair[1].0.id).count();
        let desired = ((total / 4.0).ceil() as usize).max(windows).clamp(1, MAX_HOLIDAY_CAP_PACKETS);
        let separate_windows = windows <= desired;
        let mut remaining_windows = windows;
        let target_mass = total / desired as f64;
        let mut packets = Vec::with_capacity(desired);
        let mut shares = Vec::new();
        let mut mass = 0.0_f64;
        let mut representative = (0.0_f32, 0.0_f32, 0.0_f32, -1.0_f32);
        let mut cells = cells.into_iter().peekable();
        while let Some((share, x, y, roof)) = cells.next() {
            let boundary = cells.peek().is_none_or(|next| next.0.id != share.id);
            if boundary { remaining_windows -= 1; }
            if share.mass > representative.3 { representative = (x, y, roof, share.mass); }
            mass += share.mass as f64;
            shares.push(share);
            if cells.peek().is_some() {
                // Ordinary desktop layouts use separate parcels per source
                // window; only >512 tiny eligible windows share a packet.
                if separate_windows {
                    if !boundary && (mass < target_mass || packets.len() + remaining_windows >= desired) { continue; }
                } else if mass < target_mass || packets.len() + 1 >= desired { continue; }
            }
            let index = packets.len();
            let phase = (index as f32 * 2.399963).rem_euclid(TAU);
            let m = mass as f32;
            let radius = (1.25 + m.sqrt() * 0.19).clamp(1.2, 3.2);
            packets.push(CapPacket {
                flake: Flake { x: representative.0, y: representative.1, radius,
                    alpha: (0.64 + m.sqrt()*0.035).min(0.94),
                    speed: cfg.fall_speed.max(15.0) * (0.72 + (index % 7) as f32 * 0.045),
                    phase, freq: 0.75 + (index % 5) as f32 * 0.1 },
                mass: 0.0, original_mass: m, harvested_mass: 0.0, shares: std::mem::take(&mut shares),
                max_height: cfg.max_snow_height, roof: (representative.0, representative.2),
                return_to_roof: index % 5 < 3, path: None,
            });
            mass = 0.0;
            representative.3 = -1.0;
        }
        packets
    }

    /// Start only from existing on-screen flakes. The app owns the once-per-
    /// session gate so rebuilding a screen cannot accidentally replay it.
    pub fn start_holiday(&mut self, cfg: &Config) -> bool {
        if !cfg.holiday_2027 || self.holiday.is_some() || !self.cap_packets.is_empty() {
            return false;
        }
        // Niri does not publish layer surfaces. If it knows tall tiles near
        // the top, use their positions as a conservative panel-safe inset.
        let tile_inset = self.caps.values()
            .filter(|c| !c.floating && c.rect.h >= self.height * 0.60 && c.rect.y > 0.0 && c.rect.y <= self.height * 0.25)
            .map(|c| c.rect.y).reduce(f32::min).unwrap_or(0.0);
        let mut indices: Vec<usize> = self.flakes.iter().enumerate().filter_map(|(i, f)| {
            visible_flake(f, self.width, self.height).then_some(i)
        }).collect();
        let mut packets = self.plan_cap_packets(cfg);
        let normal_len = self.flakes.len();
        indices.extend((0..packets.len()).map(|i| i + normal_len));
        if indices.len() < HOLIDAY_MIN_FLAKES {
            return false;
        }
        // Every visible real flake participates. On a very sparse display,
        // shrink the glyphs rather than inventing extra particles.
        let chosen = indices.len();
        let sparse = (chosen as f32 / 200.0).min(1.0).sqrt();
        let mut bands = Vec::with_capacity(self.caps.len() * 2);
        for cap in self.caps.values() {
            cap.holiday_bands(cfg, &mut bands);
        }
        let Some(bounds) = holiday_layout(self.width, self.height, cfg.layout.reserved_top.max(tile_inset), &bands, sparse) else {
            return false;
        };
        // Assign left-to-right once, minimizing unnecessary crossings; no
        // search / path allocation in the frame loop.
        let flake_at = |i: usize| if i < normal_len { &self.flakes[i] } else { &packets[i-normal_len].flake };
        indices.sort_by(|&a, &b| flake_at(a).x.total_cmp(&flake_at(b).x)
            .then(flake_at(a).y.total_cmp(&flake_at(b).y)).then(a.cmp(&b)));
        let mut points = holiday_points(indices.len(), bounds);
        points.sort_by(|a, b| a.0.0.total_cmp(&b.0.0).then(a.0.1.total_cmp(&b.0.1)));
        let mut targets = vec![None; self.flakes.len()];
        let density_ratio = (500.0 / chosen as f32).min(1.0);
        for (rank, (i, (point, core))) in indices.into_iter().zip(points).enumerate() {
            // At ordinary densities the geometry is all core points, but
            // reserve one in five for a fine cooler crystal layer. This
            // changes appearance alone, not assignment or cardinality.
            let visual_core = core && (chosen > 500 || rank % 5 != 0);
            let f = if i < normal_len { &self.flakes[i] } else { &packets[i-normal_len].flake };
            let lift = (18.0 + (f.y - point.1).abs() * 0.06).min(62.0);
            let turn = (0.69 + f.phase.cos() * 0.23) * if i % 7 == 0 { -1.0 } else { 1.0 };
            let lead_x = (f.x + turn * 15.0).clamp(0.0, self.width);
            let lead_y = (f.y - lift).max(f.y.min(0.5));
            let alpha_power = if visual_core { density_ratio.powf(0.13).max(0.72) }
                else if core { 0.82 } else { density_ratio.sqrt().max(0.30) };
            let path = HolidayFlake {
                from: (f.x, f.y),
                to: point,
                phase: f.phase,
                lead: (lead_x, lead_y),
                turn,
                delay: (0.5 + f.phase.cos() * 0.5) * 0.62,
                release_delay: ((point.0 - bounds.left) / bounds.width).clamp(0.0, 1.0) * 1.33
                    + (0.5 + f.phase.sin() * 0.5) * 0.25,
                radius_scale: (if core { density_ratio.powf(0.12).max(0.72) }
                    else { density_ratio.powf(0.24).max(0.48) })
                    * if visual_core && i % 5 == 0 { 1.14 } else if visual_core { 1.03 }
                    else if core { 0.88 } else { 0.96 },
                formed_alpha: 1.0 - (1.0 - f.alpha).powf(alpha_power),
                core: visual_core,
            };
            if i < normal_len { targets[i] = Some(path); }
            else { packets[i-normal_len].path = Some(path); }
        }
        // Plan only; progressively debit actual height units during the
        // lead-in, while the weighted packets gain reciprocal visibility.
        let mut harvested_caps: Vec<u64> = packets.iter().flat_map(|p| p.shares.iter().map(|s| s.id)).collect();
        harvested_caps.sort_unstable();
        harvested_caps.dedup();
        self.cap_packets = packets;
        self.holiday = Some(Holiday { elapsed: 0.0, targets, bounds, harvested_caps,
            bursts: if cfg.holiday_fireworks {
                festive_bursts(bounds, self.width, self.height, cfg.layout.reserved_top.max(tile_inset), &bands)
            } else { [None; 3] },
            interaction: cfg.holiday_interaction,
            ripples: Vec::with_capacity(MAX_RIPPLES) });
        true
    }

    /// Cancellation refunds still-captured mass to matching source geometry;
    /// when a source vanished/moved or lacks room, the remaining parcel falls
    /// normally. Previously landed mass is never refunded a second time.
    pub fn cancel_holiday(&mut self) {
        if self.holiday.take().is_none() { return; }
        for packet in &mut self.cap_packets {
            if packet.path.take().is_none() { continue; }
            if packet.harvested_mass <= 0.00001 { continue; }
            let fraction = (packet.mass / packet.harvested_mass).clamp(0.0, 1.0);
            for share in &packet.shares {
                let Some(cap) = self.caps.get_mut(&share.id) else { continue; };
                if cap.rect != share.rect || share.cell >= cap.heights.len() || cap.no_snow { continue; }
                // A cap cell may have become covered; restoring its original
                // ledger is safe because hidden mass remains hidden in storage.
                let amount = (share.debited * fraction).min(packet.mass);
                let room = (cap.limit(share.cell, packet.max_height) - cap.heights[share.cell]).max(0.0);
                let credit = room.min(amount);
                cap.heights[share.cell] += credit;
                packet.mass -= credit;
            }
            packet.shares.clear();
        }
        self.cap_packets.retain(|p| p.mass > 0.00001);
    }

    fn finish_holiday(&mut self) {
        self.holiday = None;
        for packet in &mut self.cap_packets {
            packet.path = None;
            packet.shares.clear();
        }
    }

    /// Забывает отложенные шапки окон, которых больше нет.
    pub fn forget_closed(&mut self, alive: impl Fn(u64) -> bool) {
        self.stored.retain(|&(_, id), _| alive(id));
    }

    /// Сравнивает окна с прошлым состоянием и срывает снег там, где что-то сдвинулось.
    pub fn set_scene(&mut self, scene: &Scene, cfg: &Config) {
        if scene.fullscreen {
            self.cancel_holiday();
            return;
        }
        let same_workspace = scene.workspace == self.workspace;
        if !same_workspace {
            self.cancel_holiday();
            // Переключение воркспейса — это не движение окон.
            if let Some(old) = self.workspace {
                for (id, cap) in self.caps.drain() {
                    self.stored.insert((old, id), cap);
                }
            }
            self.caps.clear();
            self.workspace = scene.workspace;
        }

        let mut next = HashMap::with_capacity(scene.windows.len());
        for w in &scene.windows {
            let old = self.caps.remove(&w.id).or_else(|| {
                scene
                    .workspace
                    .and_then(|ws| self.stored.remove(&(ws, w.id)))
            });
            let cap = match old {
                Some(mut cap) => {
                    let (dx, dy) = (w.rect.x - cap.rect.x, w.rect.y - cap.rect.y);
                    let dw = w.rect.w - cap.rect.w;
                    if dx.abs().max(dy.abs()).max(dw.abs()) > MOVE_THRESHOLD {
                        if let Some(holiday) = &mut self.holiday {
                            holiday.register_window_motion(cap.rect, w.rect);
                        }
                        self.shed(&cap, dx + dw * 0.5, cfg);
                        Cap::new(
                            w.rect,
                            w.floating,
                            SETTLE_TIME,
                            cfg.corner_radius,
                            w.maximized,
                        )
                    } else {
                        cap.rect = w.rect;
                        cap.floating = w.floating;
                        cap.corner = Cap::clamp_corner(cfg.corner_radius, w.rect);
                        cap.no_snow = w.maximized;
                        cap.heights
                            .resize((w.rect.w / CELL).ceil().max(1.0) as usize, 0.0);
                        cap.hidden.resize(cap.heights.len(), false);
                        cap
                    }
                }
                None => Cap::new(
                    w.rect,
                    w.floating,
                    SETTLE_TIME,
                    cfg.corner_radius,
                    w.maximized,
                ),
            };
            next.insert(w.id, cap);
        }

        // Окно закрыли или увезли за край экрана: его снег падает вниз.
        let gone: Vec<Cap> = self.caps.drain().map(|(_, c)| c).collect();
        for cap in &gone {
            self.shed(cap, 0.0, cfg);
        }
        self.caps = next;

        // Плавающие окна лежат поверх тайлов и закрывают их шапки.
        let floating: Vec<(u64, Rect)> = scene
            .windows
            .iter()
            .filter(|w| w.floating)
            .map(|w| (w.id, w.rect))
            .collect();
        for (id, cap) in &mut self.caps {
            for i in 0..cap.hidden.len() {
                let x = cap.cell_x(i);
                let y = cap.rect.y;
                cap.hidden[i] = !cap.floating
                    && floating.iter().any(|(fid, r)| {
                        fid != id && x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h
                    });
            }
        }
        // A same-workspace geometry update can move an existing icy edge into
        // the chosen text box. Do not re-form over it or replay on a new box.
        if let Some(bounds) = self.holiday.as_ref().filter(|h| h.elapsed < HOLIDAY_RELEASE).map(|h| h.bounds) {
            let mut bands = Vec::with_capacity(self.caps.len() * 2);
            for cap in self.caps.values() {
                cap.holiday_bands(cfg, &mut bands);
            }
            if !holiday_clear(bounds, &bands) {
                self.cancel_holiday();
            } else if let Some(holiday) = &mut self.holiday {
                for slot in &mut holiday.bursts {
                    if slot.is_some_and(|b| bands.iter().any(|&band| !rect_disjoint(b.extent(), band))) {
                        *slot = None;
                    }
                }
            }
        }
    }

    /// Превращает шапку в падающие комья с импульсом против движения окна.
    fn shed(&mut self, cap: &Cap, dx: f32, cfg: &Config) {
        let against = if dx.abs() > MOVE_THRESHOLD {
            -dx.signum()
        } else {
            0.0
        };
        // Сосульки обламываются и падают льдинками с кончика.
        let bottom = cap.rect.y + cap.rect.h;
        for ic in cap.icicles.iter().filter(|ic| ic.len >= 1.5) {
            if self.debris.len() >= MAX_DEBRIS {
                break;
            }
            let rng = &mut self.rng;
            self.debris.push(Debris {
                x: cap.rect.x + ic.x,
                y: bottom + ic.len,
                vx: against * range(rng, 10.0, 50.0) + range(rng, -10.0, 10.0),
                vy: range(rng, 0.0, 40.0),
                radius: range(rng, 0.9, 1.5),
                life: range(rng, 0.9, 1.6),
            });
        }
        let mut carry = 0.0;
        for (i, &h) in cap.heights.iter().enumerate() {
            if cap.hidden[i] || h < 0.5 {
                continue;
            }
            // Одна частица примерно на 12 px² снега.
            carry += h * CELL / 12.0;
            while carry >= 1.0 && self.debris.len() < MAX_DEBRIS {
                carry -= 1.0;
                let rng = &mut self.rng;
                self.debris.push(Debris {
                    x: cap.cell_x(i) + range(rng, -CELL, CELL),
                    y: cap.rect.y - rng.f32() * h,
                    vx: against * range(rng, 40.0, 160.0)
                        + range(rng, -25.0, 25.0)
                        + cfg.wind_strength * 0.3,
                    vy: -range(rng, 20.0, 110.0),
                    radius: range(rng, 1.0, 2.6),
                    life: range(rng, 1.4, 2.8),
                });
            }
        }
    }

    pub fn step(&mut self, dt: f32, cfg: &Config) {
        if !dt.is_finite() || dt < 0.0 {
            return;
        }
        self.time += dt;
        if !cfg.holiday_2027 {
            self.cancel_holiday();
        }
        if let Some(holiday) = &mut self.holiday {
            let old_elapsed = holiday.elapsed;
            holiday.elapsed = (holiday.elapsed + dt).min(HOLIDAY_DURATION);
            if old_elapsed < HOLIDAY_LEAD {
                let fraction = ease(holiday.elapsed / HOLIDAY_LEAD);
                // Debit only mass still present on the actual, matching roof.
                // A moved/closed/covered source stops transferring immediately;
                // its untouched remainder stays with the ordinary cap/shed.
                for packet in &mut self.cap_packets {
                    for share in &mut packet.shares {
                        if !cap_top_exposed(&self.caps, share.id, share.cell, self.width, self.height) { continue; }
                        let Some(cap) = self.caps.get_mut(&share.id) else { continue; };
                        if cap.rect != share.rect { continue; }
                        let amount = (share.mass * fraction - share.debited).max(0.0).min(cap.heights[share.cell]);
                        cap.heights[share.cell] -= amount;
                        share.debited += amount;
                        packet.mass += amount;
                        packet.harvested_mass += amount;
                    }
                }
            }
        }
        let t = self.time;
        // Общий порывистый ветер плюс личное покачивание каждой снежинки.
        let gust = cfg.wind_strength * (0.6 * (t * 0.21).sin() + 0.4 * (t * 0.57 + 1.7).sin());

        for cap in self.caps.values_mut() {
            cap.settle = (cap.settle - dt).max(0.0);
        }

        // Сосульки растут там, где наметён снег; длину ограничивает край экрана.
        let max_len = cfg.icicle_max_len;
        let enabled = cfg.icicles && max_len > 0.5 && cfg.max_snow_height > 0.0;
        for (&id, cap) in &mut self.caps {
            if self.holiday.as_ref().is_some_and(|h| h.harvested_caps.binary_search(&id).is_ok()) { continue; }
            if !enabled || cap.no_snow {
                cap.icicles.clear();
                cap.icicles_ready = false;
                continue;
            }
            if !cap.icicles_ready {
                cap.place_icicles(&mut self.rng, cap.corner);
            }
            let room = (self.height - (cap.rect.y + cap.rect.h) - 1.0).max(0.0);
            let width = cap.rect.w;
            let full = cfg.max_snow_height * 0.5;
            for i in 0..cap.icicles.len() {
                let ic = cap.icicles[i];
                if ic.x >= width {
                    continue;
                }
                let fill = (cap.snow_above(ic.x) / full).clamp(0.0, 1.0);
                // Пока шапка тонкая, сосульки нет совсем.
                let want = if fill < 0.3 {
                    0.0
                } else {
                    max_len * ic.scale * fill
                }
                .min(room);
                let ic = &mut cap.icicles[i];
                if ic.len < want {
                    ic.len = (ic.len + 2.0 * dt).min(want);
                } else {
                    ic.len = want.max(ic.len - 6.0 * dt).min(ic.len);
                }
            }
            cap.icicles.retain(|ic| ic.x < width);
        }

        for (i, flake) in self.flakes.iter_mut().enumerate() {
            if let Some(holiday) = &self.holiday {
                if let Some(path) = holiday.targets[i] {
                    (flake.x, flake.y) = holiday.point_at(flake, path, self.width, self.height);
                }
                // All visible flakes are in the effect. Do not introduce
                // newly falling / respawned snow during its choreography.
                continue;
            }
            let prev_y = flake.y;
            flake.y += flake.speed * dt;
            let sway = (t * flake.freq + flake.phase).sin() * cfg.wind_strength * 0.6;
            flake.x = (flake.x + (gust + sway) * dt).rem_euclid(self.width.max(1.0));

            // Пересекла ли снежинка поверхность чьей-то шапки? Берём самую верхнюю.
            let mut hit: Option<(u64, usize, f32)> = None;
            for (&id, cap) in &self.caps {
                let local = flake.x - cap.rect.x;
                // Окно у самого верха экрана: шапку всё равно не видно.
                if cap.settle > 0.0
                    || cap.no_snow
                    || local < 0.0
                    || local >= cap.rect.w
                    || cap.rect.y < 2.0
                {
                    continue;
                }
                let i = ((local / CELL) as usize).min(cap.heights.len() - 1);
                let surface = cap.rect.y + cap.drop_at((i as f32 + 0.5) * CELL) - cap.heights[i];
                if !cap.hidden[i]
                    && prev_y < surface
                    && flake.y >= surface
                    && hit.is_none_or(|h| surface < h.2)
                {
                    hit = Some((id, i, surface));
                }
            }

            let mut respawn = flake.y > self.height + flake.radius;
            if let Some((id, i, _)) = hit {
                if cfg.max_snow_height > 0.0 && self.rng.f32() < cfg.catch_chance {
                    if let Some(cap) = self.caps.get_mut(&id) {
                        let amount = flake.radius * 6.0;
                        cap.deposit(i, amount, cfg.max_snow_height);
                        respawn = true;
                    }
                }
            }
            if respawn {
                *flake = new_flake(&mut self.rng, self.width, -4.0, cfg.fall_speed);
            }
        }

        // Settled snow is guided through the same real shape, then becomes
        // independent weighted falling packets. A roof landing is accepted
        // only by a current, exposed collision with actual available capacity.
        let w = self.width;
        let h = self.height;
        for packet in &mut self.cap_packets {
            let f = &mut packet.flake;
            let old = (f.x, f.y);
            let mut collide = true;
            if let (Some(holiday), Some(path)) = (&self.holiday, packet.path) {
                let release = HOLIDAY_RELEASE + path.release_delay;
                collide = holiday.elapsed >= release;
                if collide && packet.return_to_roof {
                    let duration = HOLIDAY_DURATION - release;
                    let p = ((holiday.elapsed-release)/duration).clamp(0.0, 1.0);
                    let (hx, hy) = holiday.hold_position(path, release);
                    // Fly toward a real original roof just above its top,
                    // then finish with a gentle downward leg. If it moved or
                    // is now covered, collision fails and snow keeps falling.
                    let (rx, ry) = packet.roof;
                    let vx = mix(hx, rx, ease(p));
                    let y = if p < 0.66 {
                        mix(hy, (ry - 25.0).max(0.1), ease(p / 0.66))
                    } else {
                        mix((ry - 25.0).max(0.1), ry + 21.0, ((p-0.66)/0.34).powi(2))
                    };
                    f.x = vx.clamp(0.0, w);
                    f.y = y.min(h + f.radius);
                    // Don't deposit while travelling to the roof above its top.
                    collide = p >= 0.66;
                } else {
                    (f.x, f.y) = holiday.point_at(f, path, w, h);
                }
            } else {
                f.y += f.speed * dt;
                f.x = (f.x + gust * dt * 0.55).clamp(0.0, w);
            }
            if collide {
                if let Some((id, i)) = packet_hit(&self.caps, old, (f.x, f.y), w, h) {
                    let credit = deposit_packet(&mut self.caps, id, i, packet.mass, cfg.max_snow_height, w, h);
                    packet.mass = (packet.mass - credit).max(0.0);
                }
            }
        }
        let still_lifting = self.holiday.as_ref().is_some_and(|holiday| holiday.elapsed < HOLIDAY_LEAD);
        self.cap_packets.retain(|p| (still_lifting || p.mass > 0.00001) && p.flake.y <= h + p.flake.radius);

        // Коэффициент диффузии не зависит от FPS и остаётся устойчивым (< 0.5).
        let k = (dt * 4.0).min(0.25);
        for (&id, cap) in &mut self.caps {
            if self.holiday.as_ref().is_some_and(|h| h.harvested_caps.binary_search(&id).is_ok()) { continue; }
            cap.smooth(k, cfg.max_snow_height);
        }

        let height = self.height;
        for p in &mut self.debris {
            p.vy = (p.vy + GRAVITY * dt).min(420.0);
            p.vx *= 1.0 - (1.4 * dt).min(0.9);
            p.x += p.vx * dt;
            p.y += p.vy * dt;
            p.life -= dt;
        }
        self.debris.retain(|p| p.life > 0.0 && p.y < height + 4.0);
        if self.holiday.as_ref().is_some_and(|h| h.elapsed >= HOLIDAY_DURATION) {
            self.finish_holiday();
        }
    }

    pub fn sprites(&self, out: &mut Vec<Sprite>) {
        out.clear();
        if let Some(holiday) = &self.holiday {
            out.extend(self.flakes.iter().enumerate().map(|(i, f)| {
                let (radius, alpha) = holiday.targets[i]
                    .map(|path| holiday.appearance(f, path)).unwrap_or((f.radius, f.alpha));
                Sprite { x: f.x, y: f.y, radius, alpha, tint: holiday.targets[i].and_then(|path| holiday.tint(path)) }
            }));
        } else {
            out.extend(self.flakes.iter().map(|f| Sprite {
                x: f.x, y: f.y, radius: f.radius, alpha: f.alpha, tint: None,
            }));
        }
        out.extend(self.cap_packets.iter().map(|p| {
            let f = &p.flake;
            let (radius, alpha, tint) = if let (Some(h), Some(path)) = (&self.holiday, p.path) {
                let (r, a) = h.appearance(f, path);
                (r, a, h.tint(path))
            } else { (f.radius, f.alpha, None) };
            let fraction = (p.mass / p.original_mass).clamp(0.0, 1.0);
            Sprite { x: f.x, y: f.y, radius: radius * fraction.sqrt().max(0.35),
                alpha: alpha * fraction, tint }
        }));
        out.extend(self.debris.iter().map(|p| Sprite {
            x: p.x,
            y: p.y,
            radius: p.radius,
            alpha: (p.life * 1.5).min(0.95), tint: None,
        }));
        if let Some(holiday) = &self.holiday {
            holiday.append_sparks(out, self.width, self.height);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::niri::VisibleWindow;

    fn scene(x: f32) -> Scene {
        Scene {
            workspace: Some(1),
            fullscreen: false,
            windows: vec![VisibleWindow {
                id: 7,
                rect: Rect {
                    x,
                    y: 300.0,
                    w: 600.0,
                    h: 500.0,
                },
                floating: false,
                maximized: false,
            }],
        }
    }

    #[test]
    fn snow_piles_up_then_falls_off_when_window_moves() {
        let cfg = Config {
            wind_strength: 5.0,
            ..Config::default()
        };
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 1);
        snow.set_scene(&scene(100.0), &cfg);
        for _ in 0..3600 {
            snow.step(1.0 / 60.0, &cfg);
        }
        let cap = &snow.caps[&7];
        let max = cap.heights.iter().copied().fold(0.0, f32::max);
        assert!(
            max > 4.0 && max <= cfg.max_snow_height + 0.01,
            "max = {max}"
        );
        // Ни одна ячейка не выше своего предела: у скруглённых углов снега почти нет.
        for i in 0..cap.heights.len() {
            let limit = cap.limit(i, cfg.max_snow_height);
            assert!(
                cap.heights[i] <= limit + 1e-3,
                "ячейка {i}: {} > {limit}",
                cap.heights[i]
            );
        }
        assert!(cap.heights[cap.heights.len() - 1] < 2.0 && cap.heights[0] < 2.0);
        let corner = cap.heights[0];
        assert!(
            corner < cfg.max_snow_height / 2.0 && corner < max,
            "у угла: {corner}, max {max}"
        );

        snow.set_scene(&scene(100.5), &cfg); // дрожание в пределах порога
        assert!(snow.debris.is_empty());
        snow.set_scene(&scene(400.0), &cfg);
        assert!(snow.debris.len() > 50);
        assert!(snow.caps[&7].heights.iter().all(|&h| h == 0.0));
        // Окно уехало вправо — комья в среднем летят влево.
        let vx: f32 = snow.debris.iter().map(|p| p.vx).sum();
        assert!(vx < 0.0);
    }

    #[test]
    fn maximized_window_gets_no_snow_and_shed_on_the_way() {
        let cfg = Config::default();
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 3);
        snow.set_scene(&scene(100.0), &cfg);
        for _ in 0..3600 {
            snow.step(1.0 / 60.0, &cfg);
        }
        assert!(snow.caps[&7].heights.iter().any(|&h| h > 1.0));
        // Win+F: окно стало шире и развёрнуто. Старый сугроб осыпался, новый не растёт.
        let mut wide = scene(16.0);
        wide.windows[0].rect.w = 1888.0;
        wide.windows[0].maximized = true;
        snow.set_scene(&wide, &cfg);
        assert!(!snow.debris.is_empty());
        for _ in 0..7200 {
            snow.step(1.0 / 60.0, &cfg);
        }
        assert!(snow.caps[&7].heights.iter().all(|&h| h == 0.0));
    }

    #[test]
    fn corner_curve_matches_a_circle() {
        let rect = Rect {
            x: 0.0,
            y: 0.0,
            w: 400.0,
            h: 300.0,
        };
        let cap = Cap::new(rect, false, 0.0, 12.0, false);
        assert!((cap.drop_at(0.0) - 12.0).abs() < 1e-4);
        assert!((cap.drop_at(400.0) - 12.0).abs() < 1e-4);
        assert_eq!(cap.drop_at(12.0), 0.0);
        assert_eq!(cap.drop_at(200.0), 0.0);
        let (x, d) = (3.0_f32, cap.drop_at(3.0));
        // Точка (x, d) лежит на окружности с центром (12, 12).
        assert!(((12.0 - x).powi(2) + (12.0 - d).powi(2) - 144.0).abs() < 1e-3);
    }

    #[test]
    fn workspace_switch_keeps_the_cap() {
        let cfg = Config::default();
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 2);
        snow.set_scene(&scene(100.0), &cfg);
        snow.caps.get_mut(&7).unwrap().heights[50] = 9.0;
        snow.set_scene(
            &Scene {
                workspace: Some(2),
                ..Scene::default()
            },
            &cfg,
        );
        assert!(snow.caps.is_empty() && snow.debris.is_empty());
        snow.set_scene(&scene(100.0), &cfg);
        assert_eq!(snow.caps[&7].heights[50], 9.0);
    }

    #[test]
    fn icicles_grow_under_snow_and_fall_with_the_cap() {
        let cfg = Config::default();
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 3);
        snow.set_scene(&scene(100.0), &cfg);
        for _ in 0..(60 * 60) {
            snow.step(1.0 / 60.0, &cfg);
        }
        let cap = &snow.caps[&7];
        let longest = cap.icicles.iter().map(|ic| ic.len).fold(0.0, f32::max);
        assert!(!cap.icicles.is_empty());
        assert!(longest > 3.0, "сосульки не выросли: {longest}");
        assert!(
            longest <= cfg.icicle_max_len + 0.01,
            "слишком длинная: {longest}"
        );
        // Сосульки не выходят за скруглённые углы.
        let w = cap.rect.w;
        assert!(cap
            .icicles
            .iter()
            .all(|ic| ic.x > cap.corner && ic.x < w - cap.corner));

        let before = snow.debris.len();
        snow.set_scene(&scene(400.0), &cfg);
        assert!(snow.debris.len() > before);
        assert!(
            snow.caps[&7].icicles.is_empty()
                || snow.caps[&7].icicles.iter().all(|ic| ic.len == 0.0)
        );
    }

    #[test]
    fn icicles_can_be_turned_off() {
        let cfg = Config {
            icicles: false,
            ..Config::default()
        };
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 3);
        snow.set_scene(&scene(100.0), &cfg);
        for _ in 0..600 {
            snow.step(1.0 / 60.0, &cfg);
        }
        assert!(snow.caps[&7].icicles.is_empty());
    }

    #[test]
    fn holiday_layout_uses_safe_width_height_and_four_separated_glyphs() {
        for (w, h) in [(320.0, 240.0), (800.0, 600.0), (2560.0, 1440.0), (720.0, 1440.0)] {
            let bounds = holiday_layout(w, h, 0.0, &[], 1.0).unwrap();
            assert!(bounds.width <= (w * 0.62).min(1050.0) + 0.01);
            assert!(bounds.height <= (h * 0.215).min(275.0) + 0.01);
            assert!((bounds.left + bounds.width * 0.5 - w * 0.5).abs() < 0.01);
            assert!(bounds.top >= 42.0 && bounds.top + bounds.height <= h * 0.45);
            let points = holiday_points(400, bounds);
            assert_eq!(points.len(), 400);
            let mut digit_count = [0; 4];
            for ((x, y), _) in points {
                assert!(x.is_finite() && y.is_finite());
                assert!((0.0..w).contains(&x) && (0.0..h).contains(&y));
                let u = (x - bounds.left) / (bounds.width / TEXT_WIDTH);
                let digit = ((u + 0.08) / 0.9).floor().clamp(0.0, 3.0) as usize;
                // There are genuine inter-digit gaps (allow tiny snow grain).
                assert!((-0.08..=0.78).contains(&(u - digit as f32 * 0.9)));
                digit_count[digit] += 1;
            }
            assert!(digit_count.iter().all(|&n| n >= 50), "{digit_count:?}");
        }
        assert!(holiday_layout(220.0, 100.0, 0.0, &[], 1.0).is_none());
        assert!(holiday_layout(800.0, 600.0, 200.0, &[], 1.0).is_none());
    }

    #[test]
    fn holiday_text_avoids_real_full_width_cap_and_retains_all_flakes() {
        let cfg = Config::default();
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 27);
        let mut crossing = scene(0.0);
        crossing.windows[0].rect = Rect { x: 0.0, y: 300.0, w: 1920.0, h: 400.0 };
        snow.set_scene(&crossing, &cfg);
        snow.caps.get_mut(&7).unwrap().heights.fill(12.0);
        let mut bands = Vec::new();
        snow.caps[&7].holiday_bands(&cfg, &mut bands);
        assert_eq!(bands.len(), 1);
        let nominal = holiday_layout(1920.0, 1080.0, 0.0, &[], 1.0).unwrap();
        assert!(!holiday_clear(nominal, &bands));
        assert!(snow.start_holiday(&cfg));
        let holiday = snow.holiday.as_ref().unwrap();
        assert!(holiday.bounds.width <= 1920.0 * 0.50);
        assert!(holiday_clear(holiday.bounds, &bands));
        assert!(holiday.bounds.top + holiday.bounds.height + holiday_padding(holiday.bounds.height) <= bands[0].y);
        assert_eq!(holiday.targets.iter().flatten().count(), cfg.flake_count);
        snow.step(HOLIDAY_LEAD, &cfg);
        assert!(snow.caps[&7].heights.iter().all(|&h| h <= 0.0001));
        assert!(!snow.cap_packets.is_empty() && snow.cap_packets.len() <= MAX_HOLIDAY_CAP_PACKETS);
        let mass: f32 = snow.cap_packets.iter().map(|p| p.mass).sum();
        assert!((mass - 12.0 * snow.caps[&7].heights.len() as f32).abs() < 0.05);
    }

    #[test]
    fn holiday_keeps_large_form_when_side_cap_is_clear_and_skips_blocked_upper_space() {
        let side = Rect { x: 0.0, y: 250.0, w: 190.0, h: 30.0 };
        let normal = holiday_layout(1920.0, 1080.0, 0.0, &[], 1.0).unwrap();
        let safe = holiday_layout(1920.0, 1080.0, 0.0, &[side], 1.0).unwrap();
        assert_eq!((normal.left, normal.top, normal.width, normal.height), (safe.left, safe.top, safe.width, safe.height));
        let bands: Vec<Rect> = [60.0, 180.0, 300.0, 420.0].into_iter()
            .map(|y| Rect { x: 0.0, y, w: 1920.0, h: 25.0 }).collect();
        assert!(holiday_layout(1920.0, 1080.0, 0.0, &bands, 1.0).is_none());
    }

    #[test]
    fn holiday_cancels_without_moving_particles_if_hidden_cap_is_revealed() {
        let cfg = Config::default();
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 28);
        let mut crossing = scene(0.0);
        crossing.windows[0].rect = Rect { x: 0.0, y: 300.0, w: 1920.0, h: 400.0 };
        let mut covered = crossing.clone();
        covered.windows.push(VisibleWindow {
            id: 8, rect: Rect { x: 0.0, y: 250.0, w: 1920.0, h: 100.0 },
            floating: true, maximized: false,
        });
        snow.set_scene(&covered, &cfg);
        snow.caps.get_mut(&7).unwrap().heights.fill(12.0);
        assert!(snow.caps[&7].hidden.iter().all(|&hidden| hidden));
        assert!(snow.start_holiday(&cfg));
        assert!(snow.holiday.as_ref().unwrap().bounds.width > 1920.0 * 0.50);
        let before = snow.flakes.iter().map(|f| (f.x, f.y)).collect::<Vec<_>>();
        // Closing/removing the floating cover reveals a real crossing cap;
        // this is a scene update, not a reason to replay or teleport snow.
        snow.set_scene(&crossing, &cfg);
        assert!(snow.holiday.is_none());
        assert_eq!(before, snow.flakes.iter().map(|f| (f.x, f.y)).collect::<Vec<_>>());
        assert!(snow.caps[&7].heights.iter().all(|&h| h == 12.0));
    }

    #[test]
    fn festive_comet_rises_blooms_radially_and_fades_without_extra_flakes() {
        let cfg = Config::default();
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 73);
        assert!(snow.start_holiday(&cfg));
        let holiday = snow.holiday.as_mut().unwrap();
        assert!(holiday.bursts.iter().all(Option::is_some));
        for burst in holiday.bursts.into_iter().flatten() {
            let mut sample = |age: f32| {
                holiday.elapsed = burst.start + age;
                let mut v = Vec::new();
                holiday.append_sparks(&mut v, 1920.0, 1080.0);
                v.into_iter().filter(|s| s.tint.is_some_and(|(kind, _)| kind == burst.tint)).collect::<Vec<_>>()
            };
            let before = sample(-0.275);
            assert!(before.is_empty());
            let launch_early = sample(-0.20);
            let launch_late = sample(-0.03);
            let head = |v: &[Sprite]| v.iter().copied().max_by(|a,b| a.alpha.total_cmp(&b.alpha)).unwrap();
            assert!(head(&launch_early).y - head(&launch_late).y > burst.ascent * 0.5);
            assert!(launch_late.len() >= 4 && launch_late.len() <= 5);
            assert!(launch_late.iter().any(|s| s.radius < 1.5 && s.alpha < 0.20));
            let radial = sample(0.20 * BURST_DURATION);
            let spread = |v: &[Sprite]| v.iter().map(|s| (s.x-burst.center.0).hypot(s.y-burst.center.1)).fold(0.0_f32, f32::max);
            let strong: Vec<_> = radial.iter().filter(|s| s.radius >= 2.5 && s.alpha >= 0.60).collect();
            assert_eq!(strong.len(), 16);
            for (sx,sy) in [(1.0,1.0),(-1.0,1.0),(1.0,-1.0),(-1.0,-1.0)] {
                assert!(strong.iter().any(|s| (s.x-burst.center.0)*sx > 4.0 && (s.y-burst.center.1)*sy > 4.0));
            }
            assert!(radial.iter().any(|s| s.radius < 1.4 && s.alpha < 0.25));
            let expanded = sample(0.55 * BURST_DURATION);
            assert!(spread(&expanded) > spread(&radial) * 1.3);
            assert!(head(&sample(0.96 * BURST_DURATION)).alpha < head(&radial).alpha * 0.07);
            assert!(sample(BURST_DURATION + 0.002).is_empty());
            for v in [launch_early, launch_late, radial, expanded] {
                assert!(v.len() <= 90);
                assert!(v.iter().all(|s| s.alpha <= 0.75 && s.radius <= 8.0
                    && s.x >= burst.extent().x && s.x <= burst.extent().x + burst.extent().w
                    && s.y >= burst.extent().y && s.y <= burst.extent().y + burst.extent().h));
            }
        }
        assert_eq!(holiday.targets.iter().flatten().count(), cfg.flake_count);
    }

    #[test]
    fn festive_bursts_fit_side_and_panel_geometry_skip_caps_and_keep_tint_alpha() {
        let bounds = HolidayBounds { left: 380.0, top: 155.0, width: 840.0, height: 210.0 };
        let left_cap = Rect { x: 0.0, y: 100.0, w: 300.0, h: 510.0 };
        let right_clear = festive_bursts(bounds, 1600.0, 900.0, 100.0, &[left_cap]);
        assert!(right_clear[0].is_none() && right_clear[2].is_none());
        let b = right_clear[1].unwrap();
        let e = b.extent();
        assert!(e.x >= bounds.left + bounds.width + holiday_padding(bounds.height));
        assert!(e.y >= 105.0 && e.x + e.w <= 1598.0 && e.y + e.h <= 895.0);
        assert!(rect_disjoint(e, left_cap));
        let all = festive_bursts(bounds, 1600.0, 900.0, 100.0, &[]);
        assert!(all.iter().all(Option::is_some));
        let blocked = [left_cap, Rect { x: 1300.0, y: 100.0, w: 300.0, h: 510.0 }];
        assert!(festive_bursts(bounds, 1600.0, 900.0, 100.0, &blocked).iter().all(Option::is_none));
        let base = [0.64, 0.76, 0.81, 0.52];
        for tint in HolidayTint::ALL {
            assert_eq!(tint.color(base, 0.0), base);
            let c = tint.color(base, 0.90);
            assert_eq!(c[3], base[3]);
            assert!(c[..3].iter().zip(base).all(|(&v, b)| v > 0.0 && v <= b));
        }
    }

    #[test]
    fn festive_tints_are_only_during_holiday_and_layered() {
        let default = Config { holiday_fireworks: false, ..Config::default() };
        let mut ordinary = Snow::new(1280.0, 720.0, &default, 78);
        let mut baseline = Vec::new();
        ordinary.sprites(&mut baseline);
        assert!(ordinary.start_holiday(&default));
        // At t=0 the festive branch has exactly the normal visual
        // representation, and cancellation without a step restores it.
        let mut festive = Vec::new();
        ordinary.sprites(&mut festive);
        assert_eq!(baseline, festive);
        ordinary.holiday.as_mut().unwrap().elapsed = 4.50;
        ordinary.sprites(&mut festive);
        assert_eq!(festive.len(), default.flake_count);
        assert_eq!(festive.iter().filter(|s| s.tint.is_some_and(|(t,_)| t == HolidayTint::Pearl)).count(), 400);
        assert_eq!(festive.iter().filter(|s| s.tint.is_some_and(|(t,_)| t == HolidayTint::Frost)).count(), 100);
        ordinary.cancel_holiday();
        ordinary.sprites(&mut festive);
        assert_eq!(baseline, festive);
        let cfg = Config { flake_count: 5000, holiday_fireworks: false, ..Config::default() };
        let mut snow = Snow::new(1280.0, 720.0, &cfg, 77);
        let mut sprites = Vec::new();
        snow.sprites(&mut sprites);
        assert!(sprites.iter().all(|s| s.tint.is_none()));
        assert!(snow.start_holiday(&cfg));
        snow.holiday.as_mut().unwrap().elapsed = 4.50;
        snow.sprites(&mut sprites);
        assert_eq!(sprites.len(), cfg.flake_count);
        let pearl = sprites.iter().filter(|s| s.tint.is_some_and(|(t,_)| t == HolidayTint::Pearl)).count();
        let frost = sprites.iter().filter(|s| s.tint.is_some_and(|(t,_)| t == HolidayTint::Frost)).count();
        assert_eq!((pearl, frost), (500, 4500));
        assert!(snow.holiday.as_ref().unwrap().bursts.iter().all(Option::is_none));
        snow.cancel_holiday();
        snow.sprites(&mut sprites);
        assert!(sprites.iter().all(|s| s.tint.is_none()));
    }

    fn cap_mass(snow: &Snow) -> f32 {
        snow.caps.values().map(|c| c.heights.iter().sum::<f32>()).sum()
    }

    fn packet_mass(snow: &Snow) -> f32 {
        snow.cap_packets.iter().map(|p| p.mass).sum()
    }

    #[test]
    fn v4_lifts_all_exposed_roof_mass_and_refunds_exactly_on_cancel() {
        let cfg = Config { holiday_fireworks: false, ..Config::default() };
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 84);
        let mut setup = scene(200.0);
        setup.windows[0].floating = true;
        setup.windows[0].rect.y = 470.0;
        setup.windows.push(VisibleWindow { id: 8,
            rect: Rect { x: 200.0, y: 410.0, w: 230.0, h: 120.0 },
            floating: true, maximized: false });
        snow.set_scene(&setup, &cfg);
        let cap = snow.caps.get_mut(&7).unwrap();
        for i in 0..cap.heights.len() { cap.heights[i] = cap.limit(i, cfg.max_snow_height).min(6.0); }
        let original = cap.heights.clone();
        let total = cap_mass(&snow);
        let exposed: Vec<_> = (0..original.len()).map(|i| cap_top_exposed(&snow.caps, 7, i, snow.width, snow.height)).collect();
        assert!(exposed.iter().any(|&b| b) && exposed.iter().any(|&b| !b));
        assert!(snow.start_holiday(&cfg));
        let expected_mass: f32 = original.iter().zip(&exposed).filter_map(|(&h,&visible)| visible.then_some(h)).sum();
        assert_eq!(packet_mass(&snow), 0.0);
        snow.step(HOLIDAY_LEAD * 0.5, &cfg);
        assert!((packet_mass(&snow) - expected_mass * 0.5).abs() < 0.01);
        assert!((cap_mass(&snow)+packet_mass(&snow)-total).abs() < 0.02);
        snow.step(HOLIDAY_LEAD * 0.5, &cfg);
        assert!((packet_mass(&snow) - expected_mass).abs() < 0.01);
        assert!((cap_mass(&snow)+packet_mass(&snow)-total).abs() < 0.02);
        for (i, &visible) in exposed.iter().enumerate() {
            assert!((snow.caps[&7].heights[i] - if visible { 0.0 } else { original[i] }).abs() < 0.0001);
        }
        assert!(snow.cap_packets.iter().all(|p| p.path.is_some() && p.flake.y <= p.roof.1));
        assert!(snow.cap_packets.len() <= MAX_HOLIDAY_CAP_PACKETS);
        assert_eq!(snow.holiday.as_ref().unwrap().targets.iter().flatten().count(), cfg.flake_count);
        for _ in 0..300 { snow.step(1.0/60.0, &cfg); }
        assert!((cap_mass(&snow)+packet_mass(&snow)-total).abs() < 0.02);
        snow.cancel_holiday();
        assert!(snow.cap_packets.is_empty());
        for (before, after) in original.iter().zip(&snow.caps[&7].heights) {
            assert!((before-after).abs() < 0.0001);
        }
    }

    #[test]
    fn v4_roof_particles_physically_land_with_mass_conservation() {
        let cfg = Config { catch_chance: 0.0, holiday_fireworks: false, ..Config::default() };
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 85);
        let mut setup = scene(650.0);
        setup.windows[0].floating = true;
        setup.windows[0].rect.y = 530.0;
        snow.set_scene(&setup, &cfg);
        let cap = snow.caps.get_mut(&7).unwrap();
        for i in 22..165 { cap.heights[i] = 5.0; }
        let total = cap_mass(&snow);
        assert!(snow.start_holiday(&cfg));
        assert_eq!(cap_mass(&snow), total);
        let mut saw_landing = false;
        let mut sprites = Vec::new();
        for _ in 0..(60*11 + 30) {
            snow.step(1.0/60.0, &cfg);
            snow.sprites(&mut sprites);
            let now = snow.holiday.as_ref().unwrap().elapsed;
            let deposited = cap_mass(&snow);
            if now >= HOLIDAY_LEAD && now < HOLIDAY_RELEASE { assert!(deposited < 0.001); }
            else if now >= HOLIDAY_RELEASE { saw_landing |= deposited > 0.0; }
            assert!((deposited + packet_mass(&snow) - total).abs() < 0.03,
                    "mass mismatch t={now}: {deposited} + {} != {total}", packet_mass(&snow));
            assert!(sprites.len() <= cfg.flake_count + MAX_HOLIDAY_CAP_PACKETS);
            assert!(sprites.iter().all(|s| s.x.is_finite() && s.y.is_finite() && s.alpha.is_finite()));
        }
        let landed = cap_mass(&snow);
        assert!(saw_landing && landed > total * 0.20, "{landed}/{total}");
        assert!(snow.cap_packets.iter().all(|p| p.mass > 0.0));
        assert!(snow.caps[&7].heights.iter().enumerate().all(|(i,&height)| height <= snow.caps[&7].limit(i,cfg.max_snow_height) + 1e-5));
        // Finish does not teleport residual mass to roofs; it continues as
        // ordinary falling weighed particles.
        for _ in 0..12 { snow.step(1.0/60.0, &cfg); }
        assert!(snow.holiday.is_none());
        assert!(snow.cap_packets.iter().all(|p| p.path.is_none()));
    }

    #[test]
    fn v4_mid_lift_cancel_and_source_closure_do_not_duplicate_mass() {
        let cfg = Config { holiday_fireworks: false, ..Config::default() };
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 87);
        let mut setup = scene(420.0);
        setup.windows[0].rect.y = 480.0;
        snow.set_scene(&setup, &cfg);
        snow.caps.get_mut(&7).unwrap().heights[40..100].fill(5.0);
        let original = snow.caps[&7].heights.clone();
        let total = cap_mass(&snow);
        assert!(snow.start_holiday(&cfg));
        snow.step(HOLIDAY_LEAD * 0.5, &cfg);
        assert!((packet_mass(&snow)-total*0.5).abs() < 0.001);
        snow.cancel_holiday();
        assert!(snow.cap_packets.is_empty());
        assert_eq!(snow.caps[&7].heights, original);
        assert!(snow.start_holiday(&cfg));
        snow.step(HOLIDAY_LEAD * 0.5, &cfg);
        let captured = packet_mass(&snow);
        snow.set_scene(&Scene { workspace: setup.workspace, ..Scene::default() }, &cfg);
        // The uncollected remainder belongs to normal cap shedding; the
        // selected packets cannot debit a removed cap in subsequent frames.
        snow.step(HOLIDAY_LEAD * 0.5, &cfg);
        assert!((packet_mass(&snow)-captured).abs() < 0.001);
        snow.cancel_holiday();
        assert!(snow.caps.is_empty());
        assert!((packet_mass(&snow)-captured).abs() < 0.001);
        assert!(snow.cap_packets.iter().all(|p| p.path.is_none()));
    }

    #[test]
    fn v4_capacity_accepts_only_available_exposed_mass() {
        let cfg = Config::default();
        let mut snow = Snow::new(1280.0, 720.0, &cfg, 88);
        snow.set_scene(&scene(200.0), &cfg);
        let cap = snow.caps.get_mut(&7).unwrap();
        for i in 0..cap.heights.len() { cap.heights[i] = cap.limit(i, cfg.max_snow_height); }
        cap.heights[50] -= 1.25;
        cap.heights[51] -= 2.0;
        cap.hidden[51] = true;
        let before = cap_mass(&snow);
        let accepted = deposit_packet(&mut snow.caps, 7, 50, 25.0, cfg.max_snow_height, 1280.0, 720.0);
        assert!((accepted - 1.25).abs() < 0.001);
        assert!((cap_mass(&snow)-before-accepted).abs() < 0.01);
        assert!((snow.caps[&7].heights[51] - (snow.caps[&7].limit(51,cfg.max_snow_height)-2.0)).abs() < 0.001);
        assert_eq!(deposit_packet(&mut snow.caps, 7, 50, 25.0-accepted, cfg.max_snow_height, 1280.0, 720.0), 0.0);
    }

    #[test]
    fn v4_moved_or_closed_source_never_receives_phantom_refund() {
        let cfg = Config { holiday_fireworks: false, ..Config::default() };
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 86);
        let mut setup = scene(450.0);
        setup.windows[0].rect.y = 480.0;
        snow.set_scene(&setup, &cfg);
        snow.caps.get_mut(&7).unwrap().heights[50..120].fill(5.0);
        let total = cap_mass(&snow);
        assert!(snow.start_holiday(&cfg));
        assert_eq!(cap_mass(&snow), total);
        for _ in 0..240 { snow.step(1.0/60.0, &cfg); }
        assert!(cap_mass(&snow) < 0.001);
        setup.windows[0].rect.x += 200.0;
        snow.set_scene(&setup, &cfg);
        snow.cancel_holiday();
        assert_eq!(cap_mass(&snow), 0.0);
        assert!((packet_mass(&snow)-total).abs() < 0.01);
        assert!(snow.cap_packets.iter().all(|p| p.path.is_none()));
    }

    #[test]
    fn holiday_guides_same_flakes_and_releases_them() {
        let cfg = Config::default();
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 17);
        let mut other = Snow::new(800.0, 600.0, &cfg, 31);
        let other_initial = (other.flakes[0].x, other.flakes[0].y);
        // Include partial sprites at both boundaries, and two truly offscreen
        // flakes that must not respawn while the whole field is in the effect.
        snow.flakes[0].y = -20.0;
        snow.flakes[1].y = 1100.0;
        snow.flakes[2].y = -0.5;
        snow.flakes[3].y = 1080.5;
        let initial_positions = snow.flakes.iter().map(|f| (f.x, f.y)).collect::<Vec<_>>();
        let visible: Vec<usize> = snow.flakes.iter().enumerate()
            .filter_map(|(i, f)| visible_flake(f, 1920.0, 1080.0).then_some(i)).collect();
        let properties = |s: &Snow| s.flakes.iter().map(|f| (f.speed, f.radius, f.alpha, f.phase, f.freq)).collect::<Vec<_>>();
        let identity = properties(&snow);
        assert!(snow.start_holiday(&cfg));
        assert!(!snow.start_holiday(&cfg));
        let chosen: Vec<usize> = snow.holiday.as_ref().unwrap().targets.iter().enumerate()
            .filter_map(|(i, t)| t.map(|target| {
                assert!(target.lead.1 <= target.from.1);
                if target.from.1 > 1.0 { assert!(target.lead.1 < target.from.1); }
                i
            })).collect();
        assert_eq!(chosen, visible);
        assert_eq!(chosen.len(), cfg.flake_count - 2);
        let mut sprites = Vec::new();
        let mut saw_sparks = false;
        for _ in 0..(60 * 13) {
            snow.step(1.0 / 60.0, &cfg);
            other.step(1.0 / 60.0, &cfg);
            snow.sprites(&mut sprites);
            assert!(sprites.len() >= cfg.flake_count && sprites.len() <= cfg.flake_count + 100);
            assert!(sprites.iter().all(|s| s.x.is_finite() && s.y.is_finite() && s.alpha.is_finite()));
            if sprites.len() > cfg.flake_count {
                saw_sparks = true;
                assert!(sprites[cfg.flake_count..].iter().all(|s| s.alpha <= 0.75));
            }
            let Some(holiday) = &snow.holiday else {
                break;
            };
            assert_eq!((snow.flakes[0].x, snow.flakes[0].y), initial_positions[0]);
            assert_eq!((snow.flakes[1].x, snow.flakes[1].y), initial_positions[1]);
            if (4.1..8.1).contains(&holiday.elapsed) {
                for (flake, target) in snow.flakes.iter().zip(&holiday.targets) {
                    if let Some(target) = target {
                        assert!((flake.x - target.to.0).abs() <= 16.0);
                        assert!((flake.y - target.to.1).abs() <= 16.0);
                    }
                }
            }
        }
        assert!(snow.holiday.is_none());
        assert!(saw_sparks);
        let after = properties(&snow);
        assert_eq!(after, identity);
        assert!(other.holiday.is_none());
        assert_ne!((other.flakes[0].x, other.flakes[0].y), other_initial);
        snow.sprites(&mut sprites);
        assert_eq!(sprites.len(), cfg.flake_count);
        let before = sprites.clone();
        snow.step(1.0 / 60.0, &cfg);
        snow.sprites(&mut sprites);
        assert_ne!(sprites, before);
    }

    #[test]
    fn holiday_respects_disable_sparsity_and_bounded_budget() {
        for count in [0, HOLIDAY_MIN_FLAKES - 1] {
            let cfg = Config { flake_count: count, ..Config::default() };
            let mut snow = Snow::new(800.0, 600.0, &cfg, 7);
            assert!(!snow.start_holiday(&cfg));
        }
        let cfg = Config { holiday_2027: false, ..Config::default() };
        let mut snow = Snow::new(800.0, 600.0, &cfg, 8);
        assert!(!snow.start_holiday(&cfg));
        let small = Config { flake_count: 95, ..Config::default() };
        let mut snow = Snow::new(800.0, 600.0, &small, 10);
        assert!(snow.start_holiday(&small));
        assert_eq!(snow.holiday.as_ref().unwrap().targets.iter().flatten().count(), 95);
        let cfg = Config { flake_count: 5000, ..Config::default() };
        let mut snow = Snow::new(800.0, 600.0, &cfg, 9);
        assert!(snow.start_holiday(&cfg));
        assert_eq!(snow.holiday.as_ref().unwrap().targets.iter().flatten().count(), 5000);
        let mut sprites = Vec::new();
        for _ in 0..(60 * 13) {
            snow.step(1.0 / 60.0, &cfg);
            snow.sprites(&mut sprites);
            assert!(sprites.len() <= cfg.flake_count + 100);
            if let Some(holiday) = &snow.holiday {
                if (4.2..7.9).contains(&holiday.elapsed) {
                    let reduced = sprites[..cfg.flake_count].iter().zip(&snow.flakes)
                        .filter(|(s, f)| s.radius < f.radius && s.alpha < f.alpha).count();
                    assert_eq!(reduced, cfg.flake_count);
                }
            } else {
                break;
            }
        }
        assert!(snow.holiday.is_none());
    }

    #[test]
    fn holiday_cancellation_preserves_caps_and_disabled_fireworks_are_absent() {
        let cfg = Config { holiday_fireworks: false, ..Config::default() };
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 11);
        snow.set_scene(&scene(100.0), &cfg);
        snow.caps.get_mut(&7).unwrap().heights[50] = 9.0;
        assert!(snow.start_holiday(&cfg));
        for _ in 0..330 {
            snow.step(1.0 / 60.0, &cfg);
        }
        let mut before = Vec::new();
        snow.sprites(&mut before);
        assert_eq!(before.len(), cfg.flake_count + snow.cap_packets.len()); // No sparkle sprites.
        assert!(snow.caps[&7].heights[50] < 0.0001);
        snow.step(f32::NAN, &cfg);
        snow.set_scene(&Scene { fullscreen: true, ..scene(100.0) }, &cfg);
        assert!(snow.holiday.is_none());
        let mut after = Vec::new();
        snow.sprites(&mut after);
        assert!(after.iter().zip(before).all(|(a, b)| a.x == b.x && a.y == b.y));
        assert!(after.iter().zip(&snow.flakes).all(|(s, f)| s.radius == f.radius && s.alpha == f.alpha));
        assert!((snow.caps[&7].heights[50] - 9.0).abs() < 0.001);
        assert!(snow.cap_packets.is_empty());
    }

    #[test]
    fn holiday_phase_boundaries_are_continuous_without_jumps() {
        let cfg = Config::default();
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 13);
        assert!(snow.start_holiday(&cfg));
        let holiday = snow.holiday.as_mut().unwrap();
        let (i, target) = holiday.targets.iter().enumerate().find_map(|(i, v)| v.map(|p| (i, p))).unwrap();
        let flake = &snow.flakes[i];
        for t in [HOLIDAY_LEAD, HOLIDAY_LEAD + target.delay, HOLIDAY_FORMED, HOLIDAY_RELEASE, HOLIDAY_RELEASE + target.release_delay] {
            holiday.elapsed = t - 0.0001;
            let before = holiday.point_at(flake, target, 1920.0, 1080.0);
            holiday.elapsed = t + 0.0001;
            let after = holiday.point_at(flake, target, 1920.0, 1080.0);
            assert!((after.0 - before.0).hypot(after.1 - before.1) < 0.05,
                    "phase boundary {t}: {before:?} -> {after:?}");
        }
    }

    #[test]
    fn only_real_nearby_window_motion_can_ripple_and_it_recovers() {
        let cfg = Config { holiday_fireworks: false, ..Config::default() };
        let mut snow = Snow::new(1920.0, 1080.0, &cfg, 18);
        snow.set_scene(&scene(100.0), &cfg);
        assert!(snow.start_holiday(&cfg));
        snow.holiday.as_mut().unwrap().elapsed = 5.0;
        // Real visible tile moving near the lower-right portion of the glyphs.
        snow.set_scene(&scene(180.0), &cfg);
        let holiday = snow.holiday.as_mut().unwrap();
        assert_eq!(holiday.ripples.len(), 1);
        let path = holiday.targets.iter().flatten().copied().min_by(|a,b| {
            let c = holiday.ripples[0].center;
            (a.to.0-c.0).hypot(a.to.1-c.1).total_cmp(&(b.to.0-c.0).hypot(b.to.1-c.1))
        }).unwrap();
        let moved = holiday.hold_position(path, 5.22);
        let recovered = holiday.hold_position(path, 6.10);
        let ripples = std::mem::take(&mut holiday.ripples);
        let still = holiday.hold_position(path, 5.22);
        let no_ripple_late = holiday.hold_position(path, 6.10);
        holiday.ripples = ripples;
        let displacement = (moved.0-still.0).hypot(moved.1-still.1);
        assert!(displacement > 0.1 && displacement <= 14.1, "{displacement}");
        assert_eq!(recovered, no_ripple_late);
        let far = Rect { x: 20.0, y: 800.0, w: 200.0, h: 100.0 };
        holiday.elapsed = 5.4;
        holiday.register_window_motion(far, Rect { x: 240.0, ..far });
        assert_eq!(holiday.ripples.len(), 1);
        let off = Config { holiday_interaction: false, ..cfg.clone() };
        let mut disabled = Snow::new(1920.0, 1080.0, &off, 19);
        disabled.set_scene(&scene(100.0), &off);
        assert!(disabled.start_holiday(&off));
        disabled.holiday.as_mut().unwrap().elapsed = 5.0;
        disabled.set_scene(&scene(180.0), &off);
        assert!(disabled.holiday.as_ref().unwrap().ripples.is_empty());
    }
}
