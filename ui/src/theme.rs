//! Visual language for the shell.
//!
//! Every colour the shell paints comes from a semantic `Role`. Built-in themes
//! and user themes use the same role map, so changing a theme never requires
//! rebuilding individual components. The old accent-only palettes are migrated
//! into complete themes; `ui.palette` remains readable for older settings files.

use std::collections::BTreeMap;
use std::sync::{OnceLock, RwLock};

use gpui::{px, rgb, rgba, FontWeight, Pixels, Rgba};
use serde::{Deserialize, Serialize};

pub const UI_FONT: &str = "Inter";
pub const MONO_FONT: &str = "JetBrains Mono";
/// Windows icon font for the dock glyphs. Shipped with Windows 10 and 11.
pub const ICON_FONT: &str = "Segoe MDL2 Assets";

pub const CUSTOM_THEME_SCHEMA: u32 = 1;

// ---------------------------------------------------------------------------
// Semantic roles
// ---------------------------------------------------------------------------

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum Role {
    // Application surfaces.
    Bg,
    BgDeep,
    Panel,
    PanelStrong,
    Elevated,
    Dock,
    Submenu,
    Dialog,
    Field,
    // Text.
    Text,
    TextDim,
    TextMuted,
    TextDisabled,
    TextInverse,
    // Accents.
    Accent,
    AccentSecondary,
    AccentDeep,
    AccentFg,
    AccentHover,
    AccentPressed,
    SelectedBg,
    SelectedFg,
    // Borders and separators.
    Border,
    BorderSoft,
    Separator,
    FocusBorder,
    // Interaction states.
    HoverBg,
    PressedBg,
    DisabledBg,
    FocusIndicator,
    // Status.
    Success,
    Warning,
    Error,
    Info,
    // Backdrop.
    Wash,
    Aurora1,
    Aurora2,
    Aurora3,
    Aurora4,
    Aurora5,
    Aurora6,
}

impl Role {
    pub const fn key(self) -> &'static str {
        match self {
            Role::Bg => "bg",
            Role::BgDeep => "bg_deep",
            Role::Panel => "panel",
            Role::PanelStrong => "panel_strong",
            Role::Elevated => "elevated",
            Role::Dock => "dock",
            Role::Submenu => "submenu",
            Role::Dialog => "dialog",
            Role::Field => "field",
            Role::Text => "text",
            Role::TextDim => "text_dim",
            Role::TextMuted => "text_muted",
            Role::TextDisabled => "text_disabled",
            Role::TextInverse => "text_inverse",
            Role::Accent => "accent",
            Role::AccentSecondary => "accent_secondary",
            Role::AccentDeep => "accent_deep",
            Role::AccentFg => "accent_fg",
            Role::AccentHover => "accent_hover",
            Role::AccentPressed => "accent_pressed",
            Role::SelectedBg => "selected_bg",
            Role::SelectedFg => "selected_fg",
            Role::Border => "border",
            Role::BorderSoft => "border_soft",
            Role::Separator => "separator",
            Role::FocusBorder => "focus_border",
            Role::HoverBg => "hover_bg",
            Role::PressedBg => "pressed_bg",
            Role::DisabledBg => "disabled_bg",
            Role::FocusIndicator => "focus_indicator",
            Role::Success => "success",
            Role::Warning => "warning",
            Role::Error => "error",
            Role::Info => "info",
            Role::Wash => "wash",
            Role::Aurora1 => "aurora_1",
            Role::Aurora2 => "aurora_2",
            Role::Aurora3 => "aurora_3",
            Role::Aurora4 => "aurora_4",
            Role::Aurora5 => "aurora_5",
            Role::Aurora6 => "aurora_6",
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            Role::Bg => "Main background",
            Role::BgDeep => "Deep background",
            Role::Panel => "Panel surface",
            Role::PanelStrong => "Secondary panel",
            Role::Elevated => "Elevated surface",
            Role::Dock => "Navigation Dock",
            Role::Submenu => "Submenu background",
            Role::Dialog => "Dialog / modal",
            Role::Field => "Input / field",
            Role::Text => "Primary text",
            Role::TextDim => "Secondary text",
            Role::TextMuted => "Muted text",
            Role::TextDisabled => "Disabled text",
            Role::TextInverse => "Inverse text",
            Role::Accent => "Primary accent",
            Role::AccentSecondary => "Secondary accent",
            Role::AccentDeep => "Deep accent",
            Role::AccentFg => "Accent foreground",
            Role::AccentHover => "Accent hover",
            Role::AccentPressed => "Accent pressed",
            Role::SelectedBg => "Selected background",
            Role::SelectedFg => "Selected foreground",
            Role::Border => "Primary border",
            Role::BorderSoft => "Secondary border",
            Role::Separator => "Subtle separator",
            Role::FocusBorder => "Focus border",
            Role::HoverBg => "Hover background",
            Role::PressedBg => "Pressed background",
            Role::DisabledBg => "Disabled background",
            Role::FocusIndicator => "Focus indicator",
            Role::Success => "Success",
            Role::Warning => "Warning",
            Role::Error => "Error",
            Role::Info => "Information",
            Role::Wash => "Backdrop wash",
            Role::Aurora1 => "Aurora colour 1",
            Role::Aurora2 => "Aurora colour 2",
            Role::Aurora3 => "Aurora colour 3",
            Role::Aurora4 => "Aurora colour 4",
            Role::Aurora5 => "Aurora colour 5",
            Role::Aurora6 => "Aurora colour 6",
        }
    }

    /// Only roles that paint translucent layers expose an alpha control.
    pub const fn supports_alpha(self) -> bool {
        matches!(
            self,
            Role::Panel
                | Role::PanelStrong
                | Role::Elevated
                | Role::Dock
                | Role::Submenu
                | Role::Dialog
                | Role::Field
                | Role::Border
                | Role::BorderSoft
                | Role::Separator
                | Role::FocusBorder
                | Role::HoverBg
                | Role::PressedBg
                | Role::DisabledBg
                | Role::SelectedBg
                | Role::FocusIndicator
                | Role::Wash
                | Role::Aurora1
                | Role::Aurora2
                | Role::Aurora3
                | Role::Aurora4
                | Role::Aurora5
                | Role::Aurora6
        )
    }

    pub const fn is_text(self) -> bool {
        matches!(
            self,
            Role::Text
                | Role::TextDim
                | Role::TextMuted
                | Role::TextDisabled
                | Role::TextInverse
                | Role::AccentFg
                | Role::SelectedFg
        )
    }
}

const SURFACE_ROLES: &[Role] = &[
    Role::Bg,
    Role::BgDeep,
    Role::Panel,
    Role::PanelStrong,
    Role::Elevated,
    Role::Dock,
    Role::Submenu,
    Role::Dialog,
    Role::Field,
];
const TEXT_ROLES: &[Role] = &[
    Role::Text,
    Role::TextDim,
    Role::TextMuted,
    Role::TextDisabled,
    Role::TextInverse,
];
const ACCENT_ROLES: &[Role] = &[
    Role::Accent,
    Role::AccentSecondary,
    Role::AccentDeep,
    Role::AccentFg,
    Role::AccentHover,
    Role::AccentPressed,
    Role::SelectedBg,
    Role::SelectedFg,
];
const BORDER_ROLES: &[Role] = &[
    Role::Border,
    Role::BorderSoft,
    Role::Separator,
    Role::FocusBorder,
];
const INTERACTION_ROLES: &[Role] = &[
    Role::HoverBg,
    Role::PressedBg,
    Role::DisabledBg,
    Role::FocusIndicator,
];
const STATUS_ROLES: &[Role] = &[Role::Success, Role::Warning, Role::Error, Role::Info];
const BACKDROP_ROLES: &[Role] = &[
    Role::Wash,
    Role::Aurora1,
    Role::Aurora2,
    Role::Aurora3,
    Role::Aurora4,
    Role::Aurora5,
    Role::Aurora6,
];

