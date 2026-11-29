//! Application shell: window chrome, top navigation, boot splash, page router.

use std::time::{Duration, Instant};

use gpui::{
    canvas, div, point, prelude::*, px, relative, rgba, rgb, size, Animation, AnimationExt as _,
    AnyElement, AnyWindowHandle, App, Bounds, Context, FocusHandle, Focusable,
    FontWeight, InteractiveElement, IntoElement, Path, PathBuilder, Pixels, Render, SharedString,
    StatefulInteractiveElement, Window, WindowBackgroundAppearance, WindowBounds,
    WindowControlArea, WindowKind, WindowOptions,
};

use crate::model::{Preset, Settings, Status};
use crate::{background, theme, widgets};

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Tab {
    Home,
    Stream,
    Video,
    Audio,
    Pad,
    Upscaling,
    FrameGen,
    Neural,
    Overlay,
    Advanced,
    SettingsAppearance,
    SettingsPairing,
    SettingsUpdates,
    SettingsSystem,
    SettingsDiagnostics,
    SettingsAbout,
}

impl Tab {
    /// Top-level header entries. The video pages live under Video; Advanced is
    /// its own header entry so settings are one click away.
    pub const ALL: [Tab; 7] = [
        Tab::Home,
        Tab::Stream,
        Tab::Video,
        Tab::Audio,
        Tab::Pad,
        Tab::Overlay,
        Tab::Advanced,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Tab::Home => "Home",
            Tab::Stream => "Stream",
            Tab::Video => "Video",
            Tab::Audio => "Audio",
            Tab::Pad => "Controller",
            Tab::Upscaling => "Upscaling",
            Tab::FrameGen => "Frame Gen",
            Tab::Neural => "Neural",
            Tab::Overlay => "Overlay",
            Tab::Advanced => "Settings",
            Tab::SettingsAppearance => "Appearance",
            Tab::SettingsPairing => "Pairing",
            Tab::SettingsUpdates => "Updates",
            Tab::SettingsSystem => "System",
            Tab::SettingsDiagnostics => "Diagnostics",
            Tab::SettingsAbout => "About",
        }
    }

    pub fn top_level(self) -> Tab {
        match self {
            Tab::Upscaling | Tab::FrameGen | Tab::Neural => Tab::Video,
            Tab::SettingsAppearance
            | Tab::SettingsPairing
            | Tab::SettingsUpdates
            | Tab::SettingsSystem
            | Tab::SettingsDiagnostics
            | Tab::SettingsAbout => Tab::Advanced,
            other => other,
        }
    }

    pub fn settings_tab(index: usize) -> Tab {
        match index {
            1 => Tab::SettingsPairing,
            2 => Tab::SettingsUpdates,
            3 => Tab::SettingsSystem,
            4 => Tab::SettingsDiagnostics,
            5 => Tab::SettingsAbout,
            _ => Tab::SettingsAppearance,
        }
    }

    pub fn settings_index(self) -> Option<usize> {
        match self {
            Tab::SettingsAppearance => Some(0),
            Tab::SettingsPairing => Some(1),
            Tab::SettingsUpdates => Some(2),
            Tab::SettingsSystem => Some(3),
            Tab::SettingsDiagnostics => Some(4),
            Tab::SettingsAbout => Some(5),
            _ => None,
        }
    }

    pub fn sub_pages(self) -> &'static [(Tab, &'static str)] {
        match self {
            Tab::Video => &[
                (Tab::Video, "Output"),
                (Tab::Upscaling, "Upscaling"),
                (Tab::FrameGen, "Frame Gen"),
                (Tab::Neural, "Neural"),
            ],
            Tab::Advanced => &[
                (Tab::SettingsAppearance, "Appearance"),
                (Tab::SettingsPairing, "Pairing"),
                (Tab::SettingsUpdates, "Updates"),
                (Tab::SettingsSystem, "System"),
                (Tab::SettingsDiagnostics, "Diagnostics"),
                (Tab::SettingsAbout, "About"),
            ],
            _ => &[],
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum SetupField {
    Pin,
    Psn,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum PickerKind {
    Audio,
    Monitor,
    Gpu,
}/// Segoe MDL2 Assets glyphs for the dock. Kept in one place so the dock and
/// the control center can share them later.
fn dock_icon(tab: Tab) -> &'static str {
    match tab {
        Tab::Home => "\u{E80F}",
        Tab::Stream => "\u{E768}",
        Tab::Video => "\u{E7F4}",
        Tab::Audio => "\u{E767}",
        Tab::Pad => "\u{E7FC}",
        Tab::Overlay => "\u{E8B9}",
        Tab::Advanced => "\u{E713}",
        _ => "\u{E8B9}",
    }
}

// Bottom island geometry, scaled from the reference so it has the same visual
// weight on a 1340 px window as the source image does at 2000 px.
const ISLAND_SCALE: f32 = 1.1;
const fn is(v: f32) -> f32 {
    v * ISLAND_SCALE
}
const DOCK_ITEM_W: f32 = 77.0 * ISLAND_SCALE;
const DOCK_ITEM_H: f32 = 56.0 * ISLAND_SCALE;
const DOCK_GAP: f32 = 0.0;
const DOCK_PAD: f32 = 17.5 * ISLAND_SCALE;
const DOCK_W: f32 = 574.0 * ISLAND_SCALE;
const DOCK_H: f32 = 66.0 * ISLAND_SCALE;
const DOCK_RADIUS: f32 = 19.0 * ISLAND_SCALE;
/// Symmetric vertical padding: the dock row is centred, not bottom-heavy.
const DOCK_VPAD: f32 = (DOCK_H - DOCK_ITEM_H) * 0.5;

const SUB_ITEM_W: f32 = 86.0 * ISLAND_SCALE;
const SUB_ITEM_H: f32 = 22.0 * ISLAND_SCALE;
/// Slightly less than a full capsule, as requested.
const SUB_PILL_RADIUS: f32 = SUB_ITEM_H * 0.42;
const SUB_GAP: f32 = 4.0 * ISLAND_SCALE;
const SUB_PAD: f32 = 6.0 * ISLAND_SCALE;
/// The highlight pill is inset inside its slot, like the reference.
const SUB_PILL_INSET: f32 = 1.0 * ISLAND_SCALE;
const SUB_VIS_H: f32 = 28.0 * ISLAND_SCALE;
/// The top lip flares out by this much per side while it turns down. The
/// reference is a bell: even the top corner widens the silhouette.
const SUB_LIP: f32 = 24.0 * ISLAND_SCALE;
/// Additional flare of the lower side between the lip and the dock.
const SUB_SIDE_FLARE: f32 = 22.0 * ISLAND_SCALE;
/// The tabs sit high in the glass, leaving a tall empty lip below them before
/// the dock. This is the reference's most distinctive vertical rhythm.
const SUB_ITEM_TOP: f32 = 3.0 * ISLAND_SCALE;
/// How far the sub-nav slab reaches down into the dock. It hides the seam and
/// gives the shoulder curves something to grow from.
const ISLAND_OVERLAP: f32 = 12.0 * ISLAND_SCALE;
const ISLAND_H: f32 = DOCK_H + SUB_VIS_H;
/// Padding around the island so the outer glow is not clipped by the canvas.
const ISLAND_GLOW: f32 = 64.0 * ISLAND_SCALE;

#[derive(Clone, Copy)]
struct SubnavGeom {
    width: f32,
    center: f32,
    height: f32,
}

impl SubnavGeom {
    fn lerp(self, to: Self, t: f32) -> Self {
        Self {
            width: self.width + (to.width - self.width) * t,
            center: self.center + (to.center - self.center) * t,
            height: self.height + (to.height - self.height) * t,
        }
    }

    fn open(self) -> f32 {
        ((self.height - ISLAND_OVERLAP) / SUB_VIS_H).clamp(0.0, 1.0)
    }

    /// Keep the slab inside the straight part of the dock top edge. Without
    /// this, a bar collapsing into a corner slot would spill over the dock's
    /// rounded corner.
    fn clamped(self) -> Self {
        let margin = DOCK_RADIUS + 6.0;
        let width = self.width.clamp(0.0, DOCK_W - margin * 2.0);
        let half = width * 0.5;
        Self {
            width,
            center: self.center.clamp(margin + half, DOCK_W - margin - half),
            height: self.height,
        }
    }
}

struct SubnavAnim {
    start: Instant,
    from: SubnavGeom,
    to: SubnavGeom,
    duration: Duration,
}

fn dock_slot_center(tab: Tab) -> f32 {
    let index = Tab::ALL
        .iter()
        .position(|candidate| *candidate == tab)
        .unwrap_or(3) as f32;
    DOCK_PAD + index * (DOCK_ITEM_W + DOCK_GAP) + DOCK_ITEM_W * 0.5
}

fn subnav_item_w(count: usize) -> f32 {
    if count >= 5 {
        is(72.0)
    } else {
        SUB_ITEM_W
    }
}

fn subnav_width(count: usize) -> f32 {
    if count == 0 {
        0.0
    } else {
        SUB_PAD * 2.0
            + count as f32 * subnav_item_w(count)
            + (count as f32 - 1.0) * SUB_GAP
    }
}

fn sub_index(tab: Tab) -> Option<usize> {
    tab.top_level()
        .sub_pages()
        .iter()
        .position(|(candidate, _)| *candidate == tab)
}

fn island_point(ox: Pixels, oy: Pixels, x: f32, y: f32) -> gpui::Point<Pixels> {
    point(ox + px(x), oy + px(y))
}

fn add_round_rect(
    pb: &mut PathBuilder,
    ox: Pixels,
    oy: Pixels,
    x: f32,
    y: f32,
    w: f32,
    h: f32,
    radius: f32,
) {
    const K: f32 = 0.552_284_8;
    let r = radius.min(w * 0.5).min(h * 0.5).max(0.0);
    let x1 = x + w;
    let y1 = y + h;
    pb.move_to(island_point(ox, oy, x + r, y));
    pb.line_to(island_point(ox, oy, x1 - r, y));
    pb.cubic_bezier_to(
        island_point(ox, oy, x1, y + r),
        island_point(ox, oy, x1 - r + K * r, y),
        island_point(ox, oy, x1, y + r - K * r),
    );
    pb.line_to(island_point(ox, oy, x1, y1 - r));
    pb.cubic_bezier_to(
        island_point(ox, oy, x1 - r, y1),
        island_point(ox, oy, x1, y1 - r + K * r),
        island_point(ox, oy, x1 - r + K * r, y1),
    );
    pb.line_to(island_point(ox, oy, x + r, y1));
    pb.cubic_bezier_to(
        island_point(ox, oy, x, y1 - r),
        island_point(ox, oy, x + r - K * r, y1),
        island_point(ox, oy, x, y1 - r + K * r),
    );
    pb.line_to(island_point(ox, oy, x, y + r));
    pb.cubic_bezier_to(
        island_point(ox, oy, x + r, y),
        island_point(ox, oy, x, y + r - K * r),
        island_point(ox, oy, x + r - K * r, y),
    );
    pb.close();
}

/// One continuous outline: sub-nav slab on top, dock on the bottom, joined by
/// concave "shoulders" that flare into the dock's top edge. This is what gives
/// the reference its single floating-island silhouette.
fn island_outline(pb: &mut PathBuilder, ox: Pixels, oy: Pixels, geom: SubnavGeom) {
    const K: f32 = 0.552_284_8;
    let g = geom.clamped();
    let dock_top = ISLAND_H - DOCK_H;
    // Half-pixel inset keeps the 1 px bottom stroke on a single pixel row;
    // on the integer edge it rasterises across two rows and looks thicker
    // than the sides.
    let dock_bottom = ISLAND_H - 0.5;
    let visible = (g.height - ISLAND_OVERLAP).clamp(0.0, SUB_VIS_H);
    if visible < 0.75 || g.width < 2.0 {
        add_round_rect(
            pb,
            ox,
            oy,
            0.0,
            dock_top,
            DOCK_W,
            DOCK_H,
            DOCK_RADIUS,
        );
        return;
    }

    let top = dock_top - visible;
    let ratio = (visible / SUB_VIS_H).clamp(0.0, 1.0);
    let mut flare = (SUB_LIP + SUB_SIDE_FLARE) * ratio;
    // Let a wide sub-nav (Settings has six tabs) meet the dock's rounded top
    // corners instead of stopping short and leaving a horizontal shelf that
    // reads as a square shoulder on one side.
    let max_bottom = DOCK_W - DOCK_RADIUS * 2.0;
    if g.width + flare * 2.0 > max_bottom {
        flare = ((max_bottom - g.width) * 0.5).max(0.0);
    }

    let sx0_top = g.center - g.width * 0.5;
    let sx1_top = g.center + g.width * 0.5;
    let sx0_bottom = sx0_top - flare;
    let sx1_bottom = sx1_top + flare;
    let r = DOCK_RADIUS;

    // The side is one long S-curve with a horizontal tangent at the top edge
    // and at the dock top. It never becomes vertical, so there is no 90-degree
    // waist, and the flare is spread over the full height instead of being a
    // corner at one end.
    pb.move_to(island_point(ox, oy, sx0_top, top));
    pb.line_to(island_point(ox, oy, sx1_top, top));
    pb.cubic_bezier_to(
        island_point(ox, oy, sx1_bottom, dock_top),
        island_point(ox, oy, sx1_top + flare * 0.5, top),
        island_point(ox, oy, sx1_bottom - flare * 0.5, dock_top),
    );

    pb.line_to(island_point(ox, oy, DOCK_W - r, dock_top));
    pb.cubic_bezier_to(
        island_point(ox, oy, DOCK_W, dock_top + r),
        island_point(ox, oy, DOCK_W - r + K * r, dock_top),
        island_point(ox, oy, DOCK_W, dock_top + r - K * r),
    );
    pb.line_to(island_point(ox, oy, DOCK_W, dock_bottom - r));
    pb.cubic_bezier_to(
        island_point(ox, oy, DOCK_W - r, dock_bottom),
        island_point(ox, oy, DOCK_W, dock_bottom - r + K * r),
        island_point(ox, oy, DOCK_W - r + K * r, dock_bottom),
    );
    pb.line_to(island_point(ox, oy, r, dock_bottom));
    pb.cubic_bezier_to(
        island_point(ox, oy, 0.0, dock_bottom - r),
        island_point(ox, oy, r - K * r, dock_bottom),
        island_point(ox, oy, 0.0, dock_bottom - r + K * r),
    );
    pb.line_to(island_point(ox, oy, 0.0, dock_top + r));
    pb.cubic_bezier_to(
        island_point(ox, oy, r, dock_top),
        island_point(ox, oy, 0.0, dock_top + r - K * r),
        island_point(ox, oy, r - K * r, dock_top),
    );

    pb.line_to(island_point(ox, oy, sx0_bottom, dock_top));
    pb.cubic_bezier_to(
        island_point(ox, oy, sx0_top, top),
        island_point(ox, oy, sx0_bottom + flare * 0.5, dock_top),
        island_point(ox, oy, sx0_top - flare * 0.5, top),
    );
    pb.close();
}

fn build_island_path(
    geom: SubnavGeom,
    ox: Pixels,
    oy: Pixels,
    stroke: Option<f32>,
) -> Option<Path<Pixels>> {
    let mut pb = match stroke {
        Some(width) => PathBuilder::stroke(px(width)),
        None => PathBuilder::fill(),
    };
    island_outline(&mut pb, ox, oy, geom);
    pb.build().ok()
}

fn mix_rgb(a: u32, b: u32, t: f32) -> u32 {
    let t = t.clamp(0.0, 1.0);
    let channel = |shift: u32| {
        let ca = ((a >> shift) & 0xFF) as f32;
        let cb = ((b >> shift) & 0xFF) as f32;
        ((ca + (cb - ca) * t) as u32) << shift
    };
    channel(16) | channel(8) | channel(0)
}

fn draw_island(window: &mut Window, bounds: Bounds<Pixels>, geom: SubnavGeom) {
    let g = geom.clamped();
    let ox = bounds.origin.x + px(ISLAND_GLOW);
    let oy = bounds.origin.y + px(ISLAND_GLOW);

    // The same dark card surface as the shell's stat tiles: a near-opaque
    // theme-tinted slab, a hairline neutral border and no glow.
    let accent = theme::accent_u32();
    let fill_top = mix_rgb(0x1A1A22, accent, 0.08);
    let fill_bottom = mix_rgb(0x0C0C12, accent, 0.06);
    if let Some(path) = build_island_path(g, ox, oy, None) {
        window.paint_path(
            path,
            gpui::linear_gradient(
                180.0,
                gpui::linear_color_stop(rgba((fill_top << 8) | 0xF0), 0.0),
                gpui::linear_color_stop(rgba((fill_bottom << 8) | 0xF8), 1.0),
            ),
        );
    }

    if let Some(path) = build_island_path(g, ox, oy, Some(is(1.0))) {
        window.paint_path(path, rgba(0xFFFFFF18));
    }
}

/// The updater drops `update-failed.txt` next to the app when it cannot apply a
/// patch. Read it once so the user sees why the update bounced.
fn take_update_failure() -> Option<String> {
    let exe = std::env::current_exe().ok()?;
    let path = exe.parent()?.join("update-failed.txt");
    let text = std::fs::read_to_string(&path).ok()?;
    let _ = std::fs::remove_file(&path);
    let line = text.lines().next().unwrap_or("").trim().to_string();
    if line.is_empty() {
        None
    } else {
        Some(format!(
            "Update failed: {line}. If it happens again, download the full zip from Releases  (details in %TEMP%\\veyla-update.log)"
        ))
    }
}

pub struct Root {
    pub(crate) settings: Settings,
    pub(crate) tab: Tab,
    pub(crate) advanced: bool,
    pub(crate) booting: bool,
    pub(crate) focus: FocusHandle,
    pub(crate) editing: Option<&'static str>,
    pub(crate) status: Status,
    /// Result of the Windows power-policy check shown on Home. Refreshed after
    /// Optimize/Revert; the values are cheap to read but do not change by
    /// themselves during a session.
    pub(crate) system_health: crate::system::Health,
    pub(crate) toast: Option<(SharedString, bool)>,
    pub(crate) engine: Option<crate::bridge::Engine>,
    pub(crate) last_rev: u64,
    pub(crate) engine_online: bool,
    pub(crate) shell_minimized: bool,
    pub(crate) picker: Option<PickerKind>,
    pub(crate) devices_rev: u64,
    pub(crate) profiles_rev: u64,
    pub(crate) devices_tick: u8,
    pub(crate) settings_mtime: Option<std::time::SystemTime>,
    pub(crate) num_edit: Option<&'static str>,
    pub(crate) num_text: String,
    pub(crate) num_fresh: bool,
    pub(crate) overlay_tab: usize,
    pub(crate) pending_optimize: bool,
    pub(crate) optimize_ticks: u8,
    pub(crate) overlay_handle: Option<AnyWindowHandle>,
    pub(crate) settings_rev: u64,
    /// Pending "Delete" confirmation for a saved profile: (profile id, when
    /// it was armed). A second click within a few seconds deletes.
    /// Previous top-level tab index, so the dock pill can slide from where it
    /// was to where it is going.
    pub(crate) dock_from: usize,
    /// Current size of the merged sub-nav/dock island, and the tween that is
    /// moving it. The geometry is kept live so a fast second click can reverse
    /// the animation from wherever it currently is instead of snapping.
    subnav_geom: SubnavGeom,
    subnav_anim: Option<SubnavAnim>,
    /// Which top-level page owns the visible sub-nav. It stays on the old page
    /// while the bar shrinks away, so the labels remain visible.
    subnav_owner: Tab,
    subnav_selected: usize,
    sub_pill_from: f32,
    /// Sub-page inside Settings.
    pub(crate) settings_page: usize,
    /// First-run console setup: PIN and PSN redirect text fields.
    pub(crate) pin_text: String,
    pub(crate) psn_redirect: String,
    pub(crate) setup_field: Option<SetupField>,
    pub(crate) consoles_rev: u64,
    /// Ticks between always-on-top sweeps.
    topmost_ticks: u8,
    /// Message from a failed self-update, read once at startup.
    pub(crate) update_failure: Option<String>,
    /// Pending "Delete" confirmation for a saved profile: (profile id, when
    /// it was armed). A second click within a few seconds deletes.
    pub(crate) confirm_profile: Option<(String, std::time::Instant)>,
    /// After a delete, ignore further delete clicks for a moment. A stalled
    /// event loop can deliver a burst of queued clicks to whatever row has
    /// moved under the pointer; this keeps one gesture to one profile.
    pub(crate) profile_delete_cooldown: Option<std::time::Instant>,
    applied_rev: u64,
    apply_ticks: u8,
    focus_initialized: bool,
    boot_timer_started: bool,
    start_min_done: bool,
}

pub(crate) fn log_panic(message: &str) {
    crate::model::log_line(&format!("PANIC: {message}"));
}

impl Drop for Root {
    fn drop(&mut self) {
        // Normal close path. A hard kill cannot run this; `recover_previous`
        // restores the backup on the next launch instead.
        crate::system::revert_if_active();
    }
}

impl Root {
    /// Mirrors `kMaxProfiles` in `src/next/shell/next_app.cpp`. The engine is
    /// the hard limit; this one only lets the UI explain it up front.
    pub(crate) const PROFILE_LIMIT: usize = 12;

    pub fn new(cx: &mut Context<Self>) -> Self {
        crate::model::log_line(&format!(
            "root new autoconnect={}",
            std::env::var("BRP_UI_AUTOCONNECT").is_ok()
        ));
        // Never write on load: a parse failure must not replace the user file.
        let settings = Settings::load();
        let booting = settings.b("ui.boot_animation", true)
            && !settings.b("ui.reduce_motion", false);
        crate::model::log_line(&format!("root booting={booting}"));
        // Advanced settings are always visible: the Basic/Advanced switch was
        // removed, and every page shows its expert rows by default.
        let advanced = true;
        let focus = cx.focus_handle();


        // Engine status poll: the bridge reader thread updates a shared
        // snapshot; the UI picks it up here at ~8 Hz.
        cx.spawn(async move |this, cx| {
            loop {
                cx.background_executor()
                    .timer(Duration::from_millis(120))
                    .await;
                let result = this.update(cx, |this, cx| {
                    // Slider drags only touch memory; write the file at the poll
                    // rate so a drag does not produce one write per pixel.
                    if this.settings.dirty && this.num_edit.is_none() {
                        let _ = this.settings.save();
                    }
                    let Some(engine) = this.engine.as_ref() else {
                        return;
                    };
                    let (rev, status, online, devices_rev, profiles_rev, consoles_rev, psn_url, events) = {
                        let mut state = match engine.shared.lock() {
                            Ok(state) => state,
                            Err(_) => return,
                        };
                        (
                            state.rev,
                            state.status.clone(),
                            state.online,
                            state.devices_rev,
                            state.profiles_rev,
                            state.consoles_rev,
                            state.psn_url.take(),
                            std::mem::take(&mut state.events),
                        )
                    };
                    if let Some(handle) = this.overlay_handle {
                        if handle.update(cx, |_, _, _| {}).is_err() {
                            this.overlay_handle = None;
                            this.send("overlay_close");
                        }
                    }
                    for event in events {
                        if event == "overlay-toggle" {
                            this.toggle_overlay(cx);
                        }
                    }
                    // Debounced auto-apply: a settings change reaches the
                    // engine about 350 ms after the last edit.
                    if this.engine_online && this.settings_rev != this.applied_rev {
                        if this.apply_ticks == 0 {
                            this.apply_ticks = 3;
                        } else {
                            this.apply_ticks -= 1;
                            if this.apply_ticks == 0 {
                                this.applied_rev = this.settings_rev;
                                let _ = this.settings.save();
                                crate::bridge::sync_dlssg_preset(
                                    this.settings.i("ai.dlssg_preset", 0),
                                );
                                this.send("apply");
                            }
                        }
                    } else {
                        this.apply_ticks = 0;
                        this.applied_rev = this.settings_rev;
                    }
                    if this.picker.is_some() {
                        this.devices_tick += 1;
                        if this.devices_tick >= 16 {
                            this.devices_tick = 0;
                            this.send("devices");
                        }
                    } else {
                        this.devices_tick = 0;
                    }
                    let came_online = online && !this.engine_online;
                    let devices_changed = devices_rev != this.devices_rev;
                    this.devices_rev = devices_rev;
                    let profiles_changed = profiles_rev != this.profiles_rev;
                    this.profiles_rev = profiles_rev;
                    // A launcher must never cover other applications. Something
                    // in the presentation path can set WS_EX_TOPMOST; sweep it
                    // about once a second so it cannot stick.
                    this.topmost_ticks = this.topmost_ticks.wrapping_add(1);
                    if this.topmost_ticks >= 8 {
                        this.topmost_ticks = 0;
                        crate::overlay::clear_topmost("Veyla");
                    }
                    if consoles_rev != this.consoles_rev {
                        this.consoles_rev = consoles_rev;
                        cx.notify();
                    }
                    if let Some(url) = psn_url {
                        let _ = std::process::Command::new("rundll32")
                            .args(["url.dll,FileProtocolHandler", &url])
                            .spawn();
                        this.toast("PSN login opened in your browser", false, cx);
                    }
                    if this.pending_optimize {
                        this.optimize_ticks = this.optimize_ticks.saturating_add(1);
                        // The launch request for devices can race engine startup,
                        // and one lost message used to leave the optimizer
                        // waiting with nothing to work with. Ask again about once
                        // a second while we wait.
                        if this.optimize_ticks % 8 == 0 {
                            this.send("devices");
                        }
                        // The DLSS capability flags live in the status snapshot;
                        // the monitor list decides the output.
                        let status_ready = online && rev > 0;
                        let devices_ready = devices_rev > 0;
                        if status_ready
                            && devices_ready
                            && (devices_changed || this.optimize_ticks >= 12)
                        {
                            this.pending_optimize = false;
                            this.status = status.clone();
                            this.engine_online = online;
                            this.optimize_for_pc(cx);
                        } else if status_ready && this.optimize_ticks >= 60 {
                            // No device list, but the status snapshot is here. A
                            // 1080p guess beats an error message.
                            this.pending_optimize = false;
                            this.status = status.clone();
                            this.engine_online = online;
                            this.optimize_for_pc(cx);
                            this.toast("Optimized without monitor detection", false, cx);
                        } else if this.optimize_ticks >= 90 {
                            this.pending_optimize = false;
                            this.toast(
                                "Optimize: the engine is not responding yet. Try again in a moment.",
                                true,
                                cx,
                            );
                        }
                    }
                    if devices_changed || profiles_changed {
                        cx.notify();
                    }
                    if let Some(mtime) = this.settings.file_mtime() {
                        if this.settings_mtime != Some(mtime) {
                            this.settings_mtime = Some(mtime);
                            this.settings = Settings::load();
                            cx.notify();
                        }
                    }
                    if rev != this.last_rev || online != this.engine_online {
                        if status.update_state != this.status.update_state {
                            crate::model::log_line(&format!(
                                "update {}->{} {}",
                                this.status.update_state,
                                status.update_state,
                                status.update_version
                            ));
                        }
                        let was_streaming = this.status.streaming;
                        this.last_rev = rev;
                        this.status = status;
                        this.engine_online = online;
                        // The stream window owned the foreground; when it goes
                        // away the shell must come back on its own, whether or
                        // not it managed to minimise itself first.
                        if (!this.status.streaming && was_streaming)
                            || (this.shell_minimized && !this.status.streaming)
                        {
                            this.shell_minimized = false;
                            crate::model::log_line("shell restore");
                            // The control center belongs to the session that
                            // opened it. Leaving it open put a topmost, opaque
                            // panel over the desktop after a disconnect, where
                            // it looked like an invisible click blocker until
                            // the next connection.
                            this.close_overlay(cx);
                            // A new game session starts the control center on
                            // its first tab again.
                            crate::overlay::reset_overlay_tab();
                            restore_shell_window();
                            // The stream is over: hand the machine back. This
                            // also covers an unexpected drop, not just the
                            // Disconnect button.
                            if crate::system::is_active() {
                                if let Ok(health) = crate::system::revert() {
                                    this.system_health = health;
                                }
                            }
                        }
                        if came_online {
                            this.send("devices");
                            this.send("profiles");
                        }
                        cx.notify();
                    }
                });
                if result.is_err() {
                    break;
                }
            }
        })
        .detach();

        // Start the stream engine with the shell, not only on the first
        // connect: Home reads GPU/console/update status from it, and the update
        // check must run even if the user only opens the app.
        cx.spawn(async move |this, cx| {
            cx.background_executor()
                .timer(Duration::from_millis(250))
                .await;
            let _ = this.update(cx, |this, cx| {
                this.ensure_engine(cx);
            });
        })
        .detach();

        if let Ok(kind) = std::env::var("BRP_UI_PICKER") {
            cx.spawn(async move |this, cx| {
                cx.background_executor()
                    .timer(Duration::from_millis(1800))
                    .await;
                let kind = match kind.as_str() {
                    "audio" => PickerKind::Audio,
                    "monitor" => PickerKind::Monitor,
                    _ => PickerKind::Gpu,
                };
                let _ = this.update(cx, |this, cx| this.open_picker(kind, cx));
            })
            .detach();
        }
        if std::env::var("BRP_UI_AUTOCONNECT").is_ok() {
            cx.spawn(async move |this, cx| {
                cx.background_executor()
                    .timer(Duration::from_millis(900))
                    .await;
                crate::model::log_line("autoconnect timer fired");
                let _ = this.update(cx, |this, cx| this.action_connect(cx));
            })
            .detach();
        }

        let initial_tab = match std::env::var("BRP_UI_TAB").unwrap_or_default().as_str() {
            "stream" => Tab::Stream,
            "video" => Tab::Video,
            "audio" => Tab::Audio,
            "pad" => Tab::Pad,
            "upscaling" => Tab::Upscaling,
            "framegen" => Tab::FrameGen,
            "neural" => Tab::Neural,
            "overlay" => Tab::Overlay,
            "advanced" => Tab::SettingsAppearance,
            _ => Tab::Home,
        };
        // First run on a new machine: probe the hardware once and pick a sane
        // profile. The result is stored in `system.auto_optimized` so it never
        // overrides the user again; the Advanced page has the on-demand button.
        if !settings.b("system.auto_optimized", false) {
            cx.spawn(async move |this, cx| {
                cx.background_executor()
                    .timer(Duration::from_millis(700))
                    .await;
                let _ = this.update(cx, |this, cx| this.start_optimize(cx));
            })
            .detach();
        }
        let initial_top = initial_tab.top_level();
        let initial_sub_pages = initial_top.sub_pages();
        let subnav_geom = if initial_sub_pages.is_empty() {
            SubnavGeom {
                width: 0.0,
                center: dock_slot_center(initial_top),
                height: 0.0,
            }
        } else {
            SubnavGeom {
                width: subnav_width(initial_sub_pages.len()),
                center: DOCK_W * 0.5,
                height: SUB_VIS_H + ISLAND_OVERLAP,
            }
        };
        let subnav_selected = sub_index(initial_tab).unwrap_or(0);
        let settings_mtime = settings.file_mtime();
        Self {
            settings,
            tab: initial_tab,
            advanced,
            booting,
            focus,
            editing: None,
            status: Status::default(),
            system_health: crate::system::check(),
            toast: None,
            engine: None,
            last_rev: 0,
            engine_online: false,
            shell_minimized: false,
            picker: None,
            devices_rev: 0,
            profiles_rev: 0,
            devices_tick: 0,
            settings_mtime,
            num_edit: None,
            num_text: String::new(),
            num_fresh: false,
            overlay_tab: 0,
            pending_optimize: false,
            optimize_ticks: 0,
            overlay_handle: None,
            settings_rev: 0,
            confirm_profile: None,
            dock_from: 0,
            subnav_geom,
            subnav_anim: None,
            subnav_owner: initial_top,
            subnav_selected,
            sub_pill_from: subnav_selected as f32,
            settings_page: 0,
            pin_text: String::new(),
            psn_redirect: String::new(),
            setup_field: None,
            consoles_rev: 0,
            topmost_ticks: 0,
            update_failure: take_update_failure(),
            profile_delete_cooldown: None,
            applied_rev: 0,
            apply_ticks: 0,
            focus_initialized: false,
            boot_timer_started: false,
            start_min_done: false,
        }
    }

    fn ensure_engine(&mut self, cx: &mut Context<Self>) -> bool {
        crate::model::log_line("ensure_engine");
        if self.engine.is_some() {
            return true;
        }
        let Some(path) = crate::bridge::engine_path() else {
            crate::model::log_line("engine not found");
            self.toast(
                "Engine not found (veyla-engine.exe next to the shell)",
                true,
                cx,
            );
            return false;
        };
        crate::bridge::sync_dlssg_preset(self.settings.i("ai.dlssg_preset", 0));
        crate::model::log_line(&format!("spawning engine: {}", path.display()));
        match crate::bridge::Engine::start(&path) {
            Some(engine) => {
                crate::model::log_line("engine spawned");
                self.engine = Some(engine);
                true
            }
            None => {
                crate::model::log_line("engine spawn failed");
                self.toast("Could not start the stream engine", true, cx);
                false
            }
        }
    }

    fn send(&self, command: &str) {
        if let Some(engine) = self.engine.as_ref() {
            engine.send(command);
        }
    }

    pub(crate) fn action_connect(&mut self, cx: &mut Context<Self>) {
        if !self.ensure_engine(cx) {
            return;
        }
        self.send("apply");
        // Opt-in auto mode: make the system ready before the console starts
        // sending. Failure is not fatal; the stream can still run and Settings
        // shows the exact reason.
        if self.auto_optimize() {
            match crate::system::optimize() {
                Ok(health) => self.system_health = health,
                Err(error) => {
                    crate::model::log_line(&format!("system optimizer: auto failed: {error}"))
                }
            }
        }
        if self.status.streaming {
            self.send("stop_watch");
            return;
        }
        if self.status.connected {
            self.send("watch");
            self.toast("Entering stream", false, cx);
        } else {
            self.send("connect");
            self.toast("Connecting to console...", false, cx);
        }
    }

    pub(crate) fn action_disconnect(&mut self, cx: &mut Context<Self>) {
        if self.engine.is_none() {
            self.toast("Engine is not running", false, cx);
            return;
        }
        self.send("disconnect");
        // The optimization is for the stream, not a permanent system change.
        // Restore the captured power values on every disconnect, including a
        // manual one; the status transition below covers unexpected drops.
        if crate::system::is_active() {
            match crate::system::revert() {
                Ok(health) => self.system_health = health,
                Err(error) => {
                    self.toast(format!("Could not restore system settings: {error}"), true, cx)
                }
            }
        }
        crate::overlay::reset_overlay_tab();
        self.toast("Disconnecting", false, cx);
    }

    pub(crate) fn optimize_system(&mut self, cx: &mut Context<Self>) {
        match crate::system::optimize() {
            Ok(health) => {
                let issues = health.issues.len();
                self.system_health = health;
                self.toast(
                    if issues == 0 {
                        "System optimized for a smooth stream".to_string()
                    } else {
                        "System partially optimized; see Settings > System".to_string()
                    },
                    issues != 0,
                    cx,
                );
            }
            Err(error) => {
                self.system_health = crate::system::check();
                self.toast(format!("System optimize failed: {error}"), true, cx);
            }
        }
        cx.notify();
    }

    pub(crate) fn revert_system(&mut self, cx: &mut Context<Self>) {
        match crate::system::revert() {
            Ok(health) => {
                self.system_health = health;
                self.toast("System power settings restored", false, cx);
            }
            Err(error) => {
                self.system_health = crate::system::check();
                self.toast(format!("System restore failed: {error}"), true, cx);
            }
        }
        cx.notify();
    }

    pub(crate) fn auto_optimize(&self) -> bool {
        self.settings.b("system.auto_optimize", false)
    }

    /// Spawns the engine if needed and asks for a fresh device list. The poll
    /// loop runs `optimize_for_pc` as soon as the devices arrive.
    pub(crate) fn start_optimize(&mut self, cx: &mut Context<Self>) {
        if self.engine.is_none() && !self.ensure_engine(cx) {
            return;
        }
        self.send("devices");
        self.pending_optimize = true;
        self.optimize_ticks = 0;
        self.toast("Detecting hardware...", false, cx);
    }

    /// Picks transport, output and AI stages from the actual machine. This is
    /// the same routine for the first-run pass and the Advanced button, so both
    /// end at the same configuration.
    pub(crate) fn optimize_for_pc(&mut self, cx: &mut Context<Self>) {
        let devices = self.devices();
        let monitor = devices
            .monitors
            .iter()
            .find(|monitor| monitor.primary)
            .or_else(|| devices.monitors.first());
        let (width, height, hz) = monitor
            .map(|monitor| (monitor.width, monitor.height, monitor.hz))
            .unwrap_or((1920, 1080, 60));
        let gpu = if !self.status.gpu.is_empty() {
            self.status.gpu.clone()
        } else {
            devices.gpus.first().cloned().unwrap_or_default()
        };
        let nvidia = gpu.to_lowercase().contains("nvidia");
        let amd = {
            let lower = gpu.to_lowercase();
            lower.contains("amd") || lower.contains("radeon") || lower.contains("rx ")
        };
        let sr_ok = (nvidia && self.status.dlss_sr_ready) ||
            ((amd || !nvidia) && self.status.fsr_sr_ready);
        let fg_ok = nvidia && self.status.dlss_fg_ready;
        let nr_ok = self.status.nr_runtime;
        let hd_plus = height >= 1300;
        let wifi = self.status.link == "wifi";

        let settings = &mut self.settings;
        // The console caps at 1080p; 60 fps halves the input interval.
        settings.set_str("streaming.input", "1080p");
        settings.set_int("streaming.fps", 60);
        // On a cable, buffer 0 measured 58 ms less frame age. Over Wi-Fi the
        // queue needs one frame of slack; the session grows it further (up to 3)
        // when frames arrive in bursts.
        settings.set_int("streaming.frame_buffer", if wifi { 1 } else { 0 });
        // Wi-Fi queues in the access point long before its nominal link rate:
        // 100 Mbps over the air turns into exactly the input delay this app
        // exists to avoid. 30 Mbps keeps 1080p60 HEVC clean.
        settings.set_int(
            "streaming.bitrate_kbps",
            if wifi {
                30000
            } else if hd_plus {
                100000
            } else {
                60000
            },
        );
        settings.set_str("streaming.decoder", "auto");
        settings.set_str("streaming.codec", "hevc");
        settings.set_bool("streaming.hdr", false);

        let output = if height >= 2000 {
            "2160p"
        } else if hd_plus {
            "1440p"
        } else if height >= 900 {
            "1080p"
        } else {
            "720p"
        };
        settings.set_str("video.output", output);
        settings.set_int("video.render_target", 0);
        settings.set_bool("video.vsync", true);
        settings.set_bool("display.fullscreen_on_play", true);
        settings.set_int("controller.poll_hz", 1000);
        settings.set_int("audio.buffer_ms", 10);

        let sr_model = if nvidia {
            "dlss"
        } else if amd {
            "fsr4"
        } else {
            "fsr3"
        };
        // Frame generation costs one generated frame of input latency. On
        // Wi-Fi that is the difference the user feels, so Optimize keeps it off
        // there and leaves the toggle to whoever prefers smoothness.
        if fg_ok && !wifi {
            settings.set_bool("ai.frame_generation", true);
            settings.set_str("ai.fg_backend", "dlss-fg");
            // 2x is the only cadence that stays clean at 60 fps on 240 Hz.
            settings.set_int("ai.fg_multiplier", 2);
            settings.set_bool("ai.super_resolution", sr_ok);
            if sr_ok {
                settings.set_str("ai.sr_model", sr_model);
                if hd_plus {
                    // SR 1440p fills the worker. NR still fits, but only with
                    // Boost (work scale 75 % = a 1080p network) and one pass:
                    // measured 15.6-17.3 ms per input and a steady 120 fps out.
                    // Full-size NR at 1440p costs 16-19 ms and drops inputs.
                    settings.set_str("ai.sr_output", "1440p");
                    settings.set_int("ai.sr_quality", 4);
                    settings.set_bool("ai.neural_render", nr_ok);
                    if nr_ok {
                        settings.set_int("ai.neural_scale", 75);
                        settings.set_int("ai.neural_passes", 1);
                    }
                } else {
                    settings.set_str("ai.sr_output", "native");
                    settings.set_int("ai.sr_quality", 5);
                    settings.set_bool("ai.neural_render", nr_ok);
                    if nr_ok {
                        settings.set_int("ai.neural_scale", 100);
                        settings.set_int("ai.neural_passes", 1);
                    }
                }
            } else {
                settings.set_bool("ai.super_resolution", false);
                settings.set_bool("ai.neural_render", nr_ok);
            }
        } else if sr_ok {
            settings.set_bool("ai.frame_generation", false);
            settings.set_bool("ai.super_resolution", true);
            settings.set_str("ai.sr_model", sr_model);
            if nvidia {
                settings.set_str("ai.sr_output", "native");
                settings.set_int("ai.sr_quality", 5);
            } else {
                settings.set_str("ai.sr_output", if hd_plus { "1440p" } else { "native" });
                settings.set_int("ai.sr_quality", 4);
            }
            settings.set_bool("ai.neural_render", nr_ok);
        } else {
            settings.set_bool("ai.frame_generation", false);
            settings.set_bool("ai.super_resolution", false);
            settings.set_bool("ai.neural_render", false);
        }
        settings.set_bool("system.auto_optimized", true);
        self.persist();
        self.send("apply");

        let label = if gpu.is_empty() { "auto".to_string() } else { gpu };
        let ai = if fg_ok && !wifi {
            "DLSS-G 2x"
        } else if sr_ok {
            if nvidia {
                "DLSS SR"
            } else if amd {
                "FSR 4 SR"
            } else {
                "FSR 3 SR"
            }
        } else {
            "no AI"
        };
        let link = if wifi { " | Wi-Fi 30 Mbps" } else { "" };
        self.toast(
            format!(
                "Optimized: {} | {}x{} @ {} Hz | {}{}",
                label, width, height, hz, ai, link
            ),
            false,
            cx,
        );
    }

    /// Opens the expanded control center as a second, topmost GPUI window on
    /// the edge chosen in Overlay settings, or closes it if already open.
    pub(crate) fn toggle_overlay(&mut self, cx: &mut Context<Self>) {
        crate::model::log_line("toggle_overlay");
        if let Some(handle) = self.overlay_handle.take() {
            if handle
                .update(cx, |_, window, _| window.remove_window())
                .is_ok()
            {
                self.send("overlay_close");
                crate::overlay::restore_focus_after(cx);
                return;
            }
            // The window closed itself (Esc or deactivation); fall through and
            // open a fresh one instead of swallowing the toggle.
        }
        if self.engine.is_none() {
            self.toast("Engine is not running", true, cx);
            return;
        }
        // Give the engine a moment to hide the DLSS-G worker before the window
        // appears; the worker's topmost presenter would otherwise steal focus.
        self.send("overlay_open");
        cx.spawn(async move |this, cx| {
            cx.background_executor()
                .timer(Duration::from_millis(160))
                .await;
            let _ = this.update(cx, |this, cx| this.open_overlay_window(cx));
        })
        .detach();
    }

    /// Closes the control center if it is open. Used when a session ends, so a
    /// leftover topmost panel cannot sit over the desktop until the next one.
    pub(crate) fn close_overlay(&mut self, cx: &mut Context<Self>) {
        let Some(handle) = self.overlay_handle.take() else {
            return;
        };
        let _ = handle.update(cx, |_, window, _| window.remove_window());
        self.send("overlay_close");
        // The panel is topmost while it is open; the shell must not inherit it.
        crate::overlay::clear_topmost("Veyla");
    }

    fn open_overlay_window(&mut self, cx: &mut Context<Self>) {
        let Some(engine) = self.engine.clone() else {
            return;
        };
        if self.overlay_handle.is_some() {
            return;
        }
        let scale = self.settings.i("overlay.scale", 125).clamp(75, 200) as f32 / 100.0;
        let width = 440.0 * scale;
        let display = cx.primary_display();
        let (x, y, w, h) = if let Some(display) = display {
            let bounds = display.bounds();
            (
                bounds.origin.x + bounds.size.width - px(width) - px(18.0),
                bounds.origin.y + px(18.0),
                px(width),
                bounds.size.height - px(36.0),
            )
        } else {
            (px(1000.0), px(30.0), px(width), px(800.0))
        };
        let options = WindowOptions {
            window_bounds: Some(WindowBounds::Windowed(Bounds::new(
                point(x, y),
                size(w, h),
            ))),
            titlebar: None,
            kind: WindowKind::PopUp,
            is_movable: false,
            is_resizable: false,
            is_minimizable: false,
            window_background: WindowBackgroundAppearance::Opaque,
            ..Default::default()
        };
        let handle = cx.open_window(options, |window, cx| {
            let view = cx.new(|cx| crate::overlay::OverlayView::new(engine.clone(), cx));
            window.set_window_title("Veyla Overlay");
            let focus = view.read(cx).focus.clone();
            window.focus(&focus);
            view
        });
        match handle {
            Ok(handle) => {
                crate::model::log_line("overlay opened");
                self.overlay_handle = Some(handle.into());
                crate::overlay::make_topmost("Veyla Overlay");
                let any: AnyWindowHandle = handle.into();
                cx.spawn(async move |_, cx| {
                    cx.background_executor()
                        .timer(Duration::from_millis(90))
                        .await;
                    let _ = any.update(cx, |_, window, _| window.activate_window());
                    crate::overlay::activate_by_title("Veyla Overlay");
                })
                .detach();
            }
            Err(error) => {
                crate::model::log_line(&format!("overlay open failed: {error}"));
                self.send("overlay_close");
                self.toast(format!("Control center failed: {error}"), true, cx);
            }
        }
    }

    pub(crate) fn select(&mut self, tab: Tab) {
        // Clicking the Settings dock entry resumes the last settings page
        // instead of showing a separate unselected top-level state.
        let tab = if tab == Tab::Advanced {
            Tab::settings_tab(self.settings_page)
        } else {
            tab
        };
        if let Some(index) = tab.settings_index() {
            self.settings_page = index;
        }

        let before_top = self.tab.top_level();
        let after_top = tab.top_level();
        let before_has = !before_top.sub_pages().is_empty();
        let after_has = !after_top.sub_pages().is_empty();
        let before_sub = sub_index(self.tab);
        let after_sub = sub_index(tab);

        if before_top != after_top {
            // The dock pill animates from the old slot to the new one.
            self.dock_from = Tab::ALL
                .iter()
                .position(|candidate| *candidate == before_top)
                .unwrap_or(0);
            self.sub_pill_from = after_sub.unwrap_or(0) as f32;
        }

        // The highlight pill slides between sub-tabs. When the bar is opening
        // from a category without sub-tabs, it starts on its destination so
        // the reveal itself is the animation.
        if before_top == after_top && before_sub != after_sub {
            if let Some(index) = before_sub {
                self.sub_pill_from = index as f32;
            }
        }
        if !before_has && after_has {
            self.subnav_owner = after_top;
            self.subnav_selected = after_sub.unwrap_or(0);
            self.sub_pill_from = self.subnav_selected as f32;
        } else if after_has {
            self.subnav_owner = after_top;
            if let Some(index) = after_sub {
                self.subnav_selected = index;
            }
        }

        if after_has {
            let target = SubnavGeom {
                width: subnav_width(after_top.sub_pages().len()),
                center: DOCK_W * 0.5,
                height: SUB_VIS_H + ISLAND_OVERLAP,
            };
            // Video and Settings have different sub-nav widths; animate the
            // morph when moving between two categories that both have tabs.
            let width_changed = (self.subnav_geom.width - target.width).abs() > 0.5;
            if before_has != after_has || width_changed {
                if self.settings.b("ui.reduce_motion", false) {
                    self.subnav_geom = target;
                    self.subnav_anim = None;
                } else {
                    self.subnav_anim = Some(SubnavAnim {
                        start: Instant::now(),
                        from: self.subnav_geom,
                        to: target,
                        duration: Duration::from_millis(240),
                    });
                }
            }
        } else if before_has {
            let target = SubnavGeom {
                width: 0.0,
                center: dock_slot_center(after_top),
                height: 0.0,
            };
            if self.settings.b("ui.reduce_motion", false) {
                self.subnav_geom = target;
                self.subnav_anim = None;
            } else {
                self.subnav_anim = Some(SubnavAnim {
                    start: Instant::now(),
                    from: self.subnav_geom,
                    to: target,
                    duration: Duration::from_millis(190),
                });
            }
        }
        self.tab = tab;
    }

    fn tick_subnav(&mut self, window: &mut Window) {
        let Some(anim) = self.subnav_anim.as_ref() else {
            return;
        };
        let elapsed = anim.start.elapsed().as_secs_f32();
        let duration = anim.duration.as_secs_f32().max(0.001);
        let t = (elapsed / duration).clamp(0.0, 1.0);
        let eased = 1.0 - (1.0 - t).powi(3);
        self.subnav_geom = anim.from.lerp(anim.to, eased);
        if t < 1.0 {
            window.request_animation_frame();
        } else {
            self.subnav_geom = anim.to;
            self.subnav_anim = None;
        }
    }

    pub(crate) fn toast(&mut self, message: impl Into<SharedString>, error: bool, cx: &mut Context<Self>) {
        self.toast = Some((message.into(), error));
        cx.notify();
        cx.spawn(async move |this, cx| {
            cx.background_executor()
                .timer(Duration::from_millis(3200))
                .await;
            let _ = this.update(cx, |this, cx| {
                this.toast = None;
                cx.notify();
            });
        })
        .detach();
    }

    pub(crate) fn preset(&mut self, preset: Preset, cx: &mut Context<Self>) {
        self.settings.apply_preset(preset);
        self.persist();
        self.toast(format!("Profile applied: {}", preset.label()), false, cx);
    }

    fn top_bar(&mut self, window: &mut Window, _cx: &mut Context<Self>) -> AnyElement {
        let width = window.viewport_size().width;
        let tight = width < px(1100.0);
        let status_color = if self.status.streaming {
            theme::GREEN
        } else if self.status.connected {
            theme::AMBER
        } else {
            theme::TEXT_MUTED
        };
        let status_text: SharedString = self.status.headline().into();

        // No bar any more: the logo, the status and the window buttons float on
        // the aurora. Navigation lives in the dock at the bottom.
        div()
            .h(px(56.0))
            .flex_none()
            .relative()
            .flex()
            .items_center()
            .gap(px(14.0))
            .px(px(18.0))
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(11.0))
                    .cursor_move()
                    // HTCAPTION, not start_window_move(): the Windows platform
                    // layer in gpui 0.2 has no implementation for the latter.
                    .window_control_area(WindowControlArea::Drag)
                    .child(widgets::logo_mark(30.0))
                    .when(!tight, |el| {
                        el.child(
                            div()
                                .text_size(px(17.0))
                                .font_weight(FontWeight::SEMIBOLD)
                                .text_color(theme::text())
                                .child("Veyla"),
                        )
                    }),
            )
            // The empty middle is a grab handle, so the window can be dragged
            // from anywhere that is not a control.
            .child(
                div()
                    .flex_1()
                    .h_full()
                    .cursor_move()
                    .window_control_area(WindowControlArea::Drag),
            )
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(7.0))
                    .h(px(28.0))
                    .px(px(10.0))
                    .rounded(px(14.0))
                    .bg(rgba(0xFFFFFF0A))
                    .border_1()
                    .border_color(rgba(0xFFFFFF12))
                    .child(widgets::dot(status_color))
                    .when(!tight, |el| {
                        el.child(
                            div()
                                .text_size(theme::tiny())
                                .text_color(theme::dim())
                                .child(status_text),
                        )
                    }),
            )
            .child(div().w(px(6.0)))
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(2.0))
                    .flex_shrink_0()
                    .child(window_button("min", "\u{2013}", false, |window| window.minimize_window()))
                    .child(window_button("max", "\u{25A2}", false, |window| toggle_maximize(window)))
                    .child(window_button("close", "\u{2715}", true, |window| {
                    crate::system::revert_if_active();
                    window.remove_window();
                })),
            )
            .into_any_element()
    }

    /// Bottom island: the dock and, above it, the sub-nav for the current
    /// category. Both are one custom-drawn silhouette; the sub-nav grows out of
    /// the selected dock slot and shrinks back into it when it is not needed.
    fn dock(&mut self, cx: &mut Context<Self>) -> AnyElement {
        let current = Tab::ALL
            .iter()
            .position(|tab| *tab == self.tab.top_level())
            .unwrap_or(0);
        let from = self.dock_from.min(Tab::ALL.len().saturating_sub(1));
        let travel = current as f32 - from as f32;

        // The active dock tile uses the same translucent card surface as the
        // rest of the shell, only a touch brighter than the island.
        let tile_w = is(76.0);
        let tile_h = is(49.0);
        let tile_left = (DOCK_ITEM_W - tile_w) * 0.5;
        let dock_pill = div()
            .absolute()
            .top(px((DOCK_ITEM_H - tile_h) * 0.5))
            .h(px(tile_h))
            .w(px(tile_w))
            .rounded(px(is(12.0)))
            .child(
                div()
                    .absolute()
                    .size_full()
                    .rounded(px(is(12.0)))
                    .bg(gpui::linear_gradient(
                        180.0,
                        gpui::linear_color_stop(rgba(0xFFFFFF12), 0.0),
                        gpui::linear_color_stop(rgba(0xFFFFFF0A), 1.0),
                    ))
                    .border_1()
                    .border_color(rgba(0xFFFFFF26)),
            )
            .with_animation(
                ("dock-pill", current),
                Animation::new(Duration::from_millis(320))
                    .with_easing(|t| 1.0 - (1.0 - t).powi(3)),
                move |el, t| {
                    let slot = from as f32 + travel * t;
                    el.left(px(slot * (DOCK_ITEM_W + DOCK_GAP) + tile_left))
                },
            );

        let mut slots = div()
            .relative()
            .flex()
            .items_end()
            .gap(px(DOCK_GAP))
            .child(dock_pill);
        for tab in Tab::ALL {
            let active = self.tab.top_level() == tab;
            slots = slots.child(
                div()
                    .id(("dock", tab as usize))
                    .flex()
                    .flex_col()
                    .items_center()
                    .justify_center()
                    .gap(px(is(4.0)))
                    .w(px(DOCK_ITEM_W))
                    .h(px(DOCK_ITEM_H))
                    .rounded(px(is(16.0)))
                    .cursor_pointer()
                    .text_color(if active { theme::text() } else { rgba(0xF4F4FAC8) })
                    .hover(|style| style.bg(rgba(0xFFFFFF0D)).text_color(theme::text()))
                    .on_click(cx.listener(
                        move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.select(tab);
                            cx.notify();
                        },
                    ))
                    .child(
                        div()
                            .font_family(theme::ICON_FONT)
                            .text_size(px(is(17.0)))
                            .child(dock_icon(tab)),
                    )
                    .child(
                        div()
                            .text_size(px(is(10.0) + 1.0))
                            .font_weight(FontWeight::SEMIBOLD)
                            .child(tab.label()),
                    ),
            );
        }

        // Sub-nav geometry comes from the tween, so every frame the island,
        // the clipped label strip and the highlight move together.
        let geom = self.subnav_geom.clamped();
        let visible_h = (geom.height - ISLAND_OVERLAP).clamp(0.0, SUB_VIS_H);
        // Keep the labels hidden until the slab is tall enough to show them
        // uncut; clipping half a word during the growth reads as a glitch.
        let content = ((visible_h - (SUB_VIS_H - is(3.0))) / is(3.0)).clamp(0.0, 1.0);
        let owner = self.subnav_owner;
        let sub_items = owner.sub_pages();
        let count = sub_items.len();
        let full_sub_w = subnav_width(count);
        let selected = if count == 0 {
            0
        } else {
            self.subnav_selected.min(count - 1)
        };
        let interactive = !sub_items.is_empty() && self.tab.top_level() == owner;
        let sub_pill_from = if count == 0 {
            0.0
        } else {
            self.sub_pill_from.clamp(0.0, (count - 1) as f32)
        };

        let nav_layer = if sub_items.is_empty() {
            div().into_any_element()
        } else {
            let item_w = subnav_item_w(count);
            let pill_w = item_w - SUB_PILL_INSET * 2.0;
            let sub_pill = div()
                .absolute()
                .top(px(SUB_ITEM_TOP))
                .h(px(SUB_ITEM_H))
                .w(px(pill_w))
                .rounded(px(SUB_PILL_RADIUS))
                .child(
                    div()
                        .absolute()
                        .size_full()
                        .rounded(px(SUB_PILL_RADIUS))
                        .bg(gpui::linear_gradient(
                            180.0,
                            gpui::linear_color_stop(rgba(0xFFFFFF12), 0.0),
                            gpui::linear_color_stop(rgba(0xFFFFFF0A), 1.0),
                        ))
                        .border_1()
                        .border_color(rgba(0xFFFFFF26)),
                )
                .with_animation(
                    ("sub-pill", selected),
                    Animation::new(Duration::from_millis(220))
                        .with_easing(|t| 1.0 - (1.0 - t).powi(3)),
                    move |el, t| {
                        let slot =
                            sub_pill_from + (selected as f32 - sub_pill_from) * t;
                        el.left(px(
                            SUB_PAD
                                + slot * (item_w + SUB_GAP)
                                + SUB_PILL_INSET,
                        ))
                    },
                );

            let mut row = div()
                .relative()
                .w(px(full_sub_w))
                .h(px(SUB_VIS_H))
                .flex()
                .items_start()
                .child(sub_pill);

            // Hairline separators between inactive slots, as in the reference.
            for index in 0..count.saturating_sub(1) {
                row = row.child(
                    div()
                        .absolute()
                        .left(px(
                            SUB_PAD
                                + (index as f32 + 1.0) * item_w
                                + index as f32 * SUB_GAP
                                + SUB_GAP * 0.5,
                        ))
                        .top(px(SUB_ITEM_TOP + (SUB_ITEM_H - is(12.0)) * 0.5))
                        .w(px(is(1.0)))
                        .h(px(is(12.0)))
                        .bg(rgba(0xFFFFFF16)),
                );
            }

            for (index, &(tab, label)) in sub_items.iter().enumerate() {
                let active = index == selected;
                let mut item = div()
                    .id(("subtab", index))
                    .ml(px(if index == 0 { SUB_PAD } else { SUB_GAP }))
                    .mt(px(SUB_ITEM_TOP))
                    .h(px(SUB_ITEM_H))
                    .w(px(item_w))
                    .rounded(px(SUB_PILL_RADIUS))
                    .flex()
                    .items_center()
                    .justify_center()
                    .cursor_pointer()
                    .text_size(px(is(10.0) + 1.0))
                    .font_weight(if active {
                        FontWeight::BOLD
                    } else {
                        FontWeight::SEMIBOLD
                    })
                    .text_color(if active { theme::text() } else { rgba(0xF4F4FAD8) })
                    .hover(|style| style.bg(rgba(0xFFFFFF0D)).text_color(theme::text()))
                    .child(label);
                if interactive {
                    item = item.on_click(cx.listener(
                        move |this,
                              _: &gpui::ClickEvent,
                              _: &mut Window,
                              cx: &mut Context<Self>| {
                            this.select(tab);
                            cx.notify();
                        },
                    ));
                }
                row = row.child(item);
            }
            // Symmetric right padding; the first item carries the left pad.
            row = row.child(div().w(px(SUB_PAD)));

            div()
                .absolute()
                .left(px(geom.center - geom.width * 0.5))
                .top(px(SUB_VIS_H - visible_h))
                .w(px(geom.width))
                .h(px(visible_h))
                .overflow_hidden()
                .opacity(content)
                .child(
                    div()
                        .absolute()
                        .left(px((geom.width - full_sub_w) * 0.5))
                        .bottom(px(0.0))
                        .w(px(full_sub_w))
                        .h(px(SUB_VIS_H))
                        .child(row),
                )
                .into_any_element()
        };

        let glow_geom = geom;
        div()
            .flex()
            .justify_center()
            .child(
                div()
                    .relative()
                    .w(px(DOCK_W))
                    .h(px(ISLAND_H))
                    .child(
                        canvas(
                            |_, _, _| (),
                            move |bounds, _, window, _| {
                                draw_island(window, bounds, glow_geom);
                            },
                        )
                        .absolute()
                        .left(px(-ISLAND_GLOW))
                        .top(px(-ISLAND_GLOW))
                        .w(px(DOCK_W + ISLAND_GLOW * 2.0))
                        .h(px(ISLAND_H + ISLAND_GLOW * 2.0)),
                    )
                    .child(nav_layer)
                    .child(
                        div()
                            .absolute()
                            .left(px(0.0))
                            .bottom(px(0.0))
                            .w(px(DOCK_W))
                            .h(px(DOCK_H))
                            .rounded(px(DOCK_RADIUS))
                            .overflow_hidden()
                            .child(
                                div()
                                    .absolute()
                                    .left(px(DOCK_PAD))
                                    .bottom(px(DOCK_VPAD))
                                    .w(px(DOCK_W - DOCK_PAD * 2.0))
                                    .h(px(DOCK_ITEM_H))
                                    .child(slots),
                            ),
                    ),
            )
            .into_any_element()
    }

    fn page(&mut self, cx: &mut Context<Self>) -> AnyElement {
        match self.tab {
            Tab::Home => self.page_home(cx),
            Tab::Stream => self.page_stream(cx),
            Tab::Video => self.page_video(cx),
            Tab::Audio => self.page_audio(cx),
            Tab::Pad => self.page_controller(cx),
            Tab::Upscaling => self.page_upscaling(cx),
            Tab::FrameGen => self.page_frame_gen(cx),
            Tab::Neural => self.page_neural(cx),
            Tab::Overlay => self.page_overlay(cx),
            Tab::Advanced
            | Tab::SettingsAppearance
            | Tab::SettingsPairing
            | Tab::SettingsUpdates
            | Tab::SettingsSystem
            | Tab::SettingsDiagnostics
            | Tab::SettingsAbout => self.page_advanced(cx),
        }
    }

    pub(crate) fn devices(&self) -> crate::bridge::Devices {
        if let Some(engine) = self.engine.as_ref() {
            if let Ok(state) = engine.shared.lock() {
                if let Some(devices) = state.devices.as_ref() {
                    return devices.clone();
                }
            }
        }
        crate::bridge::Devices::default()
    }

    pub(crate) fn profiles(&self) -> Vec<crate::bridge::ProfileInfo> {
        if let Some(engine) = self.engine.as_ref() {
            if let Ok(state) = engine.shared.lock() {
                return state.profiles.clone();
            }
        }
        Vec::new()
    }

    pub(crate) fn consoles(&self) -> Vec<crate::bridge::ConsoleInfo> {
        if let Some(engine) = self.engine.as_ref() {
            if let Ok(state) = engine.shared.lock() {
                return state.consoles.clone();
            }
        }
        Vec::new()
    }

    pub(crate) fn setup_discover(&mut self, cx: &mut Context<Self>) {
        if self.engine.is_none() {
            self.toast("Engine is not running", true, cx);
            return;
        }
        self.send("discover");
        self.toast("Searching for consoles on the LAN...", false, cx);
    }

    pub(crate) fn setup_use(&mut self, address: &str, cx: &mut Context<Self>) {
        self.send(&format!("console_use {address}"));
        self.toast("Console selected; enter the PIN to pair", false, cx);
    }

    pub(crate) fn setup_pair(&mut self, cx: &mut Context<Self>) {
        let pin = self.pin_text.trim().to_string();
        if pin.len() < 4 {
            self.toast("Enter the PIN shown on the console", true, cx);
            return;
        }
        self.send(&format!("pair {pin}"));
        self.toast("Pairing...", false, cx);
        self.setup_field = None;
    }

    pub(crate) fn setup_psn_open(&mut self, cx: &mut Context<Self>) {
        if self.engine.is_none() {
            self.toast("Engine is not running", true, cx);
            return;
        }
        self.send("psn-open");
        cx.notify();
    }

    pub(crate) fn setup_psn_complete(&mut self, cx: &mut Context<Self>) {
        let url = self.psn_redirect.trim().to_string();
        if url.is_empty() {
            self.toast("Paste the redirect URL from the browser", true, cx);
            return;
        }
        self.send(&format!("psn-complete {url}"));
        self.toast("Linking PSN account...", false, cx);
        self.setup_field = None;
    }

    pub(crate) fn apply_profile(&mut self, id: &str, cx: &mut Context<Self>) {
        self.send(&format!("profile_apply {id}"));
        self.toast("Profile applied", false, cx);
    }

    pub(crate) fn save_profile(&mut self, cx: &mut Context<Self>) {
        if self.engine.is_none() {
            self.toast("Engine is not running", true, cx);
            return;
        }
        if self.profiles().len() >= Self::PROFILE_LIMIT {
            self.toast(
                &format!(
                    "Profile limit reached ({}). Delete one first.",
                    Self::PROFILE_LIMIT
                ),
                true,
                cx,
            );
            return;
        }
        // No name on the wire: the engine picks the lowest free "Profile N",
        // so deleting one and saving again cannot overwrite a survivor.
        self.send("profile_save");
        self.toast("Profile saved", false, cx);
    }

    /// Sends the user to Settings > Pairing, used by the first-run banner.
    pub(crate) fn open_pairing(&mut self, cx: &mut Context<Self>) {
        self.settings_page = 1;
        self.select(Tab::SettingsPairing);
        cx.notify();
    }

    /// Two-step delete: the first click arms the row, a second click within
    /// four seconds removes it. No modal, and a stray click cannot delete.
    pub(crate) fn request_delete_profile(&mut self, id: &str, cx: &mut Context<Self>) {
        const ARM_WINDOW: Duration = Duration::from_secs(4);
        const COOLDOWN: Duration = Duration::from_millis(1500);
        let now = std::time::Instant::now();
        if self
            .profile_delete_cooldown
            .is_some_and(|at| now.duration_since(at) < COOLDOWN)
        {
            self.confirm_profile = None;
            cx.notify();
            return;
        }
        let armed = self
            .confirm_profile
            .as_ref()
            .is_some_and(|(current, at)| current == id && now.duration_since(*at) < ARM_WINDOW);
        if armed {
            self.confirm_profile = None;
            self.profile_delete_cooldown = Some(now);
            self.send(&format!("profile_delete {id}"));
            self.toast("Profile deleted", false, cx);
        } else {
            self.confirm_profile = Some((id.to_string(), now));
            cx.notify();
        }
    }

    pub(crate) fn profile_delete_armed(&self, id: &str) -> bool {
        self.confirm_profile
            .as_ref()
            .is_some_and(|(current, at)| {
                current == id && at.elapsed() < Duration::from_secs(4)
            })
    }

    pub(crate) fn audio_label(&self) -> String {
        let value = self.settings.s("audio.device", "default");
        if value.is_empty() || value == "default" {
            return "System default".to_string();
        }
        let devices = self.devices();
        devices
            .audio
            .iter()
            .find(|device| device.id == value)
            .map(|device| device.name.clone())
            .unwrap_or(value)
    }

    pub(crate) fn monitor_label(&self) -> String {
        let index = self.settings.i("display.monitor", 0);
        let devices = self.devices();
        devices
            .monitors
            .iter()
            .find(|monitor| monitor.index == index)
            .map(|monitor| {
                format!(
                    "{}  {}x{}  {} Hz",
                    monitor.name, monitor.width, monitor.height, monitor.hz
                )
            })
            .unwrap_or_else(|| format!("Display {}", index + 1))
    }

    pub(crate) fn gpu_label(&self) -> String {
        let index = self.settings.i("gpu.device", 0).max(0) as usize;
        let devices = self.devices();
        devices
            .gpus
            .get(index)
            .cloned()
            .unwrap_or_else(|| format!("GPU {index}"))
    }

    pub(crate) fn open_picker(&mut self, kind: PickerKind, cx: &mut Context<Self>) {
        if self.engine.is_none() {
            self.ensure_engine(cx);
        }
        self.send("devices");
        self.picker = Some(kind);
        cx.notify();
    }

    fn apply_pick(&mut self, kind: PickerKind, value: &str, cx: &mut Context<Self>) {
        match kind {
            PickerKind::Audio => self.settings.set_str("audio.device", value),
            PickerKind::Monitor => self
                .settings
                .set_int("display.monitor", value.parse().unwrap_or(0)),
            PickerKind::Gpu => self
                .settings
                .set_int("gpu.device", value.parse().unwrap_or(0)),
        }
        self.picker = None;
        self.persist();
        self.send("apply");
        cx.notify();
    }

    fn pick_row(
        &self,
        title: &str,
        detail: &str,
        value: &str,
        selected: bool,
        kind: PickerKind,
        cx: &mut Context<Self>,
    ) -> AnyElement {
        let owned = value.to_string();
        div()
            .id(SharedString::from(format!("pick-{title}-{value}")))
            .flex()
            .items_center()
            .gap(px(10.0))
            .p(px(10.0))
            .rounded(px(9.0))
            .bg(if selected {
                theme::accent_rgba(0x26)
            } else {
                rgba(0xFFFFFF08)
            })
            .border_1()
            .border_color(if selected {
                theme::accent_rgba(0x66)
            } else {
                rgba(0xFFFFFF0F)
            })
            .cursor_pointer()
            .hover(|s| s.bg(rgba(0xFFFFFF14)))
            .on_click(
                cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    this.apply_pick(kind, &owned, cx);
                }),
            )
            .child(widgets::dot(if selected { theme::GREEN } else { theme::TEXT_MUTED }))
            .child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(2.0))
                    .flex_1()
                    .min_w(px(0.0))
                    .child(
                        div()
                            .text_size(theme::small())
                            .font_weight(FontWeight::MEDIUM)
                            .text_color(theme::text())
                            .child(title.to_string()),
                    )
                    .when(!detail.is_empty(), |el| {
                        el.child(
                            div()
                                .text_size(theme::tiny())
                                .text_color(theme::muted())
                                .child(detail.to_string()),
                        )
                    }),
            )
            .when(selected, |el| el.child(widgets::chip("Selected", theme::GREEN)))
            .into_any_element()
    }

    fn picker_overlay(&mut self, cx: &mut Context<Self>) -> AnyElement {
        let Some(kind) = self.picker else {
            return div().into_any_element();
        };
        let devices = self.devices();
        let (title, hint) = match kind {
            PickerKind::Audio => ("Audio output", "WASAPI render endpoints"),
            PickerKind::Monitor => ("Display", "Where the stream window opens"),
            PickerKind::Gpu => ("GPU", "Adapter used by decode and AI"),
        };
        let mut rows = div().flex().flex_col().gap(px(5.0));
        match kind {
            PickerKind::Audio => {
                let current = self.settings.s("audio.device", "default");
                let selected = current.is_empty() || current == "default";
                rows = rows.child(self.pick_row(
                    "System default",
                    "Follows the Windows default device",
                    "default",
                    selected,
                    kind,
                    cx,
                ));
                for device in &devices.audio {
                    let detail = if device.is_default {
                        "Windows default endpoint"
                    } else {
                        ""
                    };
                    rows = rows.child(self.pick_row(
                        &device.name,
                        detail,
                        &device.id,
                        current == device.id,
                        kind,
                        cx,
                    ));
                }
                if devices.audio.is_empty() {
                    rows = rows.child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::muted())
                            .child("No endpoints reported yet. Is the engine running?"),
                    );
                }
            }
            PickerKind::Monitor => {
                let current = self.settings.i("display.monitor", 0);
                for monitor in &devices.monitors {
                    let detail = format!(
                        "{}x{}  /  {} Hz{}",
                        monitor.width,
                        monitor.height,
                        monitor.hz,
                        if monitor.primary { "  /  Primary" } else { "" }
                    );
                    rows = rows.child(self.pick_row(
                        &monitor.name,
                        &detail,
                        &monitor.index.to_string(),
                        current == monitor.index,
                        kind,
                        cx,
                    ));
                }
                if devices.monitors.is_empty() {
                    rows = rows.child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::muted())
                            .child("No displays reported yet."),
                    );
                }
            }
            PickerKind::Gpu => {
                let current = self.settings.i("gpu.device", 0);
                for (index, name) in devices.gpus.iter().enumerate() {
                    rows = rows.child(self.pick_row(
                        name,
                        &format!("Adapter {index}"),
                        &index.to_string(),
                        current == index as i64,
                        kind,
                        cx,
                    ));
                }
                if devices.gpus.is_empty() {
                    rows = rows.child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::muted())
                            .child("No adapters reported yet."),
                    );
                }
            }
        }

        div()
            .absolute()
            .size_full()
            .bg(rgba(0x050509C8))
            .flex()
            .items_center()
            .justify_center()
            .child(
                widgets::card_pad()
                    .w(px(560.0))
                    .max_h(px(560.0))
                    .flex()
                    .flex_col()
                    .gap(px(10.0))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(2.0))
                                    .child(
                                        div()
                                            .text_size(theme::h3())
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(theme::text())
                                            .child(title),
                                    )
                                    .child(
                                        div()
                                            .text_size(theme::tiny())
                                            .text_color(theme::muted())
                                            .child(hint),
                                    ),
                            )
                            .child(widgets::button(
                                "Close",
                                widgets::Tone::Subtle,
                                cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                    this.picker = None;
                                    cx.notify();
                                }),
                            )),
                    )
                    .child(
                        div()
                            .id("picker-scroll")
                            .flex()
                            .flex_col()
                            .gap(px(5.0))
                            .max_h(px(430.0))
                            .overflow_y_scroll()
                            .child(rows),
                    ),
            )
            .into_any_element()
    }

    fn connect_overlay(&self, cx: &mut Context<Self>) -> AnyElement {
        if !self.status.connecting {
            return div().into_any_element();
        }
        let message: SharedString = if self.status.message.is_empty() {
            "Connecting to the console".into()
        } else {
            self.status.message.clone().into()
        };
        let spinner = div()
            .relative()
            .w(px(190.0))
            .h(px(4.0))
            .rounded(px(2.0))
            .bg(rgba(0xFFFFFF14))
            .overflow_hidden()
            .child(
                div()
                    .absolute()
                    .top(px(0.0))
                    .w(px(64.0))
                    .h(px(4.0))
                    .rounded(px(2.0))
                    .bg(theme::accent_rgba(0xFF))
                    .with_animation(
                        "connect-slide",
                        Animation::new(Duration::from_millis(1100)).repeat(),
                        |el, t| el.left(px(-64.0 + 254.0 * t)),
                    ),
            );

        div()
            .absolute()
            .size_full()
            .bg(rgba(0x050509C2))
            .flex()
            .items_center()
            .justify_center()
            .child(
                widgets::card_pad()
                    .w(px(430.0))
                    .flex()
                    .flex_col()
                    .items_center()
                    .gap(px(14.0))
                    .child(spinner)
                    .child(
                        div()
                            .text_size(theme::h3())
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text())
                            .child("Connecting"),
                    )
                    .child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::dim())
                            .child(message),
                    )
                    .child(
                        div()
                            .font_family(theme::MONO_FONT)
                            .text_size(theme::tiny())
                            .text_color(theme::muted())
                            .child(format!("state: {}", self.status.state)),
                    )
                    .child(widgets::button(
                        "Cancel",
                        widgets::Tone::Ghost,
                        cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.action_disconnect(cx);
                        }),
                    )),
            )
            .into_any_element()
    }

    fn boot_screen(&self) -> AnyElement {
        div()
            .size_full()
            .bg(rgba(0x050509FF))
            .flex()
            .flex_col()
            .items_center()
            .justify_center()
            .gap(px(18.0))
            .child(widgets::logo_mark(76.0))
            .child(
                div()
                    .text_size(px(26.0))
                    .font_weight(FontWeight::SEMIBOLD)
                    .text_color(theme::text())
                    .child("Veyla"),
            )
            .child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child("Remote Play, refined"),
            )
            .child(
                div()
                    .mt(px(12.0))
                    .w(px(220.0))
                    .h(px(3.0))
                    .rounded(px(2.0))
                    .bg(rgba(0xFFFFFF12))
                    .overflow_hidden()
                    .child(
                        div()
                            .relative()
                            .h_full()
                            .rounded(px(2.0))
                            .bg(theme::accent_rgba(0xFF))
                            .with_animation(
                                "boot-bar",
                                Animation::new(Duration::from_millis(1350)),
                                |el, t| el.w(relative(0.05 + 0.95 * t)),
                            ),
                    ),
            )
            .into_any_element()
    }


    fn toast_overlay(&self) -> AnyElement {
        let Some((message, error)) = self.toast.clone() else {
            return div().into_any_element();
        };
        div()
            .absolute()
            // Clear of the dock: a toast under it was unreadable.
            .bottom(px(112.0))
            .left(px(0.0))
            .right(px(0.0))
            .flex()
            .justify_center()
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(9.0))
                    .h(px(40.0))
                    .px(px(16.0))
                    .rounded(px(10.0))
                    .bg(rgba(0x12121FFF))
                    .border_1()
                    .border_color(if error {
                        rgba(0xF8717166)
                    } else {
                        theme::accent_rgba(0x66)
                    })
                    .shadow_lg()
                    .child(widgets::dot(if error { theme::RED } else { theme::GREEN }))
                    .child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::text())
                            .child(message),
                    ),
            )
            .into_any_element()
    }
}

