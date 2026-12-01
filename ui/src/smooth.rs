//! Small inertial-scroll helper for the GPUI shell.
//!
//! GPUI's native scroll container applies a wheel delta on the next paint. That
//! is precise but snaps, which is especially noticeable in the long theme
//! editor. This helper keeps the native offset (so clamping and clipping stay
//! correct) and adds a short, decaying visual offset after each wheel event.
//! The result is a smooth stop without reimplementing the scroll container.

use std::time::{Duration, Instant};

use gpui::{px, Pixels, ScrollHandle};

const SETTLE: Duration = Duration::from_millis(120);

pub struct SmoothScroll {
    handle: ScrollHandle,
    before: f32,
    from: f32,
    started: Option<Instant>,
    seq: u64,
    animating: bool,
}

impl Default for SmoothScroll {
    fn default() -> Self {
        Self::new()
    }
}

impl SmoothScroll {
    pub fn new() -> Self {
        Self {
            handle: ScrollHandle::new(),
            before: 0.0,
            from: 0.0,
            started: None,
            seq: 0,
            animating: false,
        }
    }

    pub fn handle(&self) -> &ScrollHandle {
        &self.handle
    }

    /// Called before the native scroll listener applies the wheel delta.
    pub fn begin(&mut self) -> (u64, f32) {
        let before = f32::from(self.handle.offset().y);
        self.before = before;
        self.seq = self.seq.wrapping_add(1);
        (self.seq, before)
    }

    /// Called next tick, after the native offset has moved. The visual offset
    /// starts at the old position and decays to zero, so the content appears
    /// to glide from the old position to the new one.
    pub fn finish(&mut self, seq: u64, now: Instant) -> bool {
        if seq != self.seq {
            return false;
        }
        let after = f32::from(self.handle.offset().y);
        let current = self.visual_at(now);
        self.from = current + (self.before - after);
        if self.from.abs() < 0.01 {
            self.from = 0.0;
            self.started = None;
            self.animating = false;
            return false;
        }
        self.started = Some(now);
        self.animating = true;
        true
    }

    pub fn visual(&self) -> Pixels {
        px(self.visual_at(Instant::now()))
    }

    fn visual_at(&self, now: Instant) -> f32 {
        let Some(started) = self.started else {
            return 0.0;
        };
        let elapsed = now.saturating_duration_since(started).as_secs_f32();
        let duration = SETTLE.as_secs_f32();
        if elapsed >= duration {
            return 0.0;
        }
        let t = (elapsed / duration).clamp(0.0, 1.0);
        let eased = 1.0 - (1.0 - t).powi(3);
        self.from * (1.0 - eased)
    }

    /// Returns true while a frame is still needed.
    pub fn tick(&mut self, now: Instant) -> bool {
        if !self.animating {
            return false;
        }
        let elapsed = self
            .started
            .map(|started| now.saturating_duration_since(started))
            .unwrap_or(SETTLE);
        if elapsed >= SETTLE {
            self.started = None;
            self.animating = false;
            false
        } else {
            true
        }
    }
}