pub const ROLE_GROUPS: &[(&str, &[Role])] = &[
    ("Application surfaces", SURFACE_ROLES),
    ("Text", TEXT_ROLES),
    ("Accents", ACCENT_ROLES),
    ("Borders and separators", BORDER_ROLES),
    ("Interaction states", INTERACTION_ROLES),
    ("Status", STATUS_ROLES),
    ("Aurora backdrop", BACKDROP_ROLES),
];

pub fn all_roles() -> impl Iterator<Item = Role> {
    ROLE_GROUPS
        .iter()
        .flat_map(|(_, roles)| roles.iter().copied())
}

// ---------------------------------------------------------------------------
// Colour helpers
// ---------------------------------------------------------------------------

pub const fn pack(rgb: u32, alpha: u8) -> u32 {
    ((rgb & 0x00FF_FFFF) << 8) | alpha as u32
}

pub const fn rgb_of(packed: u32) -> u32 {
    (packed >> 8) & 0x00FF_FFFF
}

pub const fn alpha_of(packed: u32) -> u8 {
    (packed & 0xFF) as u8
}

pub fn hex(packed: u32) -> String {
    if alpha_of(packed) == 0xFF {
        format!("#{:06X}", rgb_of(packed))
    } else {
        format!("#{:06X}{:02X}", rgb_of(packed), alpha_of(packed))
    }
}

/// Accepts `#RRGGBB`, `RRGGBB`, `#RRGGBBAA` and `RRGGBBAA`.
pub fn parse_hex(text: &str) -> Option<u32> {
    let clean = text.trim().trim_start_matches('#');
    if !clean.chars().all(|c| c.is_ascii_hexdigit()) {
        return None;
    }
    match clean.len() {
        6 => u32::from_str_radix(clean, 16).ok().map(|rgb| pack(rgb, 0xFF)),
        8 => u32::from_str_radix(clean, 16).ok(),
        _ => None,
    }
}

pub fn with_alpha(packed: u32, alpha: u8) -> u32 {
    (packed & 0xFFFF_FF00) | alpha as u32
}

fn channel(packed: u32, shift: u32) -> u8 {
    ((rgb_of(packed) >> shift) & 0xFF) as u8
}

pub fn channel_value(packed: u32, channel_index: usize) -> u8 {
    match channel_index {
        0 => channel(packed, 16),
        1 => channel(packed, 8),
        _ => channel(packed, 0),
    }
}

pub fn with_channel(packed: u32, channel_index: usize, value: u8) -> u32 {
    let mut rgb = rgb_of(packed);
    let shift = match channel_index {
        0 => 16,
        1 => 8,
        _ => 0,
    };
    rgb = (rgb & !(0xFF << shift)) | (value as u32) << shift;
    pack(rgb, alpha_of(packed))
}

fn blend(fg: u32, bg: u32) -> u32 {
    let a = alpha_of(fg) as f32 / 255.0;
    let fg_rgb = rgb_of(fg);
    let bg_rgb = rgb_of(bg);
    let c = |shift: u32| {
        let f = ((fg_rgb >> shift) & 0xFF) as f32;
        let b = ((bg_rgb >> shift) & 0xFF) as f32;
        ((f * a + b * (1.0 - a)).round() as u32) << shift
    };
    pack(c(16) | c(8) | c(0), 0xFF)
}

fn luminance(packed: u32) -> f32 {
    let rgb = rgb_of(packed);
    let c = |shift: u32| {
        let value = ((rgb >> shift) & 0xFF) as f32 / 255.0;
        if value <= 0.04045 {
            value / 12.92
        } else {
            ((value + 0.055) / 1.055).powf(2.4)
        }
    };
    0.2126 * c(16) + 0.7152 * c(8) + 0.0722 * c(0)
}

/// WCAG contrast ratio. Translucent foregrounds are composited over `bg`;
/// translucent backgrounds are first flattened over `under`.
pub fn contrast_ratio_over(fg: u32, bg: u32, under: u32) -> f32 {
    let bg = blend(bg, under);
    let fg = blend(fg, bg);
    let l1 = luminance(fg);
    let l2 = luminance(bg);
    let (light, dark) = if l1 >= l2 { (l1, l2) } else { (l2, l1) };
    (light + 0.05) / (dark + 0.05)
}

pub fn contrast_ratio(fg: u32, bg: u32) -> f32 {
    contrast_ratio_over(fg, bg, pack(0x000000, 0xFF))
}

/// White or near-black, whichever is readable on `bg`.
pub fn readable_text(bg: u32) -> u32 {
    let white = pack(0xFFFFFF, 0xFF);
    let dark = pack(0x0A0A12, 0xFF);
    if contrast_ratio(white, bg) >= contrast_ratio(dark, bg) {
        white
    } else {
        dark
    }
}

fn mix(a: u32, b: u32, t: f32) -> u32 {
    let t = t.clamp(0.0, 1.0);
    let a = rgb_of(a);
    let b = rgb_of(b);
    let c = |shift: u32| {
        let x = ((a >> shift) & 0xFF) as f32;
        let y = ((b >> shift) & 0xFF) as f32;
        ((x + (y - x) * t).round() as u32) << shift
    };
    c(16) | c(8) | c(0)
}

pub fn lighten(packed: u32, amount: f32) -> u32 {
    pack(mix(packed, 0xFFFFFF, amount), alpha_of(packed))
}

pub fn darken(packed: u32, amount: f32) -> u32 {
    pack(mix(packed, 0x000000, amount), alpha_of(packed))
}

// ---------------------------------------------------------------------------
// Theme data
// ---------------------------------------------------------------------------

#[derive(Clone, Debug)]
pub struct Theme {
    pub id: String,
    pub name: String,
    pub builtin: bool,
    colors: BTreeMap<Role, u32>,
}

impl PartialEq for Theme {
    fn eq(&self, other: &Self) -> bool {
        self.id == other.id && self.name == other.name && self.colors == other.colors
    }
}

impl Theme {
    pub fn color(&self, role: Role) -> u32 {
        self.colors.get(&role).copied().unwrap_or_else(|| pack(0x000000, 0xFF))
    }

    pub fn rgb(&self, role: Role) -> u32 {
        rgb_of(self.color(role))
    }

    pub fn alpha(&self, role: Role) -> u8 {
        alpha_of(self.color(role))
    }

    pub fn set(&mut self, role: Role, packed: u32) {
        self.colors.insert(role, packed);
    }

    pub fn set_rgb(&mut self, role: Role, rgb: u32, alpha: u8) {
        self.colors.insert(role, pack(rgb, alpha));
    }

    pub fn reset_role(&mut self, role: Role, from: &Theme) {
        self.colors.insert(role, from.color(role));
    }

    pub fn is_dark(&self) -> bool {
        luminance(self.color(Role::Bg)) < 0.35
    }