#[link(name = "user32")]
extern "system" {
    fn FindWindowW(class: *const u16, title: *const u16) -> isize;
    fn FindWindowExW(parent: isize, after: isize, class: *const u16, title: *const u16) -> isize;
    fn GetWindowThreadProcessId(hwnd: isize, pid: *mut u32) -> u32;
    fn ShowWindow(hwnd: isize, command: i32) -> i32;
    fn SetForegroundWindow(hwnd: isize) -> i32;
}

#[link(name = "kernel32")]
extern "system" {
    fn GetCurrentProcessId() -> u32;
}

/// Restores the shell after a stream ends. The window is minimized while the
/// stream owns the screen, so GPUI will not render and cannot restore itself.
pub(crate) fn restore_shell_window() {
    let title: Vec<u16> = "Veyla\0".encode_utf16().collect();
    unsafe {
        // The engine owns a hidden window with the same title in its own
        // process. Restoring that one produced a blank "Veyla" window and left
        // the real shell unfocused, so only accept our own process.
        let me = GetCurrentProcessId();
        let mut hwnd = FindWindowW(std::ptr::null(), title.as_ptr());
        while hwnd != 0 {
            let mut pid = 0u32;
            GetWindowThreadProcessId(hwnd, &mut pid);
            if pid == me {
                break;
            }
            hwnd = FindWindowExW(0, hwnd, std::ptr::null(), title.as_ptr());
        }
        if hwnd != 0 {
            ShowWindow(hwnd, 9); // SW_RESTORE
            SetForegroundWindow(hwnd);
            crate::overlay::clear_topmost("Veyla");
        }
    }
}

/// gpui 0.2 only sends SW_MAXIMIZE, so a second click would do nothing. Restore
/// through Win32 instead of zooming again.
fn toggle_maximize(window: &mut Window) {
    if window.is_maximized() {
        if let Some(hwnd) = shell_hwnd() {
            unsafe {
                ShowWindow(hwnd, 9); // SW_RESTORE
            }
        }
    } else {
        window.zoom_window();
    }
}

fn shell_hwnd() -> Option<isize> {
    let title: Vec<u16> = "Veyla\0".encode_utf16().collect();
    unsafe {
        let me = GetCurrentProcessId();
        let mut hwnd = FindWindowW(std::ptr::null(), title.as_ptr());
        while hwnd != 0 {
            let mut pid = 0u32;
            GetWindowThreadProcessId(hwnd, &mut pid);
            if pid == me {
                return Some(hwnd);
            }
            hwnd = FindWindowExW(0, hwnd, std::ptr::null(), title.as_ptr());
        }
        None
    }
}

fn window_button(
    element_id: &'static str,
    glyph: &'static str,
    danger: bool,
    action: impl Fn(&mut Window) + 'static,
) -> AnyElement {
    div()
        .id(element_id)
        .flex()
        .items_center()
        .justify_center()
        .w(px(34.0))
        .h(px(28.0))
        .flex_shrink_0()
        .rounded(px(7.0))
        .text_size(px(12.0))
        .text_color(theme::muted())
        .cursor_pointer()
        .hover(move |s| {
            if danger {
                s.bg(rgba(0xF8717133)).text_color(rgb(theme::RED))
            } else {
                s.bg(rgba(0xFFFFFF14)).text_color(rgb(theme::TEXT))
            }
        })
        .on_click(move |_: &gpui::ClickEvent, window: &mut Window, _: &mut App| action(window))
        .child(glyph)
        .into_any_element()
}