    fn complete_from(mut self, base: &Theme) -> Self {
        for role in all_roles() {
            self.colors.entry(role).or_insert_with(|| base.color(role));
        }
        self
    }
}

impl Default for Theme {
    fn default() -> Self {
        builtins()
            .first()
            .cloned()
            .unwrap_or_else(|| Builder::dark("aurora", "Aurora", 0x8B5CF6).build())
    }
}

struct Builder {
    id: String,
    name: String,
    colors: BTreeMap<Role, u32>,
}

impl Builder {
    fn dark(id: &str, name: &str, accent: u32) -> Self {
        let accent_fg = readable_text(pack(accent, 0xFF));
        let mut colors = BTreeMap::new();
        let mut put = |role: Role, rgb: u32, alpha: u8| {
            colors.insert(role, pack(rgb, alpha));
        };
        put(Role::Bg, 0x07070D, 0xFF);
        put(Role::BgDeep, 0x050509, 0xFF);
        put(Role::Panel, 0xFFFFFF, 0x08);
        put(Role::PanelStrong, 0xFFFFFF, 0x10);
        put(Role::Elevated, 0x1D1D2D, 0xF2);
        put(Role::Dock, 0x15151F, 0xE6);
        put(Role::Submenu, 0x12121F, 0xF5);
        put(Role::Dialog, 0x0C0C16, 0xFA);
        put(Role::Field, 0x000000, 0x59);
        put(Role::Text, 0xF4F4FA, 0xFF);
        put(Role::TextDim, 0xA6A6BD, 0xFF);
        put(Role::TextMuted, 0x6C6C85, 0xFF);
        put(Role::TextDisabled, 0x4A4A5E, 0xFF);
        put(Role::TextInverse, 0x0A0A12, 0xFF);
        put(Role::Accent, accent, 0xFF);
        put(Role::AccentSecondary, 0xF472B6, 0xFF);
        put(Role::AccentDeep, 0x4F46E5, 0xFF);
        put(Role::AccentFg, rgb_of(accent_fg), 0xFF);
        put(Role::AccentHover, rgb_of(lighten(pack(accent, 0xFF), 0.18)), 0xFF);
        put(Role::AccentPressed, rgb_of(darken(pack(accent, 0xFF), 0.18)), 0xFF);
        put(Role::SelectedBg, accent, 0x33);
        put(Role::SelectedFg, rgb_of(accent_fg), 0xFF);
        put(Role::Border, 0xFFFFFF, 0x14);
        put(Role::BorderSoft, 0xFFFFFF, 0x0A);
        put(Role::Separator, 0xFFFFFF, 0x0F);
        put(Role::FocusBorder, accent, 0xCC);
        put(Role::HoverBg, 0xFFFFFF, 0x0D);
        put(Role::PressedBg, 0xFFFFFF, 0x1A);
        put(Role::DisabledBg, 0xFFFFFF, 0x08);
        put(Role::FocusIndicator, accent, 0xFF);
        put(Role::Success, 0x34D399, 0xFF);
        put(Role::Warning, 0xFBBF24, 0xFF);
        put(Role::Error, 0xF87171, 0xFF);
        put(Role::Info, 0x38BDF8, 0xFF);
        put(Role::Wash, 0x160B33, 0xFF);
        put(Role::Aurora1, 0x7C3AED, 0xFF);
        put(Role::Aurora2, 0x4F46E5, 0xFF);
        put(Role::Aurora3, 0xDB2777, 0xFF);
        put(Role::Aurora4, 0x0891B2, 0xFF);
        put(Role::Aurora5, 0xA855F7, 0xFF);
        put(Role::Aurora6, 0x6D28D9, 0xFF);
        Self {
            id: id.to_string(),
            name: name.to_string(),
            colors,
        }
    }

    fn light(id: &str, name: &str, accent: u32) -> Self {
        let accent_fg = readable_text(pack(accent, 0xFF));
        let mut colors = BTreeMap::new();
        let mut put = |role: Role, rgb: u32, alpha: u8| {
            colors.insert(role, pack(rgb, alpha));
        };
        put(Role::Bg, 0xEEF2F8, 0xFF);
        put(Role::BgDeep, 0xE2E8F0, 0xFF);
        put(Role::Panel, 0xFFFFFF, 0xB8);
        put(Role::PanelStrong, 0xFFFFFF, 0xD0);
        put(Role::Elevated, 0xFFFFFF, 0xF2);
        put(Role::Dock, 0xFFFFFF, 0xF0);
        put(Role::Submenu, 0xFFFFFF, 0xF7);
        put(Role::Dialog, 0xFFFFFF, 0xFF);
        put(Role::Field, 0x0F172A, 0x0A);
        put(Role::Text, 0x111827, 0xFF);
        put(Role::TextDim, 0x4B5563, 0xFF);
        put(Role::TextMuted, 0x6B7280, 0xFF);
        put(Role::TextDisabled, 0x9CA3AF, 0xFF);
        put(Role::TextInverse, 0xF8FAFC, 0xFF);
        put(Role::Accent, accent, 0xFF);
        put(Role::AccentSecondary, 0x0891B2, 0xFF);
        put(Role::AccentDeep, 0x1D4ED8, 0xFF);
        put(Role::AccentFg, rgb_of(accent_fg), 0xFF);
        put(Role::AccentHover, rgb_of(lighten(pack(accent, 0xFF), 0.18)), 0xFF);
        put(Role::AccentPressed, rgb_of(darken(pack(accent, 0xFF), 0.18)), 0xFF);
        put(Role::SelectedBg, accent, 0x33);
        put(Role::SelectedFg, 0x111827, 0xFF);
        put(Role::Border, 0x0F172A, 0x1A);
        put(Role::BorderSoft, 0x0F172A, 0x0F);
        put(Role::Separator, 0x0F172A, 0x12);
        put(Role::FocusBorder, accent, 0xCC);
        put(Role::HoverBg, 0x0F172A, 0x0A);
        put(Role::PressedBg, 0x0F172A, 0x14);
        put(Role::DisabledBg, 0x0F172A, 0x08);
        put(Role::FocusIndicator, accent, 0xFF);
        put(Role::Success, 0x047857, 0xFF);
        put(Role::Warning, 0xB45309, 0xFF);
        put(Role::Error, 0xB91C1C, 0xFF);
        put(Role::Info, 0x0369A1, 0xFF);
        put(Role::Wash, 0xDBEAFE, 0xFF);
        put(Role::Aurora1, 0x93C5FD, 0xFF);
        put(Role::Aurora2, 0x60A5FA, 0xFF);
        put(Role::Aurora3, 0xA78BFA, 0xFF);
        put(Role::Aurora4, 0x67E8F9, 0xFF);
        put(Role::Aurora5, 0xC4B5FD, 0xFF);
        put(Role::Aurora6, 0xBFDBFE, 0xFF);
        Self {
            id: id.to_string(),
            name: name.to_string(),
            colors,
        }
    }

    fn set(mut self, role: Role, rgb: u32, alpha: u8) -> Self {
        self.colors.insert(role, pack(rgb, alpha));
        self
    }

    fn accent_pair(mut self, secondary: u32, deep: u32) -> Self {
        self.colors.insert(Role::AccentSecondary, pack(secondary, 0xFF));
        self.colors.insert(Role::AccentDeep, pack(deep, 0xFF));
        self
    }

    fn wash(mut self, wash: u32, aurora: [u32; 6]) -> Self {
        self.colors.insert(Role::Wash, pack(wash, 0xFF));
        self.colors.insert(Role::Aurora1, pack(aurora[0], 0xFF));
        self.colors.insert(Role::Aurora2, pack(aurora[1], 0xFF));
        self.colors.insert(Role::Aurora3, pack(aurora[2], 0xFF));
        self.colors.insert(Role::Aurora4, pack(aurora[3], 0xFF));
        self.colors.insert(Role::Aurora5, pack(aurora[4], 0xFF));
        self.colors.insert(Role::Aurora6, pack(aurora[5], 0xFF));
        self
    }

    fn build(self) -> Theme {
        let mut theme = Theme {
            id: self.id,
            name: self.name,
            builtin: true,
            colors: self.colors,
        };
        theme = theme.complete_from(&Theme::default_fallback());
        theme
    }
}

impl Theme {
    fn default_fallback() -> Theme {
        // A fixed dark base used only to fill missing custom tokens. It must not
        // call `builtins()` (that would recurse while the built-in list is built).
        let mut colors = BTreeMap::new();
        let mut put = |role: Role, rgb: u32, alpha: u8| {
            colors.insert(role, pack(rgb, alpha));
        };
        put(Role::Bg, 0x07070D, 0xFF);
        put(Role::BgDeep, 0x050509, 0xFF);
        put(Role::Panel, 0xFFFFFF, 0x08);
        put(Role::PanelStrong, 0xFFFFFF, 0x10);
        put(Role::Elevated, 0x1D1D2D, 0xF2);
        put(Role::Dock, 0x15151F, 0xE6);
        put(Role::Submenu, 0x12121F, 0xF5);
        put(Role::Dialog, 0x0C0C16, 0xFA);
        put(Role::Field, 0x000000, 0x59);
        put(Role::Text, 0xF4F4FA, 0xFF);
        put(Role::TextDim, 0xA6A6BD, 0xFF);
        put(Role::TextMuted, 0x6C6C85, 0xFF);
        put(Role::TextDisabled, 0x4A4A5E, 0xFF);
        put(Role::TextInverse, 0x0A0A12, 0xFF);
        put(Role::Accent, 0x8B5CF6, 0xFF);
        put(Role::AccentSecondary, 0xF472B6, 0xFF);
        put(Role::AccentDeep, 0x4F46E5, 0xFF);
        put(Role::AccentFg, 0xFFFFFF, 0xFF);
        put(Role::AccentHover, 0xA78BFA, 0xFF);
        put(Role::AccentPressed, 0x6D28D9, 0xFF);
        put(Role::SelectedBg, 0x8B5CF6, 0x33);
        put(Role::SelectedFg, 0xFFFFFF, 0xFF);
        put(Role::Border, 0xFFFFFF, 0x14);
        put(Role::BorderSoft, 0xFFFFFF, 0x0A);
        put(Role::Separator, 0xFFFFFF, 0x0F);
        put(Role::FocusBorder, 0x8B5CF6, 0xCC);
        put(Role::HoverBg, 0xFFFFFF, 0x0D);
        put(Role::PressedBg, 0xFFFFFF, 0x1A);
        put(Role::DisabledBg, 0xFFFFFF, 0x08);
        put(Role::FocusIndicator, 0x8B5CF6, 0xFF);
        put(Role::Success, 0x34D399, 0xFF);
        put(Role::Warning, 0xFBBF24, 0xFF);
        put(Role::Error, 0xF87171, 0xFF);
        put(Role::Info, 0x38BDF8, 0xFF);
        put(Role::Wash, 0x160B33, 0xFF);
        put(Role::Aurora1, 0x7C3AED, 0xFF);
        put(Role::Aurora2, 0x4F46E5, 0xFF);
        put(Role::Aurora3, 0xDB2777, 0xFF);
        put(Role::Aurora4, 0x0891B2, 0xFF);
        put(Role::Aurora5, 0xA855F7, 0xFF);
        put(Role::Aurora6, 0x6D28D9, 0xFF);
        Theme {
            id: "fallback".to_string(),
            name: "Fallback".to_string(),
            builtin: false,
            colors,
        }
    }
}

// ---------------------------------------------------------------------------
// Built-in collection
// ---------------------------------------------------------------------------

static BUILTINS: OnceLock<Vec<Theme>> = OnceLock::new();