impl Focusable for Root {
    fn focus_handle(&self, _: &App) -> FocusHandle {
        self.focus.clone()
    }
}

impl Render for Root {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> AnyElement {
        // The stream window is the only surface that should drive the GPU
        // while playing. Minimizing the shell removes a second animating
        // layer from DWM composition, which is exactly the kind of hidden
        // jitter that shows up as the last few percent of judder.
        if !self.focus_initialized {
            self.focus_initialized = true;
            window.focus(&self.focus);
            // Never inherit an always-on-top flag: a launcher that covers other
            // applications is the one thing users notice immediately.
            crate::overlay::clear_topmost("Veyla");
        }
        if self.status.streaming && !self.shell_minimized {
            self.shell_minimized = true;
            self.booting = false;
            crate::model::log_line("shell minimize");
            window.minimize_window();
        }
        if self.booting {
            if !self.boot_timer_started {
                self.boot_timer_started = true;
                crate::model::log_line("boot timer started");
                cx.spawn(async move |this, cx| {
                    cx.background_executor()
                        .timer(Duration::from_millis(1600))
                        .await;
                    crate::model::log_line("boot timer fired");
                    let _ = this.update(cx, |this, cx| {
                        this.booting = false;
                        cx.notify();
                    });
                })
                .detach();
            }
            return self.boot_screen();
        }
        theme::set_text_scale(self.settings.i("ui.scale", 100));
    theme::set_palette(self.settings.i("ui.palette", 0).max(0) as usize);
    if let Some(message) = self.update_failure.take() {
        // The updater could not apply a patch and relaunched the old build.
        self.toast(message, true, cx);
    }
        if !self.start_min_done {
            self.start_min_done = true;
            if self.settings.b("general.start_minimized", false) {
                window.minimize_window();
            }
        }
        let animated = self.settings.b("ui.animated_background", true);
        let reduce = self.settings.b("ui.reduce_motion", false);
        self.tick_subnav(window);
        let island_lift = self.subnav_geom.open();
        let top = self.top_bar(window, cx);
        let page = self.page(cx);
        let dock = self.dock(cx);
        // First run: a single, quiet pointer to setup instead of a whole panel
        // on Home. It disappears the moment a console is paired.
        let setup_banner = if self.engine_online
            && !self.status.has_credentials
            && !(self.tab.top_level() == Tab::Advanced && self.settings_page == 1)
        {
            div()
                .absolute()
                .bottom(px(is(112.0) + island_lift * is(44.0)))
                .left(px(0.0))
                .right(px(0.0))
                .flex()
                .justify_center()
                .child(
                    div()
                        .id("setup-banner")
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .h(px(36.0))
                        .px(px(16.0))
                        .rounded(px(18.0))
                        .bg(rgba(0x0C0C16F5))
                        .border_1()
                        .border_color(theme::accent_rgba(0x66))
                        .text_size(theme::small())
                        .font_weight(FontWeight::SEMIBOLD)
                        .text_color(theme::text())
                        .cursor_pointer()
                        .shadow_lg()
                        .hover(|style| style.bg(theme::accent_rgba(0x3D)))
                        .on_click(cx.listener(
                            |this,
                             _: &gpui::ClickEvent,
                             _: &mut Window,
                             cx: &mut Context<Self>| {
                                this.open_pairing(cx);
                            },
                        ))
                        .child(widgets::dot(theme::accent_u32()))
                        .child("Set up your PS5")
                        .child(div().text_color(theme::dim()).child("\u{2192}")),
                )
                .into_any_element()
        } else {
            div().into_any_element()
        };
        let toast = self.toast_overlay();
        let connecting = self.connect_overlay(cx);
        let picker = self.picker_overlay(cx);