pub fn builtins() -> &'static [Theme] {
    BUILTINS.get_or_init(|| {
        let midnight = Builder::dark("midnight", "Midnight", 0x818CF8)
            .accent_pair(0x22D3EE, 0x4F46E5)
            .wash(0x070B1A, [0x4338CA, 0x1D4ED8, 0x0E7490, 0x6D28D9, 0x2563EB, 0x312E81])
            .set(Role::Bg, 0x05070D, 0xFF)
            .set(Role::BgDeep, 0x030409, 0xFF)
            .set(Role::Panel, 0xFFFFFF, 0x08)
            .set(Role::PanelStrong, 0xFFFFFF, 0x10)
            .set(Role::Elevated, 0x1A2133, 0xF2)
            .set(Role::Dock, 0x101522, 0xE6)
            .set(Role::Submenu, 0x0D1220, 0xF5)
            .set(Role::Dialog, 0x0A0D16, 0xFA)
            .set(Role::Text, 0xE8EDF7, 0xFF)
            .set(Role::TextDim, 0x9AA7BD, 0xFF)
            .set(Role::TextMuted, 0x68758C, 0xFF)
            .set(Role::Border, 0xFFFFFF, 0x14)
            .build();

        let graphite = Builder::dark("graphite", "Graphite", 0x94A3B8)
            .accent_pair(0xCBD5E1, 0x475569)
            .wash(0x0D1420, [0x334155, 0x1E293B, 0x475569, 0x0EA5E9, 0x64748B, 0x0F172A])
            .set(Role::Bg, 0x0A0A0B, 0xFF)
            .set(Role::BgDeep, 0x060607, 0xFF)
            .set(Role::Panel, 0xFFFFFF, 0x08)
            .set(Role::PanelStrong, 0xFFFFFF, 0x10)
            .set(Role::Elevated, 0x252528, 0xF2)
            .set(Role::Dock, 0x18181B, 0xE6)
            .set(Role::Submenu, 0x151518, 0xF5)
            .set(Role::Dialog, 0x141416, 0xFA)
            .set(Role::Text, 0xEDEDEF, 0xFF)
            .set(Role::TextDim, 0xA1A1A8, 0xFF)
            .set(Role::TextMuted, 0x6B6B73, 0xFF)
            .set(Role::Border, 0xFFFFFF, 0x16)
            .build();

        let obsidian = Builder::dark("obsidian", "Obsidian", 0x22D3EE)
            .accent_pair(0xA78BFA, 0x0E7490)
            .wash(0x02070A, [0x0891B2, 0x0E7490, 0x1E293B, 0x6D28D9, 0x155E75, 0x020617])
            .set(Role::Bg, 0x020204, 0xFF)
            .set(Role::BgDeep, 0x000000, 0xFF)
            .set(Role::Panel, 0xFFFFFF, 0x08)
            .set(Role::PanelStrong, 0xFFFFFF, 0x10)
            .set(Role::Elevated, 0x181822, 0xF2)
            .set(Role::Dock, 0x0B0B12, 0xE6)
            .set(Role::Submenu, 0x090910, 0xF5)
            .set(Role::Dialog, 0x08080C, 0xFA)
            .set(Role::Text, 0xF7F7FB, 0xFF)
            .set(Role::TextDim, 0xA0A0B0, 0xFF)
            .set(Role::TextMuted, 0x626274, 0xFF)
            .set(Role::Border, 0xFFFFFF, 0x12)
            .build();

        let arctic = Builder::light("arctic", "Arctic", 0x2563EB)
            .accent_pair(0x0891B2, 0x1D4ED8)
            .wash(0xDBEAFE, [0x93C5FD, 0x60A5FA, 0xA78BFA, 0x67E8F9, 0xC4B5FD, 0xBFDBFE])
            .set(Role::Bg, 0xEEF2F8, 0xFF)
            .set(Role::BgDeep, 0xE2E8F0, 0xFF)
            .set(Role::Panel, 0xFFFFFF, 0xB8)
            .set(Role::PanelStrong, 0xF8FAFC, 0xD0)
            .set(Role::Elevated, 0xFFFFFF, 0xF2)
            .set(Role::Dock, 0xFFFFFF, 0xF0)
            .set(Role::Submenu, 0xFFFFFF, 0xF7)
            .set(Role::Dialog, 0xFFFFFF, 0xFF)
            .set(Role::Field, 0x0F172A, 0x0A)
            .set(Role::Text, 0x111827, 0xFF)
            .set(Role::TextDim, 0x374151, 0xFF)
            .set(Role::TextMuted, 0x5B6573, 0xFF)
            .set(Role::TextDisabled, 0x8A94A3, 0xFF)
            .set(Role::Border, 0x0F172A, 0x24)
            .set(Role::BorderSoft, 0x0F172A, 0x14)
            .set(Role::Separator, 0x0F172A, 0x18)
            .set(Role::HoverBg, 0x0F172A, 0x0C)
            .set(Role::PressedBg, 0x0F172A, 0x18)
            .set(Role::DisabledBg, 0x0F172A, 0x0A)
            .build();

        let ocean = Builder::dark("ocean", "Ocean", 0x3B82F6)
            .accent_pair(0x22D3EE, 0x1D4ED8)
            .wash(0x0B1A3A, [0x1D4ED8, 0x0369A1, 0x0EA5E9, 0x22D3EE, 0x2563EB, 0x1E3A8A])
            .build();
        let emerald = Builder::dark("emerald", "Emerald", 0x10B981)
            .accent_pair(0x5EEAD4, 0x047857)
            .wash(0x06251D, [0x059669, 0x047857, 0x0D9488, 0x22D3EE, 0x34D399, 0x065F46])
            .build();
        let crimson = Builder::dark("crimson", "Crimson", 0xEF4444)
            .accent_pair(0xFB7185, 0xB91C1C)
            .wash(0x2A0A0A, [0xDC2626, 0x991B1B, 0xE11D48, 0xF97316, 0xFB7185, 0x7F1D1D])
            .build();
        let violet = Builder::dark("violet", "Violet", 0xA855F7)
            .accent_pair(0xE879F9, 0x7E22CE)
            .wash(0x1E0A33, [0x7E22CE, 0x6D28D9, 0xDB2777, 0xA855F7, 0xC084FC, 0x4C1D95])
            .build();
        let ember = Builder::dark("ember", "Ember", 0xF97316)
            .accent_pair(0xFBBF24, 0xC2410C)
            .wash(0x2A1005, [0xEA580C, 0xC2410C, 0xDC2626, 0xF59E0B, 0xFB923C, 0x9A3412])
            .build();
        let rose = Builder::dark("rose", "Rose", 0xEC4899)
            .accent_pair(0xF9A8D4, 0xBE185D)
            .wash(0x2A0A1A, [0xDB2777, 0xBE185D, 0xE11D48, 0xF472B6, 0xEC4899, 0x831843])
            .build();
        let cobalt = Builder::dark("cobalt", "Cobalt", 0x60A5FA)
            .accent_pair(0x818CF8, 0x1E40AF)
            .wash(0x06122B, [0x1E40AF, 0x1D4ED8, 0x0E7490, 0x2563EB, 0x60A5FA, 0x172554])
            .set(Role::Bg, 0x050A14, 0xFF)
            .set(Role::BgDeep, 0x03060D, 0xFF)
            .set(Role::Dock, 0x0A1424, 0xE6)
            .set(Role::Submenu, 0x081120, 0xF5)
            .set(Role::Dialog, 0x0A1424, 0xFA)
            .build();
        let sage = Builder::dark("sage", "Sage", 0x86EFAC)
            .accent_pair(0x5EEAD4, 0x166534)
            .wash(0x0B1A14, [0x166534, 0x047857, 0x0F766E, 0x34D399, 0x86EFAC, 0x052E1B])
            .set(Role::Bg, 0x080D0A, 0xFF)
            .set(Role::BgDeep, 0x050806, 0xFF)
            .set(Role::Text, 0xEEF5F0, 0xFF)
            .set(Role::TextDim, 0xA3B5AA, 0xFF)
            .set(Role::TextMuted, 0x6C8074, 0xFF)
            .set(Role::Dock, 0x0D1712, 0xE6)
            .set(Role::Submenu, 0x0A130F, 0xF5)
            .set(Role::Dialog, 0x0D1712, 0xFA)
            .build();
        let sandstone = Builder::light("sandstone", "Sandstone", 0xC2410C)
            .accent_pair(0xD97706, 0x9A3412)
            .wash(0xF5E9D7, [0xE7C9A9, 0xD6B48C, 0xF1D8B5, 0xE9B98A, 0xD9A574, 0xF7EBDC])
            .set(Role::Bg, 0xF7F3EC, 0xFF)
            .set(Role::BgDeep, 0xEEE7DC, 0xFF)
            .set(Role::Panel, 0xFFFFFF, 0xB8)
            .set(Role::PanelStrong, 0xFFFBF5, 0xD0)
            .set(Role::Elevated, 0xFFFFFF, 0xF2)
            .set(Role::Dock, 0xFFFBF5, 0xF0)
            .set(Role::Submenu, 0xFFFBF5, 0xF7)
            .set(Role::Dialog, 0xFFFFFC, 0xFF)
            .set(Role::Field, 0x5C3B20, 0x0C)
            .set(Role::Text, 0x241A12, 0xFF)
            .set(Role::TextDim, 0x5C3B20, 0xFF)
            .set(Role::TextMuted, 0x7A5A3C, 0xFF)
            .set(Role::TextDisabled, 0xA68A6F, 0xFF)
            .set(Role::Border, 0x5C3B20, 0x24)
            .set(Role::BorderSoft, 0x5C3B20, 0x14)
            .set(Role::Separator, 0x5C3B20, 0x18)
            .set(Role::HoverBg, 0x5C3B20, 0x0C)
            .set(Role::PressedBg, 0x5C3B20, 0x18)
            .set(Role::DisabledBg, 0x5C3B20, 0x0A)
            .build();
        let copper = Builder::dark("copper", "Copper", 0xD97706)
            .accent_pair(0xF59E0B, 0x92400E)
            .wash(0x1F1207, [0x92400E, 0x78350F, 0xB45309, 0xD97706, 0xF59E0B, 0x451A03])
            .set(Role::Bg, 0x0D0A08, 0xFF)
            .set(Role::BgDeep, 0x080605, 0xFF)
            .set(Role::Text, 0xF5EDE4, 0xFF)
            .set(Role::TextDim, 0xBDAE9F, 0xFF)
            .set(Role::TextMuted, 0x8A7A6A, 0xFF)
            .set(Role::Dock, 0x17110D, 0xE6)
            .set(Role::Submenu, 0x130E0A, 0xF5)
            .set(Role::Dialog, 0x17110D, 0xFA)
            .build();
        let aurora = Builder::dark("aurora", "Aurora", 0x8B5CF6)
            .accent_pair(0xF472B6, 0x4F46E5)
            .wash(0x160B33, [0x7C3AED, 0x4F46E5, 0xDB2777, 0x0891B2, 0xA855F7, 0x6D28D9])
            .build();

        vec![
            aurora, midnight, graphite, obsidian, arctic, ocean, emerald, crimson, violet, ember,
            rose, cobalt, sage, sandstone, copper,
        ]
    })
}