        div()
            .relative()
            .size_full()
            .overflow_hidden()
            .font_family(theme::UI_FONT)
            .text_size(theme::body())
            .text_color(theme::text())
            .on_key_down(cx.listener(|this, event, window, cx| this.on_key(event, window, cx)))
            .child(background::aurora(animated, reduce))
            .child(
                div()
                    .relative()
                    .size_full()
                    .flex()
                    .flex_col()
                    .child(top)
                    .child(
                        div()
                            // One scroll container per tab: switching pages
                            // starts at the top instead of inheriting the
                            // previous offset.
                            .id(("page-scroll", self.tab as usize))
                            .flex_1()
                            .min_h(px(0.0))
                            .overflow_y_scroll()
                            // Focus lives on the page, not on the whole
                            // window: track_focus() registers a mouse-down
                            // handler that calls prevent_default(), and on
                            // Windows that silently cancels the HTCAPTION
                            // drag of the custom title bar.
                            .track_focus(&self.focus)
                            .child(
                                div()
                                    .w_full()
                                    .max_w(px(1220.0))
                                    .mx_auto()
                                    .px(px(18.0))
                                    .pt(px(16.0))
                                    // Room for the dock and the sub-nav above
                                    // it: the last card should scroll clear.
                                    .pb(px(is(162.0)))
                                    .child(
                                        // No panel, no rim: the page sits on the
                                        // aurora. A blurred slab used to darken
                                        // everything below the header line, which
                                        // read as a seam once the header was gone.
                                        div()
                                            .relative()
                                            .p(px(22.0))
                                            .child(
                                                // A short, cheap transition keeps
                                                // tab changes from snapping.
                                                div()
                                                    .relative()
                                                    .child(page)
                                                    .with_animation(
                                                        ("page-in", self.tab as usize),
                                                        Animation::new(Duration::from_millis(
                                                            190,
                                                        ))
                                                        .with_easing(|t| {
                                                            1.0 - (1.0 - t).powi(3)
                                                        }),
                                                        |el, t| {
                                                            el.opacity(0.35 + 0.65 * t)
                                                                .top(px((1.0 - t) * 10.0))
                                                        },
                                                    ),
                                            ),
                                    ),
                            ),
                    ),
            )
            .child(
                div()
                    .absolute()
                    .left(px(0.0))
                    .right(px(0.0))
                    .bottom(px(is(24.0)))
                    .child(dock),
            )
            .child(setup_banner)
            .child(connecting)
            .child(picker)
            .child(toast)
            .into_any_element()
    }
}