pub fn builtin(id: &str) -> Option<&'static Theme> {
    builtins().iter().find(|theme| theme.id == id)
}

pub fn builtin_index(id: &str) -> Option<usize> {
    builtins().iter().position(|theme| theme.id == id)
}

/// The six accent-only palettes in the pre-4.4 shell used this order. Keep the
/// mapping when reading `ui.palette` so an existing installation does not jump
/// to a different theme after upgrading.
const LEGACY_PALETTE_IDS: [&str; 6] = [
    "aurora", "ocean", "emerald", "ember", "rose", "graphite",
];

pub fn legacy_palette_id(index: i64) -> Option<&'static str> {
    LEGACY_PALETTE_IDS.get(index.max(0) as usize).copied()
}

pub fn legacy_palette_index(id: &str) -> Option<usize> {
    LEGACY_PALETTE_IDS.iter().position(|candidate| *candidate == id)
}

/// Resolve the saved selection. An empty or invalid id falls back to the old
/// integer `ui.palette`, then to Aurora. This is the migration path for users
/// upgrading from the six accent-only palettes.
pub fn resolve_active(active_id: &str, legacy_palette: i64, custom: &[Theme]) -> Theme {
    if let Some(theme) = custom.iter().find(|theme| theme.id == active_id) {
        return theme.clone();
    }
    if let Some(theme) = builtin(active_id) {
        return theme.clone();
    }
    if let Some(theme) = legacy_palette_id(legacy_palette).and_then(builtin) {
        return theme.clone();
    }
    builtins().first().cloned().unwrap_or_default()
}

// ---------------------------------------------------------------------------
// Runtime theme
// ---------------------------------------------------------------------------

static CURRENT: OnceLock<RwLock<Theme>> = OnceLock::new();

fn current_lock() -> &'static RwLock<Theme> {
    CURRENT.get_or_init(|| RwLock::new(Theme::default()))
}

pub fn set_theme(theme: Theme) {
    if let Ok(mut current) = current_lock().write() {
        *current = theme;
    }
}

pub fn current() -> Theme {
    current_lock()
        .read()
        .map(|theme| theme.clone())
        .unwrap_or_default()
}

pub fn with_current<R>(f: impl FnOnce(&Theme) -> R) -> R {
    match current_lock().read() {
        Ok(theme) => f(&theme),
        Err(_) => f(&Theme::default()),
    }
}

pub fn color(role: Role) -> u32 {
    with_current(|theme| theme.color(role))
}

pub fn rgb_u32(role: Role) -> u32 {
    rgb_of(color(role))
}

pub fn rgba_role(role: Role) -> Rgba {
    rgba(color(role))
}

pub fn rgb_role(role: Role) -> Rgba {
    rgb(rgb_u32(role))
}

pub fn role_alpha(role: Role) -> u8 {
    alpha_of(color(role))
}

pub fn alpha_color(role: Role, alpha: u8) -> u32 {
    with_alpha(color(role), alpha)
}

// ---------------------------------------------------------------------------
// Compatibility accessors used by every page
// ---------------------------------------------------------------------------

pub fn bg_u32() -> u32 { rgb_u32(Role::Bg) }
pub fn bg() -> Rgba { rgb_role(Role::Bg) }
pub fn bg_packed() -> u32 { color(Role::Bg) }
pub fn bg_deep_u32() -> u32 { rgb_u32(Role::BgDeep) }
pub fn bg_deep() -> Rgba { rgb_role(Role::BgDeep) }
pub fn bg_deep_packed() -> u32 { color(Role::BgDeep) }
pub fn panel() -> Rgba { rgba_role(Role::Panel) }
pub fn panel_packed() -> u32 { color(Role::Panel) }
pub fn panel_strong() -> Rgba { rgba_role(Role::PanelStrong) }
pub fn panel_strong_packed() -> u32 { color(Role::PanelStrong) }
pub fn elevated() -> Rgba { rgba_role(Role::Elevated) }
pub fn dock() -> Rgba { rgba_role(Role::Dock) }
pub fn submenu() -> Rgba { rgba_role(Role::Submenu) }
pub fn dialog() -> Rgba { rgba_role(Role::Dialog) }
pub fn field() -> Rgba { rgba_role(Role::Field) }
pub fn field_packed() -> u32 { color(Role::Field) }
pub fn border() -> Rgba { rgba_role(Role::Border) }
pub fn border_packed() -> u32 { color(Role::Border) }
pub fn border_soft() -> Rgba { rgba_role(Role::BorderSoft) }
pub fn separator() -> Rgba { rgba_role(Role::Separator) }
pub fn focus_border() -> Rgba { rgba_role(Role::FocusBorder) }
pub fn hover_bg() -> Rgba { rgba_role(Role::HoverBg) }
pub fn hover_bg_packed() -> u32 { color(Role::HoverBg) }
pub fn pressed_bg() -> Rgba { rgba_role(Role::PressedBg) }
pub fn disabled_bg() -> Rgba { rgba_role(Role::DisabledBg) }
pub fn focus_indicator() -> Rgba { rgba_role(Role::FocusIndicator) }

pub fn text() -> Rgba { rgb_role(Role::Text) }
pub fn text_u32() -> u32 { rgb_u32(Role::Text) }
pub fn text_packed() -> u32 { color(Role::Text) }
pub fn dim() -> Rgba { rgb_role(Role::TextDim) }
pub fn dim_u32() -> u32 { rgb_u32(Role::TextDim) }
pub fn muted() -> Rgba { rgb_role(Role::TextMuted) }
pub fn muted_u32() -> u32 { rgb_u32(Role::TextMuted) }
pub fn disabled_text() -> Rgba { rgb_role(Role::TextDisabled) }
pub fn disabled_text_u32() -> u32 { rgb_u32(Role::TextDisabled) }
pub fn inverse() -> Rgba { rgb_role(Role::TextInverse) }

pub fn accent() -> Rgba { rgb_role(Role::Accent) }
pub fn accent_u32() -> u32 { rgb_u32(Role::Accent) }
pub fn accent_packed(alpha: u8) -> u32 { alpha_color(Role::Accent, alpha) }
pub fn accent_rgba(alpha: u8) -> Rgba { rgba(accent_packed(alpha)) }
pub fn accent_bright() -> Rgba { rgb_role(Role::AccentHover) }
pub fn accent_bright_u32() -> u32 { rgb_u32(Role::AccentHover) }
pub fn accent_bright_packed(alpha: u8) -> u32 { alpha_color(Role::AccentHover, alpha) }
pub fn accent_bright_rgba(alpha: u8) -> Rgba { rgba(accent_bright_packed(alpha)) }
pub fn accent_deep() -> Rgba { rgb_role(Role::AccentDeep) }
pub fn accent_deep_rgba(alpha: u8) -> Rgba { rgba(alpha_color(Role::AccentDeep, alpha)) }
pub fn accent_fg() -> Rgba { rgb_role(Role::AccentFg) }
pub fn accent_fg_u32() -> u32 { rgb_u32(Role::AccentFg) }
pub fn accent_hover_packed() -> u32 { color(Role::AccentHover) }
pub fn accent_hover() -> Rgba { rgba_role(Role::AccentHover) }
pub fn accent_pressed() -> Rgba { rgba_role(Role::AccentPressed) }
pub fn selected_bg() -> Rgba { rgba_role(Role::SelectedBg) }
pub fn selected_fg() -> Rgba { rgb_role(Role::SelectedFg) }
pub fn pink_u32() -> u32 { rgb_u32(Role::AccentSecondary) }
pub fn pink_rgba(alpha: u8) -> Rgba { rgba(alpha_color(Role::AccentSecondary, alpha)) }
pub fn cyan_u32() -> u32 { rgb_u32(Role::Info) }
pub fn cyan_rgba(alpha: u8) -> Rgba { rgba(alpha_color(Role::Info, alpha)) }

pub fn success_u32() -> u32 { rgb_u32(Role::Success) }
pub fn success() -> Rgba { rgb_role(Role::Success) }
pub fn warning_u32() -> u32 { rgb_u32(Role::Warning) }
pub fn warning() -> Rgba { rgb_role(Role::Warning) }
pub fn error_u32() -> u32 { rgb_u32(Role::Error) }
pub fn error() -> Rgba { rgb_role(Role::Error) }
pub fn info_u32() -> u32 { rgb_u32(Role::Info) }
pub fn info() -> Rgba { rgb_role(Role::Info) }

pub fn status_bg(role: Role, alpha: u8) -> Rgba {
    rgba(alpha_color(role, alpha))
}

/// Neutral foreground-tinted overlay. On a dark theme this is white; on a
/// light theme it is dark ink, so hover/border overlays stay visible.
pub fn ink_rgba(alpha: u8) -> Rgba {
    rgba(alpha_color(Role::Text, alpha))
}

pub fn ink_packed(alpha: u8) -> u32 {
    alpha_color(Role::Text, alpha)
}

pub fn accent_tint(alpha: u8) -> Rgba {
    rgba(alpha_color(Role::Accent, alpha))
}

pub fn wash() -> u32 { rgb_u32(Role::Wash) }
pub fn aurora_color(index: usize) -> u32 {
    let role = match index {
        0 => Role::Aurora1,
        1 => Role::Aurora2,
        2 => Role::Aurora3,
        3 => Role::Aurora4,
        4 => Role::Aurora5,
        _ => Role::Aurora6,
    };
    rgb_u32(role)
}

// ---------------------------------------------------------------------------
// Contrast checks
// ---------------------------------------------------------------------------

#[derive(Clone, Debug)]
pub struct ContrastCheck {
    pub label: &'static str,
    pub fg: Role,
    pub bg: Role,
    pub ratio: f32,
    pub suggested: u32,
}

pub fn contrast_checks(theme: &Theme) -> Vec<ContrastCheck> {
    let checks: &[(&str, Role, Role)] = &[
        ("Primary text on background", Role::Text, Role::Bg),
        ("Primary text on panel", Role::Text, Role::Panel),
        ("Secondary text on panel", Role::TextDim, Role::Panel),
        ("Muted text on panel", Role::TextMuted, Role::Panel),
        ("Accent text on accent", Role::AccentFg, Role::Accent),
        ("Selected text on selected background", Role::SelectedFg, Role::SelectedBg),
        ("Success on panel", Role::Success, Role::Panel),
        ("Warning on panel", Role::Warning, Role::Panel),
        ("Error on panel", Role::Error, Role::Panel),
        ("Information on panel", Role::Info, Role::Panel),
    ];
    checks
        .iter()
        .map(|(label, fg, bg)| {
            let bg_color = theme.color(*bg);
            let under = match bg {
                Role::Panel | Role::PanelStrong => theme.color(Role::Bg),
                Role::SelectedBg => theme.color(Role::Panel),
                _ => pack(0x000000, 0xFF),
            };
            let ratio = contrast_ratio_over(theme.color(*fg), bg_color, under);
            let flattened = blend(bg_color, under);
            ContrastCheck {
                label,
                fg: *fg,
                bg: *bg,
                ratio,
                suggested: readable_text(flattened),
            }
        })
        .collect()
}

pub fn contrast_warnings(theme: &Theme) -> Vec<ContrastCheck> {
    contrast_checks(theme)
        .into_iter()
        .filter(|check| check.ratio < 4.5)
        .collect()
}

// ---------------------------------------------------------------------------
// Custom theme persistence
// ---------------------------------------------------------------------------

#[derive(Serialize, Deserialize)]
struct ThemeFile {
    schema: u32,
    id: String,
    name: String,
    #[serde(default)]
    colors: BTreeMap<String, String>,
}

#[derive(Serialize, Deserialize)]
struct ThemeBundle {
    schema: u32,
    themes: Vec<ThemeFile>,
}

#[derive(Deserialize)]
#[serde(untagged)]
enum BundleIn {
    Bundle(ThemeBundle),
    List(Vec<ThemeFile>),
    Single(ThemeFile),
}

fn theme_to_file(theme: &Theme) -> ThemeFile {
    let mut colors = BTreeMap::new();
    for role in all_roles() {
        colors.insert(role.key().to_string(), hex(theme.color(role)));
    }
    ThemeFile {
        schema: CUSTOM_THEME_SCHEMA,
        id: theme.id.clone(),
        name: theme.name.clone(),
        colors,
    }
}

fn theme_from_file(file: ThemeFile, fallback: &Theme) -> Option<Theme> {
    if file.schema > CUSTOM_THEME_SCHEMA {
        return None;
    }
    let id = file.id.trim().to_string();
    if id.is_empty() || id.len() > 80 {
        return None;
    }
    if builtins().iter().any(|theme| theme.id == id) {
        // Imported/custom data must never shadow a built-in preset.
        return None;
    }
    let name = {
        let name = file.name.trim();
        if name.is_empty() {
            "Custom theme".to_string()
        } else {
            name.chars().take(48).collect()
        }
    };
    let mut theme = Theme {
        id,
        name,
        builtin: false,
        colors: BTreeMap::new(),
    };
    for (key, value) in file.colors {
        let Some(role) = all_roles().find(|role| role.key() == key) else {
            continue;
        };
        let Some(packed) = parse_hex(&value) else {
            continue;
        };
        theme.colors.insert(role, packed);
    }
    Some(theme.complete_from(fallback))
}

/// Encode only user themes; built-ins are never serialized into settings.
pub fn encode_custom_themes(themes: &[Theme]) -> String {
    let bundle = ThemeBundle {
        schema: CUSTOM_THEME_SCHEMA,
        themes: themes
            .iter()
            .filter(|theme| !theme.builtin)
            .map(theme_to_file)
            .collect(),
    };
    serde_json::to_string(&bundle).unwrap_or_default()
}

/// Decode a settings/export bundle. Invalid entries are skipped; missing roles
/// are filled from the default theme. Unknown future schemas are rejected.
pub fn decode_custom_themes(text: &str) -> Vec<Theme> {
    let text = text.trim();
    if text.is_empty() {
        return Vec::new();
    }
    let parsed: BundleIn = match serde_json::from_str(text) {
        Ok(value) => value,
        Err(_) => return Vec::new(),
    };
    let files = match parsed {
        BundleIn::Bundle(bundle) => {
            if bundle.schema > CUSTOM_THEME_SCHEMA {
                return Vec::new();
            }
            bundle.themes
        }
        BundleIn::List(list) => list,
        BundleIn::Single(single) => vec![single],
    };
    let fallback = builtins().first().cloned().unwrap_or_default();
    let mut out: Vec<Theme> = Vec::new();
    for file in files {
        let Some(theme) = theme_from_file(file, &fallback) else {
            continue;
        };
        if out.iter().any(|existing| existing.id == theme.id) {
            continue;
        }
        out.push(theme);
    }
    out
}

// ---------------------------------------------------------------------------
// Type scale (unchanged)
// ---------------------------------------------------------------------------

use std::sync::atomic::AtomicU32;

static TEXT_SCALE: AtomicU32 = AtomicU32::new(100);

pub fn set_text_scale(percent: i64) {
    TEXT_SCALE.store(percent.clamp(75, 150) as u32, Ordering::Relaxed);
}

use std::sync::atomic::Ordering;

pub fn sp(value: f32) -> Pixels {
    px(value * TEXT_SCALE.load(Ordering::Relaxed) as f32 / 100.0)
}

/// Fixed-geometry chrome such as the navigation dock follows the user's text
/// scale up to 125%, then stops. The dock keeps its reference dimensions while
/// its labels stay consistent with the rest of the shell.
pub fn sp_chrome(value: f32) -> Pixels {
    px(value * TEXT_SCALE.load(Ordering::Relaxed).min(125) as f32 / 100.0)
}

pub fn hero() -> Pixels { sp(40.0) }
pub fn h1() -> Pixels { sp(26.0) }
pub fn h2() -> Pixels { sp(20.0) }
pub fn h3() -> Pixels { sp(16.5) }
pub fn body() -> Pixels { sp(15.0) }
pub fn small() -> Pixels { sp(13.5) }
pub fn tiny() -> Pixels { sp(11.5) }
pub fn mono() -> Pixels { sp(13.0) }

pub const RADIUS: Pixels = px(16.0);
pub const RADIUS_SM: Pixels = px(10.0);

pub fn weight_semibold() -> FontWeight {
    FontWeight::SEMIBOLD
}

pub fn weight_medium() -> FontWeight {
    FontWeight::MEDIUM
}

/// Backdrop for an aurora blob: several concentric rings approximate a soft
/// radial falloff without a blur pass.
pub fn blob_layers(color: u32, strength: f32) -> [(u32, u32); 5] {
    let alpha = (strength * 255.0) as u32;
    [
        (color, alpha),
        (color, alpha * 2 / 3),
        (color, alpha / 2),
        (color, alpha / 3),
        (color, alpha / 5),
    ]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn hex_round_trip() {
        assert_eq!(parse_hex("#8B5CF6"), Some(pack(0x8B5CF6, 0xFF)));
        assert_eq!(parse_hex("8B5CF6CC"), Some(pack(0x8B5CF6, 0xCC)));
        assert_eq!(parse_hex("#zzzzzz"), None);
        assert_eq!(hex(pack(0x8B5CF6, 0xFF)), "#8B5CF6");
        assert_eq!(hex(pack(0x8B5CF6, 0xCC)), "#8B5CF6CC");
    }

    #[test]
    fn custom_themes_round_trip_and_validate() {
        let mut theme = builtins()[0].clone();
        theme.id = "custom-test".into();
        theme.name = "My theme".into();
        theme.builtin = false;
        theme.set_rgb(Role::Accent, 0x123456, 0xFF);
        let encoded = encode_custom_themes(&[theme.clone()]);
        let decoded = decode_custom_themes(&encoded);
        assert_eq!(decoded.len(), 1);
        assert_eq!(decoded[0].id, "custom-test");
        assert_eq!(decoded[0].name, "My theme");
        assert_eq!(decoded[0].rgb(Role::Accent), 0x123456);
        assert!(decode_custom_themes("not json").is_empty());
        assert!(decode_custom_themes(r#"{"schema":99,"themes":[]}"#).is_empty());
    }

    #[test]
    fn missing_tokens_get_defaults() {
        let text = r##"{"schema":1,"id":"custom-partial","name":"Partial","colors":{"accent":"#112233"}}"##;
        let decoded = decode_custom_themes(text);
        assert_eq!(decoded.len(), 1);
        assert_eq!(decoded[0].rgb(Role::Accent), 0x112233);
        assert_eq!(decoded[0].rgb(Role::Text), builtins()[0].rgb(Role::Text));
    }

    #[test]
    fn contrast_is_reported() {
        let theme = builtins()[0].clone();
        let checks = contrast_checks(&theme);
        assert!(checks.iter().any(|check| check.ratio >= 4.5));
        assert!(contrast_ratio(pack(0xFFFFFF, 0xFF), pack(0x000000, 0xFF)) > 20.0);
    }

    #[test]
    fn builtins_are_complete_and_unique() {
        let themes = builtins();
        assert!(themes.len() >= 12);
        let mut ids = std::collections::BTreeSet::new();
        let mut names = std::collections::BTreeSet::new();
        for theme in themes {
            assert!(ids.insert(theme.id.clone()), "duplicate id {}", theme.id);
            assert!(names.insert(theme.name.clone()), "duplicate name {}", theme.name);
            for role in all_roles() {
                assert!(theme.color(role) != 0, "{} missing {}", theme.id, role.key());
            }
        }
        assert!(!builtin("arctic").unwrap().is_dark());
        assert!(!builtin("sandstone").unwrap().is_dark());
        assert!(builtin("aurora").unwrap().is_dark());
    }

    #[test]
    fn legacy_palette_order_is_preserved() {
        assert_eq!(legacy_palette_id(0), Some("aurora"));
        assert_eq!(legacy_palette_id(1), Some("ocean"));
        assert_eq!(legacy_palette_id(2), Some("emerald"));
        assert_eq!(legacy_palette_id(5), Some("graphite"));
        assert_eq!(resolve_active("", 2, &[]).id, "emerald");
        assert_eq!(resolve_active("arctic", 2, &[]).id, "arctic");
    }

    #[test]
    fn channels_and_alpha_round_trip() {
        let original = pack(0x112233, 0x44);
        let red = with_channel(original, 0, 0xAA);
        assert_eq!(rgb_of(red), 0xAA2233);
        assert_eq!(alpha_of(red), 0x44);
        assert_eq!(with_alpha(red, 0xCC), pack(0xAA2233, 0xCC));
        assert_eq!(channel_value(original, 2), 0x33);
    }

    #[test]
    fn builtin_ids_cannot_be_shadowed() {
        let text = r##"{"schema":1,"id":"aurora","name":"Fake","colors":{}}"##;
        assert!(decode_custom_themes(text).is_empty());
    }
}
