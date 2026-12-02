//! Settings pages. Every control writes the same flat settings keys the engine
//! already reads, so the new shell is a drop-in front-end.

use std::time::Duration;

use gpui::{
    div, prelude::*, px, relative, rgba, rgb, Animation, AnimationExt as _, AnyElement,
    Context, FontWeight, IntoElement, SharedString, Window,
};

use crate::app::{Root, SetupField};
use crate::model::Preset;
use crate::theme;
use crate::widgets::{self, Tone};

fn plain(value: i64) -> String {
    value.to_string()
}

fn pct(value: i64) -> String {
    format!("{value}%")
}

fn ms(value: i64) -> String {
    format!("{value} ms")
}

fn mbps(value: i64) -> String {
    format!("{:.0} Mbps", value as f64 / 1000.0)
}

fn lightbar(value: i64) -> String {
    match value {
        0 => "Off",
        1 => "Blue",
        2 => "Red",
        3 => "Green",
        4 => "Pink",
        5 => "Purple",
        6 => "Cyan",
        _ => "White",
    }
    .to_string()
}

fn group(title: &'static str, hint: &'static str, rows: Vec<AnyElement>) -> AnyElement {
    let mut card = widgets::card_pad().flex().flex_col();
    card = card.child(widgets::section(title, hint));
    for row in rows {
        card = card.child(widgets::divider()).child(row);
    }
    card.into_any_element()
}

const SETTINGS_PAGES: [(&str, &str); 6] = [
    ("Appearance", "Theme, type and motion"),
    ("Pairing", "Console discovery, PIN and PSN account"),
    ("Updates", "GitHub releases"),
    ("System", "Hardware, shell and pacing"),
    ("Diagnostics", "Logging, measurements and reset"),
    ("About", "What this build is"),
];

fn swatch(color: u32) -> AnyElement {
    div()
        .w(px(18.0))
        .h(px(18.0))
        .rounded(px(9.0))
        .bg(rgba((color << 8) | 0xFF))
        .into_any_element()
}

fn theme_swatches() -> [u32; 24] {
    [
        0xFFFFFF, 0xD4D4DC, 0xA1A1AD, 0x6B6B78, 0x3F3F4A, 0x1A1A21,
        0x0A0A0F, 0x8B5CF6, 0xA78BFA, 0x6366F1, 0x3B82F6, 0x22D3EE,
        0x06B6D4, 0x10B981, 0x34D399, 0x84CC16, 0xFBBF24, 0xF97316,
        0xEF4444, 0xF472B6, 0xEC4899, 0xD946EF, 0x14B8A6, 0x94A3B8,
    ]
}

impl Root {
    /// First-run console setup: discovery, PIN pairing and the PSN account link.
    fn console_setup(&self, cx: &mut Context<Self>) -> AnyElement {
        let consoles = self.consoles();
        let mut discovered = div().flex().flex_col().gap(px(8.0));
        if self.status.discovering {
            discovered = discovered.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child("Searching the LAN for consoles..."),
            );
        } else if consoles.is_empty() {
            discovered = discovered.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child("No consoles found yet. Wake the PS5 and press Discover."),
            );
        } else {
            for console in consoles {
                let address = console.address.clone();
                let label = if console.name.is_empty() {
                    address.clone()
                } else {
                    console.name.clone()
                };
                discovered = discovered.child(
                    div()
                        .flex()
                        .items_center()
                        .justify_between()
                        .gap(px(12.0))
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
                                        .font_weight(FontWeight::SEMIBOLD)
                                        .text_color(theme::text())
                                        .child(label),
                                )
                                .child(
                                    div()
                                        .font_family(theme::MONO_FONT)
                                        .text_size(theme::tiny())
                                        .text_color(theme::muted())
                                        .child(address.clone()),
                                ),
                        )
                        .child(widgets::button_with_id(
                            format!("use-{address}"),
                            "Use",
                            Tone::Ghost,
                            cx.listener(
                                move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                    this.setup_use(&address, cx);
                                },
                            ),
                        )),
                );
            }
        }

        let pin_focused = self.setup_field == Some(SetupField::Pin);
        let pin_value: SharedString = if self.pin_text.is_empty() {
            "8-digit PIN".into()
        } else {
            self.pin_text.clone().into()
        };
        let pin_box = div()
            .id("pin-field")
            .flex()
            .items_center()
            .w(px(150.0))
            .h(px(38.0))
            .px(px(12.0))
            .rounded(px(9.0))
            .bg(theme::field())
            .border_1()
            .border_color(if pin_focused {
                theme::accent_rgba(0xCC)
            } else {
                theme::border()
            })
            .font_family(theme::MONO_FONT)
            .text_size(theme::body())
            .text_color(if self.pin_text.is_empty() {
                theme::muted()
            } else {
                theme::text()
            })
            .cursor_text()
            .on_click(cx.listener(
                |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    this.setup_field = Some(SetupField::Pin);
                    cx.notify();
                },
            ))
            .child(pin_value);

        let psn_focused = self.setup_field == Some(SetupField::Psn);
        let psn_value: SharedString = if self.psn_redirect.is_empty() {
            "Paste redirect URL".into()
        } else {
            self.psn_redirect.clone().into()
        };
        let psn_box = div()
            .id("psn-redirect")
            .flex()
            .items_center()
            .w(px(330.0))
            .h(px(38.0))
            .px(px(12.0))
            .rounded(px(9.0))
            .bg(theme::field())
            .border_1()
            .border_color(if psn_focused {
                theme::accent_rgba(0xCC)
            } else {
                theme::border()
            })
            .text_size(theme::small())
            .text_color(if self.psn_redirect.is_empty() {
                theme::muted()
            } else {
                theme::text()
            })
            .cursor_text()
            .overflow_hidden()
            .on_click(cx.listener(
                |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    this.setup_field = Some(SetupField::Psn);
                    cx.notify();
                },
            ))
            .child(psn_value);

        let psn_state: SharedString = if self.status.psn_id.is_empty() {
            "No PSN account linked".into()
        } else {
            format!("Linked: {}", self.status.psn_id).into()
        };

        widgets::card_pad()
            .flex()
            .flex_col()
            .gap(px(14.0))
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .gap(px(12.0))
                    .child(widgets::section("Set up a console", "Discovery, pairing, account"))
                    .child(widgets::button(
                        if self.status.discovering {
                            "Searching..."
                        } else {
                            "Discover"
                        },
                        Tone::Ghost,
                        cx.listener(
                            |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.setup_discover(cx);
                            },
                        ),
                    )),
            )
            .child(discovered)
            .when(!self.status.pairing_message.is_empty(), |el| {
                let color = if self.status.pairing_kind == "error" {
                    rgb(theme::error_u32())
                } else if self.status.pairing_kind == "success" {
                    rgb(theme::success_u32())
                } else {
                    theme::muted()
                };
                el.child(
                    div()
                        .text_size(theme::tiny())
                        .text_color(color)
                        .child(self.status.pairing_message.clone()),
                )
            })
            .child(widgets::divider())
            .child(widgets::row(
                "Pairing PIN",
                "PS5: Settings > System > Remote Play > Link Device",
                div()
                    .flex()
                    .items_center()
                    .gap(px(8.0))
                    .child(pin_box)
                    .child(widgets::button(
                        "Pair",
                        Tone::Primary,
                        cx.listener(
                            |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.setup_pair(cx);
                            },
                        ),
                    ))
                    .into_any_element(),
            ))
            .child(widgets::divider())
            .child(widgets::row(
                "PSN account",
                psn_state,
                widgets::button(
                    "Open login",
                    Tone::Ghost,
                    cx.listener(
                        |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.setup_psn_open(cx);
                        },
                    ),
                ),
            ))
            .child(widgets::row(
                "Redirect URL",
                "Paste what the browser lands on, then Link",
                div()
                    .flex()
                    .items_center()
                    .gap(px(8.0))
                    .child(psn_box)
                    .child(widgets::button(
                        "Link",
                        Tone::Primary,
                        cx.listener(
                            |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.setup_psn_complete(cx);
                            },
                        ),
                    ))
                    .into_any_element(),
            ))
            .into_any_element()
    }

    pub(crate) fn page_home(&mut self, cx: &mut Context<Self>) -> AnyElement {
        let (session_name, session_host) = crate::model::session_identity();
        let name: SharedString = if !self.status.console_name.is_empty() &&
            self.status.console_name != "PS5"
        {
            self.status.console_name.clone().into()
        } else if let Some(session_name) = session_name {
            session_name.into()
        } else if !self.status.console_name.is_empty() {
            self.status.console_name.clone().into()
        } else {
            self.settings.s("console.name", "PS5").into()
        };
        let address: SharedString = {
            let a = if !self.status.console_address.is_empty() {
                self.status.console_address.clone()
            } else if let Some(host) = session_host {
                host
            } else {
                self.settings.s("console.address", "")
            };
            if a.is_empty() {
                "Not configured".into()
            } else {
                a.into()
            }
        };
        let streaming = self.status.streaming;
        let connected = self.status.connected;

        let source = if self.status.width > 0 {
            format!("{}x{}", self.status.width, self.status.height)
        } else {
            self.settings.s("streaming.input", "1080p")
        };
        let fps = if self.status.fps > 0.0 {
            if self.status.content_fps > 1.0 &&
                (self.status.fps - self.status.content_fps).abs() > 1.0
            {
                format!(
                    "{:.0} fps ({:.0} content)",
                    self.status.fps, self.status.content_fps
                )
            } else {
                format!("{:.0} fps", self.status.fps)
            }
        } else {
            format!("{} fps", self.settings.i("streaming.fps", 60))
        };

        let connect_label: SharedString = if connected || streaming {
            "\u{25B6}  Watch".into()
        } else {
            "\u{25B6}  Connect & Play".into()
        };
        let connect = div()
            .id("hero-connect")
            .flex()
            .items_center()
            .justify_center()
            .h(px(52.0))
            .px(px(28.0))
            .rounded(px(13.0))
            .bg(theme::accent_rgba(0xFF))
            .text_size(px(16.0))
            .font_weight(FontWeight::SEMIBOLD)
            .text_color(theme::accent_fg())
            .cursor_pointer()
            .shadow_lg()
            .hover(|s| s.bg(theme::accent_hover()))
            .active(|s| s.opacity(0.85))
            .on_click(cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                this.action_connect(cx);
            }))
            .child(connect_label);

        let disconnect = widgets::button(
            "Disconnect",
            Tone::Ghost,
            cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                this.action_disconnect(cx);
            }),
        );

        // One click for an apples-to-apples comparison with a plain low-latency
        // client: 60 fps on the wire, no frame buffer, no vblank sync, no AI.
        let latency = widgets::button(
            "Lowest latency",
            Tone::Ghost,
            cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                this.settings.set_int("streaming.fps", 60);
                this.settings.set_int("streaming.bitrate_kbps", 50000);
                this.settings.set_int("streaming.frame_buffer", 0);
                this.settings.set_bool("video.vsync", false);
                this.settings.set_bool("ai.frame_generation", false);
                this.settings.set_bool("ai.super_resolution", false);
                this.settings.set_bool("ai.neural_render", false);
                this.persist();
                cx.notify();
            }),
        );

        let hero = widgets::card()
            .flex()
            .flex_col()
            .gap(px(16.0))
            .p(px(24.0))
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(9.0))
                    .child(widgets::dot(if streaming {
                        theme::success_u32()
                    } else if connected {
                        theme::warning_u32()
                    } else {
                        theme::muted_u32()
                    }))
                    .child(
                        div()
                            .text_size(px(24.0))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text())
                            .child(name),
                    )
                    .child(widgets::chip(
                        if streaming { "Live" } else { "Ready" },
                        if streaming { theme::success_u32() } else { theme::accent_bright_u32() },
                    ))
                    .when(self.status.restart_pending, |el| {
                        el.child(widgets::chip("Stream restart required", theme::warning_u32()))
                    }),
            )
            .child(
                div()
                    .font_family(theme::MONO_FONT)
                    .text_size(theme::small())
                    .text_color(theme::dim())
                    .child(address),
            )
            .when(!self.status.message.is_empty(), |el| {
                let color = if self.status.message_kind == "error" {
                    rgb(theme::error_u32())
                } else if self.status.message_kind == "success" {
                    rgb(theme::success_u32())
                } else {
                    theme::muted()
                };
                el.child(
                    div()
                        .text_size(theme::tiny())
                        .text_color(color)
                        .child(self.status.message.clone()),
                )
            })
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(10.0))
                    .mt(px(4.0))
                    .child(connect)
                    .child(disconnect)
                    .child(latency),
            )
            .child(
                div()
                    .text_size(theme::tiny())
                    .text_color(theme::muted())
                    .child("Lowest latency: 60 fps, 50 Mbps, buffer 0, vsync off, AI off"),
            )
            .child(
                div()
                    .text_size(theme::tiny())
                    .text_color(theme::muted())
                    .child("Esc arms disconnect  -  F10 control center  -  Alt+F4 leave stream"),
            );

        let stats = div()
            .flex()
            .gap(px(12.0))
            .child(widgets::stat_tile("Source", source, theme::text_u32()))
            .child(widgets::stat_tile("Frame rate", fps, theme::text_u32()))
            .child(widgets::stat_tile(
                "Bitrate",
                if self.status.bitrate_kbps > 0.0 {
                    format!("{:.0} Mbps", self.status.bitrate_kbps / 1000.0)
                } else {
                    format!("{} Mbps", self.settings.i("streaming.bitrate_kbps", 50000) / 1000)
                },
                theme::text_u32(),
            ))
            .child({
                // The real frame is the last one in the generated pair. At
                // 4x/60 it waits another 12.5 ms after decode, so the tile
                // must include that wait; age + present alone under-reports
                // what the player actually feels.
                let fg_ms = if self.status.content_fps > 1.0
                    && self.status.generated > 0
                {
                    let generated = self.status.generated as f64;
                    1000.0 / self.status.content_fps * generated
                        / (generated + 1.0)
                } else {
                    0.0
                };
                let total = self.status.age_ms + self.status.present_lag_ms + fg_ms;
                widgets::stat_tile(
                    if fg_ms > 0.5 { "Latency + FG" } else { "Latency" },
                    if self.status.connected || self.status.streaming {
                        format!(
                            "{:.1} + {:.1} ms",
                            self.status.age_ms,
                            self.status.present_lag_ms + fg_ms
                        )
                    } else {
                        "\u{2014}".to_string()
                    },
                    if total > 12.0 { theme::warning_u32() } else { theme::success_u32() },
                )
            });

        let presets = {
            let mut column = div().flex().flex_col().gap(px(8.0));
            let all = [
                Preset::LowLatency,
                Preset::Performance,
                Preset::Balanced,
                Preset::Cinematic,
            ];
            for pair in all.chunks(2) {
                let mut row = div().flex().gap(px(8.0));
                for &preset in pair {
                    row = row.child(
                        widgets::card()
                            .id(SharedString::from(format!("preset-{}", preset.label())))
                            .flex()
                            .flex_col()
                            .gap(px(4.0))
                            .flex_1()
                            .min_w(px(0.0))
                            .p(px(12.0))
                            .cursor_pointer()
                            .hover(|s| s.bg(theme::hover_bg()).border_color(theme::accent_rgba(0x66)))
                            .on_click(cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.preset(preset, cx);                            }))
                            .child(
                                div()
                                    .text_size(theme::small())
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text())
                                    .child(preset.label()),
                            )
                            .child(
                                div()
                                    .text_size(px(10.5))
                                    .text_color(theme::muted())
                                    .child(preset.hint()),
                            ),
                    );
                }
                column = column.child(row);
            }
            column
        };

        let profile_group = group("Profiles", "One click", vec![presets.into_any_element()]);

        let saved_profiles = self.profiles();
        let saved_count = saved_profiles.len();
        let at_limit = saved_count >= Root::PROFILE_LIMIT;
        let mut saved_inner = div().flex().flex_col().gap(px(4.0));
        if saved_profiles.is_empty() {
            saved_inner = saved_inner.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child("No saved profiles yet"),
            );
        } else {
            for profile in saved_profiles {
                let id = profile.id.clone();
                let is_default = profile.is_default;
                let armed = self.profile_delete_armed(&id);
                let apply_id = format!("profile-apply-{id}");
                let delete_id = format!("profile-delete-{id}");
                let delete_id_click = id.clone();
                let apply_click = id.clone();
                saved_inner = saved_inner.child(
                    div()
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .child(
                            div()
                                .flex()
                                .flex_1()
                                .min_w(px(0.0))
                                .items_center()
                                .gap(px(6.0))
                                .child(
                                    div()
                                        .text_size(theme::small())
                                        .text_color(theme::text())
                                        .child(profile.name),
                                )
                                .when(is_default, |el| {
                                    el.child(widgets::chip("Default", theme::accent_bright_u32()))
                                }),
                        )
                        .child(widgets::button_with_id(
                            apply_id,
                            "Apply",
                            Tone::Subtle,
                            cx.listener(
                                move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                    this.apply_profile(&apply_click, cx);
                                },
                            ),
                        ))
                        .child(widgets::button_with_id(
                            delete_id,
                            if armed { "Confirm" } else { "Delete" },
                            if armed { Tone::Danger } else { Tone::Subtle },
                            cx.listener(
                                move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                    this.request_delete_profile(&delete_id_click, cx);
                                },
                            ),
                        )),
                );
            }
        }
        let mut saved_rows = div().id("saved-profiles");
        if saved_count > 5 {
            // Cap the card: twelve rows would otherwise push Live and the
            // console card off the page.
            saved_rows = saved_rows
                .max_h(px(232.0))
                .overflow_y_scroll()
                .track_scroll(self.saved_scroll.handle())
                .on_scroll_wheel(cx.listener(
                    |this, _: &gpui::ScrollWheelEvent, _window, cx| {
                        this.begin_saved_scroll(cx);
                    },
                ));
        }
        let saved_rows = saved_rows.child(
            div()
                .relative()
                .top(self.saved_scroll.visual())
                .child(saved_inner),
        );
        let profiles_group = widgets::card_pad()
            .flex()
            .flex_col()
            .gap(px(12.0))
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .gap(px(14.0))
                    .child(
                        div()
                            .flex_1()
                            .min_w(px(0.0))
                            .child(widgets::section(
                                "Saved profiles",
                                if saved_count == 0 {
                                    "Engine configuration".to_string()
                                } else {
                                    format!(
                                        "Engine configuration · {} / {}",
                                        saved_count,
                                        Root::PROFILE_LIMIT
                                    )
                                },
                            )),
                    )
                    .child(widgets::button_with_id(
                        "profile-save-current",
                        if at_limit { "Limit reached" } else { "Save current" },
                        if at_limit { Tone::Subtle } else { Tone::Ghost },
                        cx.listener(
                            |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.save_profile(cx);
                            },
                        ),
                    )),
            )
            .child(saved_rows);

        let live_group = group(
            "Live",
            "Engine telemetry",
            vec![
                widgets::kv(
                    "Codec",
                    if self.status.codec.is_empty() {
                        self.settings.s("streaming.codec", "auto")
                    } else {
                        self.status.codec.clone()
                    },
                ),
                widgets::kv(
                    "Frame cadence",
                    if self.status.cadence_p50 > 0.0 {
                        format!(
                            "{:.1} / {:.1} ms",
                            self.status.cadence_p50, self.status.cadence_p99
                        )
                    } else {
                        "\u{2014}".to_string()
                    },
                ),
                widgets::kv(
                    "Scanout",
                    if self.status.scanout_hz > 0.0 {
                        format!("{:.0} Hz", self.status.scanout_hz)
                    } else {
                        "\u{2014}".to_string()
                    },
                ),
                widgets::kv("Loss", format!("{:.2}%", self.status.loss_percent)),
                widgets::kv("Jitter", format!("{:.1} ms", self.status.jitter_ms)),
                widgets::kv("Drops", plain(self.status.drops)),
            ],
        );

        let footer = div()
            .flex()
            .items_center()
            .justify_between()
            .pt(px(4.0))
            .child(
                div()
                    .text_size(theme::tiny())
                    .text_color(theme::muted())
                    .child(format!("Veyla {}  -  original project: BetterRemotePlay", crate::model::APP_VERSION)),
            )
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(8.0))
                    .child(widgets::chip(
                        format!("{} fps", self.settings.s("streaming.fps", "60")),
                        theme::accent_bright_u32(),
                    ))
                    .child(widgets::chip(
                        format!("Buffer {}", self.settings.i("streaming.frame_buffer", 0)),
                        theme::cyan_u32(),
                    ))
                    .child(widgets::chip(
                        format!("{} Hz pad", self.settings.i("controller.poll_hz", 250)),
                        theme::pink_u32(),
                    ))
                    .when(!self.status.gpu.is_empty(), |el| {
                        el.child(widgets::chip(
                            self.status
                                .gpu
                                .chars()
                                .take(30)
                                .collect::<String>(),
                            theme::success_u32(),
                        ))
                    }),
            );

        let system_banner = {
            let health = &self.system_health;
            if health.optimized {
                div().into_any_element()
            } else {
                let detail = if health.issues.is_empty() {
                    "Windows power settings could not be read".to_string()
                } else {
                    health.issues.join("  \u{2022}  ")
                };
                let active = crate::system::is_active();
                let mut actions = div().flex().items_center().gap(px(8.0)).child(
                    widgets::button(
                        "Optimize now",
                        Tone::Primary,
                        cx.listener(
                            |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.optimize_system(cx);
                            },
                        ),
                    ),
                );
                if active {
                    actions = actions.child(widgets::button(
                        "Revert",
                        Tone::Subtle,
                        cx.listener(
                            |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.revert_system(cx);
                            },
                        ),
                    ));
                }
                widgets::card()
                    .flex()
                    .items_center()
                    .gap(px(14.0))
                    .p(px(16.0))
                    .child(
                        div()
                            .flex()
                            .flex_col()
                            .gap(px(4.0))
                            .flex_1()
                            .min_w(px(0.0))
                            .child(
                                div()
                                    .text_size(theme::body())
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text())
                                    .child("Your system may not be optimized to run a smooth stream"),
                            )
                            .child(
                                div()
                                    .text_size(theme::small())
                                    .text_color(theme::dim())
                                    .child(detail),
                            )
                            .child(
                                div()
                                    .text_size(theme::tiny())
                                    .text_color(theme::muted())
                                    .child("Power settings only; screen timeout and sleep are never touched."),
                            ),
                    )
                    .child(actions)
                    .into_any_element()
            }
        };

        let update_banner = {
            let state = self.status.update_state.as_str();
            if !matches!(state, "available" | "downloading" | "ready") {
                div().into_any_element()
            } else {
                let progress = self.status.update_progress.clamp(0.0, 1.0) as f32;
                let (accent, headline, detail) = match state {
                    "ready" => (
                        theme::success_u32(),
                        format!("v{} is ready to install", self.status.update_version),
                        "Install and restart to apply it".to_string(),
                    ),
                    "downloading" => (
                        theme::accent_bright_u32(),
                        format!("Downloading v{}", self.status.update_version),
                        format!("{:.0}%", progress * 100.0),
                    ),
                    _ => (
                        theme::warning_u32(),
                        format!("v{} is available", self.status.update_version),
                        self.status
                            .update_notes
                            .lines()
                            .next()
                            .unwrap_or("Download the signed setup when you are ready")
                            .to_string(),
                    ),
                };
                let mut action = div().flex().items_center().gap(px(8.0));
                if state == "available" {
                    action = action.child(widgets::button(
                        "Download",
                        Tone::Primary,
                        cx.listener(
                            |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                if let Some(engine) = &this.engine {
                                    engine.send("download-update");
                                }
                                cx.notify();
                            },
                        ),
                    ));
                }
                if state == "ready" {
                    action = action.child(widgets::button(
                        "Install & restart",
                        Tone::Primary,
                        cx.listener(
                            |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.request_update_install(cx);
                            },
                        ),
                    ));
                }
                let mut card = widgets::card()
                    .flex()
                    .flex_col()
                    .gap(px(10.0))
                    .p(px(16.0))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(14.0))
                            .child(update_orb(accent, false, 2))
                            .child(
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(3.0))
                                    .flex_1()
                                    .min_w(px(0.0))
                                    .overflow_hidden()
                                    .child(
                                        div()
                                            .text_size(theme::body())
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(theme::text())
                                            .overflow_hidden()
                                            .child(SharedString::from(headline)),
                                    )
                                    .child(
                                        div()
                                            .text_size(theme::small())
                                            .text_color(theme::dim())
                                            .overflow_hidden()
                                            .child(SharedString::from(detail)),
                                    ),
                            )
                            .child(action),
                    );
                if state == "downloading" {
                    card = card.child(
                        div()
                            .w_full()
                            .h(px(5.0))
                            .rounded(px(3.0))
                            .bg(theme::border())
                            .child(
                                div()
                                    .h_full()
                                    .w(relative(progress))
                                    .rounded(px(3.0))
                                    .bg(gpui::linear_gradient(
                                        90.0,
                                        gpui::linear_color_stop(
                                            rgba((theme::accent_u32() << 8) | 0xFF),
                                            0.0,
                                        ),
                                        gpui::linear_color_stop(
                                            rgba((theme::pink_u32() << 8) | 0xFF),
                                            1.0,
                                        ),
                                    )),
                            ),
                    );
                }
                card.into_any_element()
            }
        };

        div()
            .flex()
            .flex_col()
            .gap(px(20.0))
            .child(widgets::page_title(
                "Home",
                "",
            ))
            .child(system_banner)
            .child(
                div()
                    .flex()
                    .gap(px(16.0))
                    .child(div().flex_1().min_w(px(0.0)).child(hero))
                    .child(
                        div()
                            .w(px(330.0))
                            .flex()
                            .flex_col()
                            .gap(px(16.0))
                            .child(profile_group),
                    ),
            )
            .child(stats)
            .child(update_banner)
            .child(profiles_group)
            .child(live_group)
            .child(footer)
            .into_any_element()
    }

    pub(crate) fn page_stream(&self, cx: &mut Context<Self>) -> AnyElement {
        let active_address = {
            let value = self.settings.s("console.address", "");
            if value.is_empty() {
                "Not set".to_string()
            } else {
                value
            }
        };
        let console = group(
            "Console",
            "Pairing and reconnect",
            vec![
                self.text_row(
                    "console.name",
                    "Console name",
                    "Shown on Home and in the overlay",
                    "PS5",
                    220.0,
                    cx,
                ),
                widgets::row(
                    "Active address",
                    "Committed or discovered host used by Connect",
                    widgets::chip(active_address, theme::accent_bright_u32()),
                ),
                self.text_row(
                    "console.manual_address",
                    "Candidate address",
                    "Only used after \"Use address\" is pressed",
                    "192.168.1.21",
                    220.0,
                    cx,
                ),
                widgets::row(
                    "Manual address",
                    "Explicitly override the committed endpoint without changing console identity",
                    div()
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .child(widgets::button(
                            "Use address",
                            Tone::Ghost,
                            cx.listener(
                                |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                    this.setup_manual_address(cx);
                                },
                            ),
                        ))
                        .child(widgets::button(
                            "Use discovered",
                            Tone::Subtle,
                            cx.listener(
                                |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                    this.setup_clear_manual_address(cx);
                                },
                            ),
                        ))
                        .into_any_element(),
                ),
                self.toggle_row(
                    "console.auto_discover",
                    "Auto discovery",
                    "Find consoles on the local network",
                    cx,
                ),
                self.toggle_row(
                    "console.auto_reconnect",
                    "Auto reconnect",
                    "Reconnect when the link drops",
                    cx,
                ),
            ],
        );

        let streaming = group(
            "Streaming",
            "Transport and decode",
            vec![
                self.seg_int_row(
                    "streaming.fps",
                    "Frame rate",
                    "60 is the low-latency stream; 30 makes the console hold a frame",
                    &[(30, "30"), (60, "60"), (120, "120")],
                    cx,
                ),
                self.stepper_row(
                    "streaming.bitrate_kbps",
                    "Bitrate",
                    "Sharper, but above ~50 Mbps the link queues more",
                    10000,
                    200000,
                    5000,
                    mbps,
                    cx,
                ),
                self.seg_int_row(
                    "streaming.frame_buffer",
                    "Frame buffer",
                    "0 is lowest latency; 1+ adds one source interval per step and absorbs link jitter (auto-grows on drops)",
                    &[(0, "0"), (1, "1"), (2, "2"), (3, "3")],
                    cx,
                ),
            ],
        );

        let expert = group(
            "Expert",
            "Transport details",
            vec![
                self.seg_row(
                    "streaming.decoder",
                    "Decoder",
                    "D3D12VA uses the fixed-function engine",
                    &[
                        ("Auto", "auto"),
                        ("D3D11VA", "d3d11va"),
                        ("D3D12VA", "d3d12va"),
                        ("CPU", "software"),
                    ],
                    cx,
                ),
                self.stepper_row(
                    "console.reconnect_delay_ms",
                    "Reconnect delay",
                    "Wait before retrying after a drop",
                    250,
                    10000,
                    250,
                    ms,
                    cx,
                ),
            ],
        );

        div()
            .flex()
            .flex_col()
            .gap(px(20.0))
            .child(widgets::page_title(
                "Stream",
                "Console, transport and decode",
            ))
            .child(console)
            .child(streaming)
            .when(self.advanced, |el| el.child(expert))
            .into_any_element()
    }

    pub(crate) fn page_video(&self, cx: &mut Context<Self>) -> AnyElement {
        let output = group(
            "Output",
            "Presentation and scaling",
            vec![
                self.seg_row(
                    "video.output",
                    "Output resolution",
                    "Native keeps the source untouched",
                    &[
                        ("Native", "native"),
                        ("1080p", "1080p"),
                        ("1440p", "1440p"),
                        ("4K", "2160p"),
                    ],
                    cx,
                ),
                self.seg_int_row(
                    "video.render_target",
                    "Render target",
                    "Internal target before presentation",
                    &[(0, "Window"), (1080, "1080"), (1440, "1440"), (2160, "2160")],
                    cx,
                ),
                self.toggle_row("video.vsync", "VSync", "Lock presentation to the display", cx),
                self.seg_int_row(
                    "video.reflex",
                    "NVIDIA Reflex",
                    "Parent presenter only; DLSS-G owns its own swapchain",
                    &[(0, "Off"), (1, "On"), (2, "Boost")],
                    cx,
                ),
                self.stepper_row(
                    "video.sharpening",
                    "Sharpening",
                    "Applied after scaling",
                    0,
                    100,
                    5,
                    pct,
                    cx,
                ),
            ],
        );

        let display = group(
            "Display",
            "Monitor and fullscreen",
            vec![
                widgets::row(
                    "Monitor",
                    "Where the stream window opens",
                    widgets::button(
                        self.monitor_label(),
                        Tone::Ghost,
                        cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.open_picker(crate::app::PickerKind::Monitor, cx);
                        }),
                    ),
                ),
                self.toggle_row(
                    "display.fullscreen_on_play",
                    "Fullscreen on play",
                    "Enter the stream without a window frame",
                    cx,
                ),
            ],
        );

        div()
            .flex()
            .flex_col()
            .gap(px(20.0))
            .child(widgets::page_title(
                "Video",
                "Presentation, scaling and display",
            ))
            .child(output)
            .child(display)
            .into_any_element()
    }

    pub(crate) fn page_audio(&self, cx: &mut Context<Self>) -> AnyElement {
        let card = group(
            "Audio",
            "Playback and latency",
            vec![
                widgets::row(
                    "Output device",
                    "WASAPI render endpoint",
                    widgets::button(
                        self.audio_label(),
                        Tone::Ghost,
                        cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.open_picker(crate::app::PickerKind::Audio, cx);
                        }),
                    ),
                ),
                self.stepper_row(
                    "audio.buffer_ms",
                    "Buffer",
                    "Lower is tighter, higher is safer",
                    5,
                    60,
                    5,
                    ms,
                    cx,
                ),
                self.stepper_row(
                    "audio.volume",
                    "Volume",
                    "Applied to the stream mixer",
                    0,
                    100,
                    5,
                    pct,
                    cx,
                ),
                self.toggle_row("audio.mute", "Mute", "Silence the stream audio", cx),
            ],
        );
        div()
            .flex()
            .flex_col()
            .gap(px(20.0))
            .child(widgets::page_title("Audio", "Device, buffer and volume"))
            .child(card)
            .into_any_element()
    }

    pub(crate) fn page_controller(&self, cx: &mut Context<Self>) -> AnyElement {
        let card = group(
            "Controller",
            "Mapping, feedback and polling",
            vec![
                self.toggle_row("controller.enabled", "Controller input", "Send pad input to the console", cx),
                self.toggle_row("controller.haptics", "Haptics", "DualSense rumble passthrough", cx),
                self.toggle_row(
                    "controller.adaptive_triggers",
                    "Adaptive triggers",
                    "Trigger resistance from the console",
                    cx,
                ),
                self.stepper_row(
                    "controller.rumble_strength",
                    "Rumble strength",
                    "0 disables the motors",
                    0,
                    5,
                    1,
                    plain,
                    cx,
                ),
                self.seg_int_row(
                    "controller.poll_hz",
                    "Poll rate",
                    "Bluetooth can sustain 1000 Hz",
                    &[(125, "125"), (250, "250"), (500, "500"), (1000, "1000")],
                    cx,
                ),
                self.stepper_row(
                    "controller.lightbar",
                    "Lightbar",
                    "Colour reported to the pad",
                    0,
                    7,
                    1,
                    lightbar,
                    cx,
                ),
            ],
        );
        div()
            .flex()
            .flex_col()
            .gap(px(20.0))
            .child(widgets::page_title(
                "Controller",
                "DualSense features and 1000 Hz input",
            ))
            .child(card)
            .into_any_element()
    }

    pub(crate) fn page_upscaling(&self, cx: &mut Context<Self>) -> AnyElement {
        let backend = self.settings.s("ai.sr_model", "auto");
        let nvidia = self.status.gpu.to_lowercase().contains("nvidia");
        let show_dlss = backend == "dlss" || (backend == "auto" && nvidia);
        let show_fsr =
            backend == "fsr4" || backend == "fsr3" || (backend == "auto" && !nvidia);

        let mut rows: Vec<AnyElement> = vec![
            self.toggle_row(
                "ai.super_resolution",
                "Super resolution",
                "Run DLSS or FSR on the decoded frame",
                cx,
            ),
            self.seg_row(
                "ai.sr_model",
                "Backend",
                "FSR 4 needs an RX 6000/7000/9000; FSR 3.1.6 is cross-vendor",
                &[
                    ("Auto", "auto"),
                    ("DLSS", "dlss"),
                    ("FSR 4", "fsr4"),
                    ("FSR 3", "fsr3"),
                ],
                cx,
            ),
        ];

        if show_dlss {
            rows.push(self.seg_int_row(
                "ai.sr_quality",
                "DLSS quality",
                "Higher quality costs GPU time",
                &[
                    (0, "Perf"),
                    (1, "Balanced"),
                    (2, "Quality"),
                    (3, "Ultra"),
                    (4, "Max"),
                    (5, "DLAA"),
                ],
                cx,
            ));
            rows.push(self.seg_row(
                "ai.sr_output",
                "SR output",
                "Target size for the reconstructed frame",
                &[("Native", "native"), ("1440p", "1440p"), ("4K", "2160p")],
                cx,
            ));
            rows.push(self.seg_int_row(
                "ai.dlss_preset",
                "DLSS model",
                "Auto: K for DLAA/Quality, M for Perf, L for Ultra Perf",
                &[(0, "Auto"), (1, "K"), (2, "L"), (3, "M"), (4, "J")],
                cx,
            ));
        } else if show_fsr {
            rows.push(self.seg_int_row(
                "ai.fsr_quality",
                "FSR quality",
                "Render scale: Quality 1.5x, Balanced 1.7x, Performance 2x, Ultra 3x",
                &[
                    (0, "Native AA"),
                    (1, "Quality"),
                    (2, "Balanced"),
                    (3, "Performance"),
                    (4, "Ultra"),
                ],
                cx,
            ));
            rows.push(self.slider_row(
                "ai.fsr_sharpness",
                "FSR sharpness",
                "RCAS sharpening applied after the upscale",
                "%",
                cx,
            ));
            rows.push(self.seg_row(
                "ai.sr_output",
                "FSR output",
                "Target size for the reconstructed frame",
                &[("Native", "native"), ("1440p", "1440p"), ("4K", "2160p")],
                cx,
            ));
        } else {
            rows.push(widgets::kv(
                "Settings",
                "Auto picks DLSS on NVIDIA and FSR on Radeon",
            ));
        }
        rows.push(widgets::kv("Rendering API", "DX11 or DX12 for upscaling"));

        let sr = group("Super resolution", "Per-frame reconstruction", rows);

        div()
            .flex()
            .flex_col()
            .gap(px(20.0))
            .child(widgets::page_title(
                "Upscaling",
                "DLSS and FSR upscaling - DX11 or DX12",
            ))
            .child(sr)
            .into_any_element()
    }
    pub(crate) fn page_frame_gen(&self, cx: &mut Context<Self>) -> AnyElement {
        let sr = self.settings.s("ai.sr_model", "auto");
        let nvidia = self.status.gpu.to_lowercase().contains("nvidia");
        // Auto resolves to a family here; that resolved answer drives both the
        // upscaler and the generator, so they can never disagree.
        let sr_is_dlss = sr == "dlss" || (sr == "auto" && nvidia);
        let sr_is_fsr = !sr_is_dlss;
        let allowed = |value: &str| match value {
            "none" => true,
            "dlss-fg" => sr_is_dlss,
            "fsr-fg" => sr_is_fsr && self.status.fsr_fg_ready,
            _ => false,
        };
        let stored = self.settings.s("ai.fg_backend", "none");
        // A stale generator from the other family is shown as blocked and
        // displayed as None, never as active.
        let current = if allowed(&stored) { stored.as_str() } else { "none" };
        let dlss_backend = current == "dlss-fg";
        let mut fg_rows: Vec<AnyElement> = vec![
            self.toggle_row(
                "ai.frame_generation",
                "Frame generation",
                "Off for the lowest possible latency",
                cx,
            ),
            self.seg_blocked_row(
                "ai.fg_backend",
                current,
                "Backend",
                "DLSS-G pairs only with DLSS SR; FSR-G pairs only with FSR SR. The other one stays blocked.",
                &[
                    ("None", "none", true),
                    ("DLSS-G", "dlss-fg", sr_is_dlss),
                    ("FSR-G", "fsr-fg", sr_is_fsr && self.status.fsr_fg_ready),
                ],
                cx,
            ),
        ];
        if sr_is_fsr {
            fg_rows.push(widgets::kv(
                "Native FSR-G",
                if self.status.fsr_fg_ready {
                    "Runs in its own DX12 context, 2x only, paired with FSR SR. It never shares an NGX/DLSS state."
                } else {
                    "FSR frame generation runtime missing; FSR SR still works."
                },
            ));
        }
        if dlss_backend {
            fg_rows.push(widgets::kv(
                "Native DLSS-G",
                "Runs in-process on DX12; optical flow interpolates slow pans and fast pans repeat the real frame.",
            ));
            let multi = self.status.dlss_fg_multi;
            // The worker's negotiated ceiling wins over file-presence
            // capabilities. A mapped proxy that did not arm reports max=2.
            let max_mult = if self.status.dlssg_active
                && self.status.fg_max_multiplier >= 2
            {
                self.status.fg_max_multiplier.clamp(2, 6)
            } else if multi {
                6
            } else {
                2
            };
            let src_fps = self.settings.i("streaming.fps", 60).clamp(24, 240);
            let devices = self.devices();
            let display_hz = {
                let index = self.settings.i("display.monitor", 0);
                devices
                    .monitors
                    .iter()
                    .find(|m| m.index == index)
                    .or_else(|| devices.monitors.iter().find(|m| m.primary))
                    .or_else(|| devices.monitors.first())
                    .map(|m| m.hz)
                    .filter(|hz| *hz >= 30)
                    .unwrap_or(0)
            };
            // The stream can be a 60 fps container around a 30 fps game.
            // Pacing and the panel cap follow the unique content rate.
            let content_fps = if self.status.content_fps > 1.0 {
                self.status.content_fps
            } else {
                src_fps as f64
            };
            let nominal = if content_fps >= 180.0 {
                240
            } else if content_fps >= 90.0 {
                120
            } else if content_fps >= 45.0 {
                60
            } else {
                30
            };
            // Only offer multipliers whose output lands on whole vblanks.
            // On 240 Hz with 30 fps content that is 2x (60) and 4x (120);
            // with 60 fps content it is 2x (120) and 4x (240).
            let raw_cap = if display_hz > 0 {
                (display_hz / nominal).clamp(2, max_mult)
            } else {
                max_mult
            };
            let mut cap = 2;
            if display_hz == 0 {
                cap = raw_cap;
            } else {
                for m in (2..=raw_cap).rev() {
                    if display_hz % (nominal * m) == 0 {
                        cap = m;
                        break;
                    }
                }
            }
            let mut multiplier_options: Vec<(i64, &'static str)> = Vec::new();
            if multi {
                multiplier_options.push((0, "Auto"));
            }
            for m in 2..=cap {
                if display_hz == 0 || display_hz % (nominal * m) == 0 {
                    multiplier_options.push((
                        m,
                        match m {
                            2 => "2x",
                            3 => "3x",
                            4 => "4x",
                            5 => "5x",
                            _ => "6x",
                        },
                    ));
                }
            }
            if multiplier_options.is_empty() {
                multiplier_options.push((2, "2x"));
            }
            let requested = self.settings.i("ai.fg_multiplier", 2);
            let multiplier_note = if !multi {
                "2x on this GPU; 3x-6x need the SM86 MFG runtime".to_string()
            } else if requested <= 0 {
                let auto_mult = if nominal <= 30 { 4.min(cap) } else { 2.min(cap) };
                let actual = content_fps.round().max(1.0) as i64;
                format!(
                    "Auto: {}x for {} fps content ({} fps output); 2x is the lowest delay.",
                    auto_mult,
                    actual,
                    actual * auto_mult
                )
            } else if requested > cap {
                format!(
                    "{}x exceeds {} Hz here ({} fps content); running {}x. 2x = lowest delay.",
                    requested, display_hz, nominal, cap
                )
            } else if display_hz > 0 && nominal <= 30 {
                format!(
                    "{} fps content: 4x = 120 fps, 2x = 60 fps with lower delay.",
                    nominal
                )
            } else if display_hz > 0 {
                format!(
                    "Whole-vblank multipliers for {} fps on {} Hz; 2x = lowest delay.",
                    nominal, display_hz
                )
            } else {
                "2x is the lowest delay; higher multipliers need panel headroom."
                    .to_string()
            };
            fg_rows.push(self.seg_int_row(
                "ai.fg_multiplier",
                "Multiplier",
                &multiplier_note,
                &multiplier_options,
                cx,
            ));
            fg_rows.push(self.seg_int_row(
                "ai.dlssg_preset",
                "DLSS-G preset",
                "A = best quality (use with 2x); B = UI recomposition, needs a UI plane; C = FG Lite, faster but lower quality (use with 4x). Restart Veyla to apply.",
                &[(0, "A"), (1, "B"), (2, "C")],
                cx,
            ));
            let runtime = if !self.status.proxy_present {
                "SM86 proxy not installed; official 2x only".to_string()
            } else if !self.status.proxy_supported {
                "This GPU is not covered by the SM75/SM86 runtime; official 2x only"
                    .to_string()
            } else if !self.status.proxy_ready {
                format!(
                    "Proxy present but not armed: {}",
                    if self.status.proxy_error.is_empty() {
                        "worker did not complete the backend handshake"
                    } else {
                        self.status.proxy_error.as_str()
                    }
                )
            } else {
                format!(
                    "SM86 proxy active; runtime max {}x",
                    self.status.fg_max_multiplier.max(2)
                )
            };
            fg_rows.push(widgets::kv("Runtime", runtime));
            if self.status.dlssg_active {
                fg_rows.push(widgets::kv(
                    "Effective",
                    format!(
                        "{}x requested, {}x running, {} generated frame(s)",
                        self.status.fg_requested_multiplier.max(2),
                        self.status.fg_effective_multiplier.max(2),
                        self.status.generated.max(0)
                    ),
                ));
            }
            if self.status.fallback_active {
                fg_rows.push(widgets::kv(
                    "Fallback",
                    if self.status.fallback_reason.is_empty() {
                        "Requested multiplier was not accepted".to_string()
                    } else {
                        self.status.fallback_reason.clone()
                    },
                ));
            }
            if self.status.content_fps > 1.0 && self.status.content_fps < 45.0 {
                let c = self.status.content_fps;
                fg_rows.push(widgets::kv(
                    "Detected content",
                    format!("{c:.0} fps — 2x {:.0}, 4x {:.0}", c * 2.0, c * 4.0),
                ));
            }
        } else {
            fg_rows.push(self.disabled_row(
                "Multiplier",
                "Only with the DLSS-G backend",
                format!("{}x", self.settings.i("ai.fg_multiplier", 2)),
            ));
        }
        let fg = group(
            "Frame generation",
            "Generated frames between decoded ones",
            {
                let mut rows = fg_rows;
                rows.push(widgets::kv("Rendering API", "DX12 only for frame generation"));
                rows
            },
        );

        div()
            .flex()
            .flex_col()
            .gap(px(20.0))
            .child(widgets::page_title(
                "Frame generation",
                "DX12 only - generated frames between the decoded ones",
            ))
            .child(fg)
            .into_any_element()
    }
    pub(crate) fn page_neural(&self, cx: &mut Context<Self>) -> AnyElement {
        let runtime_text = if self.status.nr_active {
            format!(
                "worker active - pid {} - {:.1} ms",
                self.status.nr_child_pid, self.status.nr_ms
            )
        } else if self.status.nr_runtime_valid {
            "runtime validated; worker starts on the next stream".to_string()
        } else if self.status.nr_runtime {
            format!(
                "runtime present but invalid{}",
                if self.status.nr_error.is_empty() {
                    String::new()
                } else {
                    format!(": {}", self.status.nr_error)
                }
            )
        } else {
            "runtime missing - drop the NeuralScreen native folder into \
             %APPDATA%\\BetterRemotePlayNext\\runtime-import and restart"
                .to_string()
        };
        let neural = widgets::card_pad()
            .flex()
            .flex_col()
            .gap(px(10.0))
            .child(widgets::section(
                "DLSS 5 neural rendering",
                "NGX feature 18 - video mode",
            ))
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(8.0))
                    .child(widgets::dot(if self.status.nr_runtime {
                        theme::success_u32()
                    } else {
                        theme::warning_u32()
                    }))
                    .child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::text())
                            .child(runtime_text),
                    )
                    .child(widgets::chip("2D guides", theme::warning_u32())),
            )
            .child(widgets::kv(
                "AI worker",
                if self.status.worker_ready {
                    format!(
                        "active - {}",
                        if self.status.active_features.is_empty() {
                            "idle".to_string()
                        } else {
                            self.status.active_features.clone()
                        }
                    )
                } else {
                    "not ready - safe fallback path".to_string()
                },
            ))
            .child(self.toggle_row(
                "ai.neural_render",
                "Neural rendering",
                "Run the network on every presented frame",
                cx,
            ))
            .child(self.seg_int_row(
                "ai.neural_style",
                "Style",
                "Network character",
                &[(0, "Default"), (1, "Natural"), (2, "Cinematic")],
                cx,
            ))
            .child(self.slider_row(
                "ai.neural_intensity",
                "Intensity",
                "Mix of the enhanced frame",
                "%",
                cx,
            ))
            .child(self.slider_row(
                "ai.neural_tone",
                "Local tone",
                "How much the local tone curve is applied",
                "%",
                cx,
            ))
            .child(self.slider_row(
                "ai.neural_structure",
                "Local structure",
                "Edge and texture emphasis",
                "%",
                cx,
            ))
            .child(self.slider_row(
                "ai.neural_skin",
                "Skin structure",
                "Detail preserved on skin",
                "%",
                cx,
            ))
            .child(self.slider_row(
                "ai.neural_passes",
                "Passes",
                "Cascade depth; above 1 needs Boost (work scale below 100%) and multiplies the cost",
                "",
                cx,
            ))
            .when(self.settings.i("ai.neural_scale", 100) >= 100, |el| {
                el.child(widgets::kv(
                    "Passes in use",
                    "1 — lower Work scale below 100% to enable Boost",
                ))
            })
            .child(self.slider_row(
                "ai.neural_scale",
                "Work scale",
                "75% runs the network at 1080p on a 1440p frame and keeps frame generation at 120 fps",
                "%",
                cx,
            ))
            .child(self.toggle_row(
                "ai.neural_ui",
                "UI correction",
                "Protect HUD edges from the network",
                cx,
            ))
            .child(self.toggle_row(
                "ai.neural_mask",
                "Auto mask",
                "Derive a soft mask from the frame",
                cx,
            ))
            .into_any_element();        let dlss5 = div()
            .flex()
            .flex_col()
            .gap(px(8.0))
            .p(px(18.0))
            .rounded(px(16.0))
            .bg(theme::status_bg(theme::Role::Warning, 0x10))
            .border_1()
            .border_color(theme::status_bg(theme::Role::Warning, 0x40))
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(9.0))
                    .child(widgets::dot(theme::warning_u32()))
                    .child(
                        div()
                            .text_size(theme::body())
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text())
                            .child("DLSS 5 Neural Rendering"),
                    )
                    .child(widgets::chip("Video mode", theme::accent_bright_u32())),
            )
            .child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::dim())
                    .child(
                        "The vendor runtime is running, but a Remote Play frame has no G-buffer: \
                         depth and motion are synthetic, history is reset every frame, and the \
                         network can only enrich lighting and material detail, not invent scene \
                         structure. In-game DLSS 5 guides (albedo, normals, camera matrices) are \
                         unavailable by definition here.",
                    ),
            );

        let unlock = div()
            .flex()
            .flex_col()
            .gap(px(8.0))
            .p(px(16.0))
            .rounded(px(14.0))
            .bg(theme::status_bg(theme::Role::Error, 0x12))
            .border_1()
            .border_color(theme::status_bg(theme::Role::Error, 0x40))
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(10.0))
                    .child(
                        div()
                            .text_size(theme::tiny())
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(rgb(theme::error_u32()))
                            .child("USE AT YOUR OWN RISK"),
                    )
                    .child(div().flex_1())
                    .child(self.toggle("ai.neural_unlock", cx)),
            )
            .child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::dim())
                    .child(
                        "Unlocks every neural slider and typed value up to a hard 9999 \
                         ceiling. Anything above what the network can hold is accepted: it can \
                         stutter, fail to initialise or exhaust GPU memory.",
                    ),
            );

        div()
            .flex()
            .flex_col()
            .gap(px(20.0))
            .child(widgets::page_title(
                "Neural rendering",
                "DLSS 5 Neural Rendering - DX12 only",
            ))
            .child(neural)
            .child(dlss5)
            .child(unlock)
            .into_any_element()
    }
    pub(crate) fn page_overlay(&self, cx: &mut Context<Self>) -> AnyElement {
        let layout = group(
            "Layout",
            "Side-docked control center",
            vec![
                self.seg_int_row(
                    "overlay.side",
                    "Side",
                    "Which edge the panel docks to",
                    &[(0, "Left"), (1, "Right")],
                    cx,
                ),
                self.seg_int_row(
                    "overlay.position",
                    "Vertical position",
                    "Anchor on the chosen side",
                    &[(0, "Top"), (1, "Middle"), (2, "Bottom")],
                    cx,
                ),
                self.stepper_row(
                    "overlay.scale",
                    "Scale",
                    "Panel size relative to the stream",
                    75,
                    200,
                    5,
                    pct,
                    cx,
                ),
                self.stepper_row(
                    "overlay.opacity",
                    "Opacity",
                    "Backdrop transparency",
                    20,
                    100,
                    5,
                    pct,
                    cx,
                ),
                self.stepper_row(
                    "overlay.interval_ms",
                    "Refresh interval",
                    "Telemetry update period while open",
                    100,
                    1000,
                    50,
                    ms,
                    cx,
                ),
            ],
        );

        let content = group(
            "Content",
            "Sections shown in the panel",
            vec![
                self.toggle_row("overlay.show_stream", "Stream", "Codec, fps, bitrate, loss", cx),
                self.toggle_row("overlay.show_gpu", "GPU", "Utilisation, power, temperature", cx),
                self.toggle_row(
                    "overlay.show_processing",
                    "Processing",
                    "SR/FG timings and generated frames",
                    cx,
                ),
                self.toggle_row(
                    "overlay.show_performance",
                    "Performance",
                    "Frame pacing and decode histogram",
                    cx,
                ),
            ],
        );

        let hotkey = group(
            "Behaviour",
            "While streaming",
            vec![
                self.toggle_row("overlay.enabled", "Enable overlay", "Panel available in the stream", cx),
                widgets::row(
                    "Hotkey",
                    "Fixed F10 while streaming; Esc arms disconnect",
                    widgets::chip("F10", theme::accent_bright_u32()),
                ),
            ],
        );

        div()
            .flex()
            .flex_col()
            .gap(px(20.0))
            .child(widgets::page_title(
                "Overlay",
                "The in-game control center",
            ))
            .child(layout)
            .child(content)
            .child(hotkey)
            .into_any_element()
    }

    fn update_panel(&self, cx: &mut Context<Self>) -> AnyElement {
        let state = self.status.update_state.as_str();
        let progress = self.status.update_progress.clamp(0.0, 1.0) as f32;
        let notes = self.status.update_notes.clone();
        let (accent, headline, detail) = match state {
            "checking" => (
                theme::accent_bright_u32(),
                "Checking GitHub releases".to_string(),
                "Reading the latest tag and its assets".to_string(),
            ),
            "available" => (
                theme::warning_u32(),
                format!("v{} is available", self.status.update_version),
                "Download it when you are ready; the installer opens and can restart Veyla".to_string(),
            ),
            "downloading" => (
                theme::accent_bright_u32(),
                format!("Downloading v{}", self.status.update_version),
                format!("{:.0}% of the signed setup", progress * 100.0),
            ),
            "ready" => (
                theme::success_u32(),
                format!("v{} is ready", self.status.update_version),
                "Install and restart to apply it".to_string(),
            ),
            "up-to-date" => (
                theme::success_u32(),
                "You are on the latest release".to_string(),
                format!("Installed version {}", crate::model::APP_VERSION),
            ),
            "error" => (
                theme::error_u32(),
                "Update check failed".to_string(),
                if self.status.update_error.is_empty() {
                    "Try again in a moment".to_string()
                } else {
                    self.status.update_error.clone()
                },
            ),
            _ => (
                theme::muted_u32(),
                "Updates".to_string(),
                "Check GitHub for a newer release".to_string(),
            ),
        };

        let checking = state == "checking";
        let downloading = state == "downloading";
        let available = state == "available";
        let ready = state == "ready";

        // Aurora orbit: a small satellite loops around a soft core, tinted by
        // the update phase. The same vocabulary as the shell background, at
        // 52 px, so it reads as part of the app rather than a spinner.
        let orb = update_orb(accent, checking, 1);
        let mut actions = div().flex().items_center().gap(px(8.0));
        if available {
            actions = actions.child(widgets::button(
                "Download",
                Tone::Primary,
                cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    if let Some(engine) = &this.engine {
                        engine.send("download-update");
                    }
                    cx.notify();
                }),
            ));
        }
        if ready {
            actions = actions.child(widgets::button(
                "Install & restart",
                Tone::Primary,
                cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    this.request_update_install(cx);
                }),
            ));
        }
        if !downloading {
            actions = actions.child(widgets::button(
                if checking { "Checking..." } else { "Check now" },
                Tone::Ghost,
                cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    // One check at a time: spamming the button used to queue a
                    // burst of requests whose results raced each other.
                    if this.status.update_state == "checking"
                        || this.status.update_state == "downloading"
                    {
                        return;
                    }
                    if let Some(engine) = &this.engine {
                        engine.send("check-update");
                    }
                    cx.notify();
                }),
            ));
        }

        let header = div()
            .flex()
            .items_start()
            .gap(px(14.0))
            .child(orb)
            .child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .flex_1()
                    .min_w(px(0.0))
                    .child(
                        div()
                            .text_size(theme::body())
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text())
                            .child(SharedString::from(headline)),
                    )
                    .child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::dim())
                            .child(SharedString::from(detail)),
                    ),
            );

        // Lay the note out line by line. The card grows with the text, so the
        // whole summary is visible instead of a clipped single line.
        let mut notes_block = div().flex().flex_col().gap(px(5.0));
        if available && !notes.is_empty() {
            for raw in notes.lines() {
                let line = raw.trim();
                if line.is_empty() {
                    notes_block = notes_block.child(div().h(px(2.0)));
                } else if let Some(item) = line
                    .strip_prefix("- ")
                    .or_else(|| line.strip_prefix("\u{2022} "))
                {
                    notes_block = notes_block.child(
                        div()
                            .flex()
                            .items_start()
                            .gap(px(8.0))
                            .child(
                                div()
                                    .mt(px(7.0))
                                    .w(px(4.0))
                                    .h(px(4.0))
                                    .rounded(px(2.0))
                                    .bg(theme::accent_rgba(0xFF)),
                            )
                            .child(
                                div()
                                    .flex_1()
                                    .min_w(px(0.0))
                                    .text_size(theme::small())
                                    .text_color(theme::text())
                                    .child(SharedString::from(item.to_string())),
                            ),
                    );
                } else {
                    notes_block = notes_block.child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::text())
                            .child(SharedString::from(line.to_string())),
                    );
                }
            }
        }

        let mut column = div().flex().flex_col().gap(px(12.0)).child(header);

        if available && !notes.is_empty() {
            column = column.child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(8.0))
                    .p(px(12.0))
                    .rounded(px(10.0))
                    .bg(theme::panel())
                    .border_1()
                    .border_color(theme::border_soft())
                    .child(notes_block),
            );
        }

        if downloading {
            let shimmer = div()
                .absolute()
                .top(px(0.0))
                .left(px(0.0))
                .h(px(6.0))
                .w(px(46.0))
                .bg(gpui::linear_gradient(
                    90.0,
                    gpui::linear_color_stop(rgba(theme::alpha_color(theme::Role::Text, 0x00)), 0.0),
                    gpui::linear_color_stop(rgba(theme::alpha_color(theme::Role::Text, 0x66)), 1.0),
                ))
                .with_animation(
                    "update-shimmer",
                    Animation::new(Duration::from_millis(1600)).repeat(),
                    |el, t| el.left(px(-46.0 + t * 320.0)),
                );
            column = column.child(
                div().flex().flex_col().gap(px(8.0)).child(div().h(px(2.0))).child(
                    div()
                        .relative()
                        .w_full()
                        .h(px(6.0))
                        .rounded(px(3.0))
                        .overflow_hidden()
                        .bg(theme::border())
                        .child(
                            div()
                                .h_full()
                                .w(relative(progress))
                                .rounded(px(3.0))
                                .bg(gpui::linear_gradient(
                                    90.0,
                                    gpui::linear_color_stop(rgba((theme::accent_u32() << 8) | 0xFF), 0.0),
                                    gpui::linear_color_stop(rgba((theme::pink_u32() << 8) | 0xFF), 1.0),
                                )),
                        )
                        .child(shimmer),
                ),
            );
        }

        let link = if !self.status.update_url.is_empty() {
            widgets::button(
                "See full patch notes on GitHub",
                Tone::Ghost,
                cx.listener(
                    |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                        let url = this.status.update_url.clone();
                        if !url.is_empty() {
                            let _ = std::process::Command::new("rundll32")
                                .args(["url.dll,FileProtocolHandler", &url])
                                .spawn();
                            this.toast("Opened the release page in your browser", false, cx);
                        }
                    },
                ),
            )
        } else {
            div().into_any_element()
        };

        column = column.child(
            div()
                .flex()
                .items_center()
                .justify_between()
                .gap(px(12.0))
                .flex_wrap()
                .child(link)
                .child(actions),
        );

        widgets::card_pad().child(column).into_any_element()
    }

    fn theme_group(&self, cx: &mut Context<Self>) -> AnyElement {
        if let Some(editor) = self.theme_editor.as_ref() {
            return self.theme_editor_panel(editor, cx);
        }

        let mut builtins = div().flex().flex_wrap().gap(px(10.0));
        for item in theme::builtins() {
            builtins = builtins.child(self.theme_card(item, true, cx));
        }

        let mut customs = div().flex().flex_wrap().gap(px(10.0));
        if self.custom_themes.is_empty() {
            customs = customs.child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .p(px(14.0))
                    .rounded(px(12.0))
                    .bg(theme::panel())
                    .border_1()
                    .border_color(theme::border_soft())
                    .child(
                        div()
                            .text_size(theme::small())
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text())
                            .child("No custom themes yet"),
                    )
                    .child(
                        div()
                            .text_size(theme::tiny())
                            .text_color(theme::muted())
                            .child("Open any preset and choose Customize to make a personal palette."),
                    ),
            );
        } else {
            for item in &self.custom_themes {
                customs = customs.child(self.theme_card(item, false, cx));
            }
        }

        let active_custom = self
            .custom_themes
            .iter()
            .find(|item| item.id == self.theme_active)
            .cloned();
        let mut header_actions = div()
            .flex()
            .items_center()
            .gap(px(6.0))
            .child(widgets::button(
                "New custom",
                Tone::Primary,
                cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    let base = theme::current();
                    this.open_theme_editor(base, None, cx);
                }),
            ));
        if let Some(active) = active_custom {
            let id = active.id.clone();
            header_actions = header_actions.child(widgets::button_compact(
                "Edit active",
                "Edit active",
                Tone::Subtle,
                cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    this.open_theme_editor(active.clone(), Some(id.clone()), cx);
                }),
            ));
        }
        header_actions = header_actions.child(widgets::button(
            "Default",
            Tone::Ghost,
            cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                this.apply_theme("aurora", cx);
            }),
        ));
        let header = widgets::card_pad()
            .flex()
            .items_center()
            .justify_between()
            .gap(px(16.0))
            .child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .child(
                        div()
                            .text_size(theme::h2())
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text())
                            .child("Themes"),
                    )
                    .child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::dim())
                            .child("Built-in presets and your own complete semantic palettes."),
                    ),
            )
            .child(header_actions);

        let actions = widgets::card_pad()
            .flex()
            .items_center()
            .justify_between()
            .gap(px(12.0))
            .child(
                div()
                    .text_size(theme::tiny())
                    .text_color(theme::muted())
                    .child("Custom themes are saved in next-settings.json. Import/export uses themes-export.json in the settings folder."),
            )
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(6.0))
                    .child(widgets::button(
                        "Import",
                        Tone::Ghost,
                        cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.import_custom_themes(cx);
                        }),
                    ))
                    .child(widgets::button(
                        "Export",
                        Tone::Ghost,
                        cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.export_custom_themes(cx);
                        }),
                    )),
            );

        let mut column = div().flex().flex_col().gap(px(16.0)).child(header);
        column = column.child(group(
            "Built-in themes",
            "Complete palettes; built-ins are never edited in place",
            vec![builtins.into_any_element()],
        ));
        column = column.child(group(
            "Custom themes",
            "Your own palettes; edit, duplicate, or delete them",
            vec![customs.into_any_element()],
        ));
        column = column.child(actions);
        column.into_any_element()
    }

    fn theme_card(&self, item: &theme::Theme, builtin: bool, cx: &mut Context<Self>) -> AnyElement {
        let active = self.theme_active == item.id;
        let id = item.id.clone();
        let name = item.name.clone();
        let preview_bg = rgb(item.rgb(theme::Role::Bg));
        let panel = rgba(item.color(theme::Role::Panel));
        let accent = rgb(item.rgb(theme::Role::Accent));
        let text = rgb(item.rgb(theme::Role::Text));
        let muted = rgb(item.rgb(theme::Role::TextMuted));
        let border = rgba(item.color(theme::Role::Border));

        let apply = {
            let id = id.clone();
            widgets::button_compact(
                format!("theme-apply-{id}"),
                if active { "Active" } else { "Apply" },
                if active { Tone::Subtle } else { Tone::Ghost },
                cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    this.apply_theme(&id, cx);
                }),
            )
        };
        let edit = {
            let id = id.clone();
            let source = if builtin { None } else { Some(id.clone()) };
            let seed = (*item).clone();
            widgets::button_compact(
                format!("theme-edit-{id}"),
                if builtin { "Customize" } else { "Edit" },
                Tone::Subtle,
                cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    this.open_theme_editor(seed.clone(), source.clone(), cx);
                }),
            )
        };
        let duplicate = if builtin {
            None
        } else {
            let id = id.clone();
            let seed = (*item).clone();
            Some(widgets::button_compact(
                format!("theme-duplicate-{id}"),
                "Duplicate",
                Tone::Subtle,
                cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    this.open_theme_editor(seed.clone(), None, cx);
                }),
            ))
        };
        let delete = if builtin {
            None
        } else {
            let id = id.clone();
            Some(widgets::button_compact(
                format!("theme-delete-{id}"),
                if self
                    .theme_delete_confirm
                    .as_ref()
                    .map(|(pending, _)| pending == &id)
                    .unwrap_or(false)
                {
                    "Confirm"
                } else {
                    "Delete"
                },
                Tone::Danger,
                cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    this.request_delete_theme(id.clone(), cx);
                }),
            ))
        };

        div()
            .id(SharedString::from(format!("theme-card-{id}")))
            .flex()
            .flex_col()
            .gap(px(9.0))
            .flex_1()
            .min_w(px(190.0))
            .max_w(px(224.0))
            .p(px(10.0))
            .rounded(px(14.0))
            .bg(theme::panel())
            .border_1()
            .border_color(if active {
                theme::accent_rgba(0x99)
            } else {
                theme::border()
            })
            .hover(|style| style.bg(theme::hover_bg()))
            .child(
                div()
                    .rounded(px(10.0))
                    .p(px(9.0))
                    .bg(preview_bg)
                    .border_1()
                    .border_color(border)
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(5.0))
                                    .child(swatch(item.rgb(theme::Role::Accent)))
                                    .child(swatch(item.rgb(theme::Role::AccentSecondary)))
                                    .child(swatch(item.rgb(theme::Role::Info))),
                            )
                            .child(
                                div()
                                    .text_size(theme::tiny())
                                    .text_color(muted)
                                    .child(if item.is_dark() { "dark" } else { "light" }),
                            ),
                    )
                    .child(
                        div()
                            .mt(px(9.0))
                            .flex()
                            .flex_col()
                            .gap(px(4.0))
                            .child(
                                div()
                                    .text_size(theme::small())
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(text)
                                    .child("Sample heading"),
                            )
                            .child(
                                div()
                                    .w(px(112.0))
                                    .h(px(4.0))
                                    .rounded(px(2.0))
                                    .bg(muted),
                            )
                            .child(
                                div()
                                    .mt(px(3.0))
                                    .flex()
                                    .items_center()
                                    .gap(px(4.0))
                                    .child(
                                        div()
                                            .w(px(58.0))
                                            .h(px(16.0))
                                            .rounded(px(5.0))
                                            .bg(rgba(item.color(theme::Role::SelectedBg)))
                                            .border_1()
                                            .border_color(accent)
                                            .child(
                                                div()
                                                    .pt(px(2.0))
                                                    .pl(px(5.0))
                                                    .text_size(px(9.0))
                                                    .text_color(rgb(item.rgb(theme::Role::SelectedFg)))
                                                    .child("Selected"),
                                            ),
                                    )
                                    .child(
                                        div()
                                            .w(px(52.0))
                                            .h(px(16.0))
                                            .rounded(px(5.0))
                                            .bg(panel)
                                            .border_1()
                                            .border_color(border),
                                    ),
                            ),
                    ),
            )
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .gap(px(6.0))
                    .child(
                        div()
                            .flex()
                            .flex_col()
                            .min_w(px(0.0))
                            .child(
                                div()
                                    .text_size(theme::small())
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text())
                                    .child(name),
                            )
                            .child(
                                div()
                                    .text_size(theme::tiny())
                                    .text_color(theme::muted())
                                    .child(if builtin { "Built-in" } else { "Custom" }),
                            ),
                    )
                    .when(active, |el| el.child(widgets::dot(theme::accent_u32()))),
            )
            .child(
                div()
                    .flex()
                    .flex_wrap()
                    .items_center()
                    .gap(px(4.0))
                    .child(apply)
                    .child(edit)
                    .when_some(duplicate, |el, duplicate| el.child(duplicate))
                    .when_some(delete, |el, delete| el.child(delete)),
            )
            .into_any_element()
    }

    fn theme_editor_panel(
        &self,
        editor: &crate::app::ThemeEditor,
        cx: &mut Context<Self>,
    ) -> AnyElement {
        let name_editing = editor.name_edit;
        let name_shown = if name_editing {
            format!("{}\u{258F}", editor.name_text)
        } else {
            editor.name.clone()
        };
        let focus_name = self.focus.clone();

        let header = widgets::card_pad()
            .flex()
            .items_center()
            .justify_between()
            .gap(px(16.0))
            .child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .child(
                        div()
                            .text_size(theme::h2())
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text())
                            .child(if editor.is_new { "New custom theme" } else { "Edit custom theme" }),
                    )
                    .child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::dim())
                            .child("Every picker updates the whole shell immediately. Nothing is saved until you press Save."),
                    ),
            )
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(6.0))
                    .child(widgets::button(
                        "Save",
                        Tone::Primary,
                        cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.save_theme_editor(cx);
                        }),
                    ))
                    .child(widgets::button(
                        "Cancel",
                        Tone::Ghost,
                        cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.cancel_theme_editor(cx);
                        }),
                    )),
            );

        let name_field = div()
            .id("theme-name-field")
            .flex()
            .items_center()
            .w(px(280.0))
            .h(px(38.0))
            .px(px(11.0))
            .rounded(px(9.0))
            .bg(theme::field())
            .border_1()
            .border_color(if name_editing {
                theme::accent_rgba(0xCC)
            } else {
                theme::border()
            })
            .font_family(theme::MONO_FONT)
            .text_size(theme::mono())
            .text_color(theme::text())
            .cursor_text()
            .on_mouse_down(
                gpui::MouseButton::Left,
                cx.listener(move |this, _, window, cx| {
                    if let Some(editor) = this.theme_editor.as_mut() {
                        editor.name_edit = true;
                        editor.name_text = editor.name.clone();
                    }
                    window.focus(&focus_name);
                    cx.notify();
                }),
            )
            .child(name_shown);

        let identity = widgets::card_pad()
            .flex()
            .items_center()
            .justify_between()
            .gap(px(16.0))
            .child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(3.0))
                    .child(
                        div()
                            .text_size(theme::tiny())
                            .text_color(theme::muted())
                            .child("THEME NAME"),
                    )
                    .child(name_field),
            )
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(6.0))
                    .child(widgets::button(
                        "Reset theme",
                        Tone::Ghost,
                        cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.reset_theme_editor(cx);
                        }),
                    ))
                    .child(widgets::button(
                        "Back",
                        Tone::Subtle,
                        cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.cancel_theme_editor(cx);
                        }),
                    )),
            );

        let preview = self.theme_preview_card(&editor.theme);
        let editor_card = self.theme_color_editor(editor, cx);
        let controls = div()
            .flex()
            .items_start()
            .gap(px(16.0))
            .child(div().flex_1().min_w(px(0.0)).child(preview))
            .child(div().w(px(420.0)).flex_none().child(editor_card));

        let mut role_groups = div().flex().flex_col().gap(px(14.0));
        for &(title, roles) in theme::ROLE_GROUPS {
            let mut grid = div().flex().flex_wrap().gap(px(7.0));
            for role in roles {
                grid = grid.child(self.theme_role_row(
                    &editor.theme,
                    *role,
                    editor.selected == *role,
                    cx,
                ));
            }
            role_groups = role_groups.child(group(
                title,
                "Each role is applied everywhere it is used",
                vec![grid.into_any_element()],
            ));
        }

        let warnings = theme::contrast_warnings(&editor.theme);
        let checks = theme::contrast_checks(&editor.theme);
        let mut contrast = div().flex().flex_col().gap(px(6.0));
        if warnings.is_empty() {
            contrast = contrast.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::success())
                    .child(format!(
                        "Contrast checks pass \u{2014} all {} pairs meet 4.5:1.",
                        checks.len()
                    )),
            );
        } else {
            contrast = contrast.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::warning())
                    .child(format!(
                        "{} contrast warning{} below 4.5:1. Suggestions are optional.",
                        warnings.len(),
                        if warnings.len() == 1 { "" } else { "s" }
                    )),
            );
            for check in warnings {
                let role = check.fg;
                let suggested = check.suggested;
                contrast = contrast.child(
                    div()
                        .flex()
                        .items_center()
                        .justify_between()
                        .gap(px(8.0))
                        .py(px(3.0))
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .gap(px(7.0))
                                .child(swatch(check.suggested))
                                .child(
                                    div()
                                        .text_size(theme::tiny())
                                        .text_color(theme::text())
                                        .child(format!("{} \u{2014} {:.2}:1", check.label, check.ratio)),
                                ),
                        )
                        .child(widgets::button_with_id(
                            format!("contrast-fix-{}", role.key()),
                            "Use suggested",
                            Tone::Subtle,
                            cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.set_theme_role(role, suggested, cx);
                            }),
                        )),
                );
            }
        }

        let mut column = div()
            .flex()
            .flex_col()
            .gap(px(16.0))
            .child(header)
            .child(identity)
            .child(controls)
            .child(role_groups)
            .child(group(
                "Accessibility",
                "WCAG contrast is checked against the current draft",
                vec![contrast.into_any_element()],
            ));
        column = column.child(
            widgets::card_pad()
                .flex()
                .items_center()
                .justify_between()
                .child(
                    div()
                        .text_size(theme::tiny())
                        .text_color(theme::muted())
                        .child("Built-in presets are read-only. Saving creates or updates a custom theme."),
                )
                .child(
                    div()
                        .flex()
                        .items_center()
                        .gap(px(6.0))
                        .child(widgets::button(
                            "Save theme",
                            Tone::Primary,
                            cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.save_theme_editor(cx);
                            }),
                        ))
                        .child(widgets::button(
                            "Cancel",
                            Tone::Ghost,
                            cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.cancel_theme_editor(cx);
                            }),
                        )),
                ),
        );
        column.into_any_element()
    }

    fn theme_role_row(
        &self,
        item: &theme::Theme,
        role: theme::Role,
        selected: bool,
        cx: &mut Context<Self>,
    ) -> AnyElement {
        let color = item.color(role);
        div()
            .id(SharedString::from(format!("theme-role-{}", role.key())))
            .flex()
            .items_center()
            .gap(px(8.0))
            .w(px(348.0))
            .min_h(px(40.0))
            .p(px(6.0))
            .rounded(px(9.0))
            .bg(if selected {
                theme::accent_rgba(0x1A)
            } else {
                theme::panel()
            })
            .border_1()
            .border_color(if selected {
                theme::accent_rgba(0x99)
            } else {
                theme::border_soft()
            })
            .cursor_pointer()
            .hover(|style| style.bg(theme::hover_bg()))
            .on_click(cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                if let Some(editor) = this.theme_editor.as_mut() {
                    editor.selected = role;
                    editor.hex_edit = false;
                    editor.hex_error = None;
                    editor.hex_text = theme::hex(editor.theme.color(role));
                }
                cx.notify();
            }))
            .child(
                div()
                    .w(px(20.0))
                    .h(px(20.0))
                    .flex_none()
                    .rounded(px(5.0))
                    .bg(rgba(color))
                    .border_1()
                    .border_color(theme::border()),
            )
            .child(
                div()
                    .flex()
                    .flex_col()
                    .min_w(px(0.0))
                    .flex_1()
                    .child(
                        div()
                            .text_size(theme::tiny())
                            .text_color(theme::dim())
                            .child(role.label()),
                    )
                    .child(
                        div()
                            .font_family(theme::MONO_FONT)
                            .text_size(theme::mono())
                            .text_color(theme::text())
                            .child(theme::hex(color)),
                    ),
            )
            .when(role.supports_alpha(), |el| {
                el.child(
                    div()
                        .font_family(theme::MONO_FONT)
                        .text_size(theme::tiny())
                        .text_color(theme::muted())
                        .child(format!("{:02X}", theme::alpha_of(color))),
                )
            })
            .when(selected, |el| el.child(widgets::dot(theme::accent_u32())))
            .into_any_element()
    }

    fn theme_color_editor(
        &self,
        editor: &crate::app::ThemeEditor,
        cx: &mut Context<Self>,
    ) -> AnyElement {
        let role = editor.selected;
        let color = editor.theme.color(role);
        let alpha = theme::alpha_of(color);
        let hex_shown = if editor.hex_edit {
            format!("{}\u{258F}", editor.hex_text)
        } else {
            theme::hex(color)
        };
        let focus = self.focus.clone();
        let mut sliders = div().flex().flex_col().gap(px(8.0));
        for (index, label) in ["R", "G", "B"].iter().enumerate() {
            let value = theme::channel_value(color, index) as i64;
            let weak = cx.entity().downgrade();
            let slider = widgets::slider(
                format!("theme-slider-{}-{index}", role.key()),
                value,
                0,
                255,
                180.0,
                move |next, _, cx| {
                    let _ = weak.update(cx, |this, cx| {
                        if let Some(editor) = this.theme_editor.as_ref() {
                            let packed = theme::with_channel(editor.theme.color(role), index, next as u8);
                            this.set_theme_role(role, packed, cx);
                        }
                    });
                },
            );
            sliders = sliders.child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(8.0))
                    .child(
                        div()
                            .w(px(16.0))
                            .text_size(theme::tiny())
                            .text_color(theme::muted())
                            .child(*label),
                    )
                    .child(slider)
                    .child(
                        div()
                            .w(px(30.0))
                            .text_size(theme::tiny())
                            .font_family(theme::MONO_FONT)
                            .text_color(theme::dim())
                            .child(value.to_string()),
                    ),
            );
        }
        if role.supports_alpha() {
            let weak = cx.entity().downgrade();
            let slider = widgets::slider(
                format!("theme-slider-{}-a", role.key()),
                alpha as i64,
                0,
                255,
                180.0,
                move |next, _, cx| {
                    let _ = weak.update(cx, |this, cx| {
                        if let Some(editor) = this.theme_editor.as_ref() {
                            let packed = theme::with_alpha(editor.theme.color(role), next as u8);
                            this.set_theme_role(role, packed, cx);
                        }
                    });
                },
            );
            sliders = sliders.child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(8.0))
                    .child(
                        div()
                            .w(px(16.0))
                            .text_size(theme::tiny())
                            .text_color(theme::muted())
                            .child("A"),
                    )
                    .child(slider)
                    .child(
                        div()
                            .w(px(30.0))
                            .text_size(theme::tiny())
                            .font_family(theme::MONO_FONT)
                            .text_color(theme::dim())
                            .child(alpha.to_string()),
                    ),
            );
        }

        let mut swatches = div().flex().flex_wrap().gap(px(5.0));
        for swatch_rgb in theme_swatches() {
            swatches = swatches.child(
                div()
                    .id(SharedString::from(format!("theme-swatch-{swatch_rgb:06X}")))
                    .w(px(18.0))
                    .h(px(18.0))
                    .rounded(px(4.0))
                    .bg(rgb(swatch_rgb))
                    .border_1()
                    .border_color(theme::border())
                    .cursor_pointer()
                    .on_click(cx.listener(
                        move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            if let Some(editor) = this.theme_editor.as_ref() {
                                let packed = theme::pack(swatch_rgb, theme::alpha_of(editor.theme.color(role)));
                                this.set_theme_role(role, packed, cx);
                            }
                        },
                    )),
            );
        }

        widgets::card_pad()
            .flex()
            .flex_col()
            .gap(px(10.0))
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .gap(px(10.0))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(9.0))
                            .child(
                                div()
                                    .w(px(48.0))
                                    .h(px(48.0))
                                    .rounded(px(10.0))
                                    .bg(rgba(color))
                                    .border_1()
                                    .border_color(theme::border()),
                            )
                            .child(
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(2.0))
                                    .child(
                                        div()
                                            .text_size(theme::small())
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(theme::text())
                                            .child(role.label()),
                                    )
                                    .child(
                                        div()
                                            .text_size(theme::tiny())
                                            .text_color(theme::muted())
                                            .child(role.key()),
                                    ),
                            ),
                    )
                    .child(widgets::button(
                        "Reset colour",
                        Tone::Subtle,
                        cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.reset_theme_role(role, cx);
                        }),
                    )),
            )
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(6.0))
                    .child(
                        div()
                            .text_size(theme::tiny())
                            .text_color(theme::muted())
                            .child("HEX"),
                    )
                    .child(
                        div()
                            .id("theme-hex-field")
                            .flex()
                            .items_center()
                            .flex_1()
                            .h(px(34.0))
                            .px(px(9.0))
                            .rounded(px(8.0))
                            .bg(theme::field())
                            .border_1()
                            .border_color(if editor.hex_edit {
                                theme::accent_rgba(0xCC)
                            } else {
                                theme::border()
                            })
                            .font_family(theme::MONO_FONT)
                            .text_size(theme::mono())
                            .text_color(theme::text())
                            .cursor_text()
                            .on_mouse_down(
                                gpui::MouseButton::Left,
                                cx.listener(move |this, _, window, cx| {
                                    if let Some(editor) = this.theme_editor.as_mut() {
                                        editor.hex_edit = true;
                                        editor.hex_text = theme::hex(editor.theme.color(role));
                                        editor.hex_fresh = false;
                                        editor.hex_error = None;
                                    }
                                    window.focus(&focus);
                                    cx.notify();
                                }),
                            )
                            .child(hex_shown),
                    )
                    .child(widgets::button(
                        "Apply HEX",
                        Tone::Ghost,
                        cx.listener(move |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                            this.commit_theme_hex(role, cx);
                        }),
                    )),
            )
            .when(editor.hex_error.is_some(), |el| {
                el.child(
                    div()
                        .text_size(theme::tiny())
                        .text_color(theme::error())
                        .child(editor.hex_error.clone().unwrap_or_default()),
                )
            })
            .child(sliders)
            .child(
                div()
                    .flex()
                    .flex_col()
                    .gap(px(5.0))
                    .child(
                        div()
                            .text_size(theme::tiny())
                            .text_color(theme::muted())
                            .child("QUICK COLOURS"),
                    )
                    .child(swatches),
            )
            .into_any_element()
    }

    fn theme_preview_card(&self, item: &theme::Theme) -> AnyElement {
        let bg = rgb(item.rgb(theme::Role::Bg));
        let panel = rgba(item.color(theme::Role::Panel));
        let panel_strong = rgba(item.color(theme::Role::PanelStrong));
        let text = rgb(item.rgb(theme::Role::Text));
        let dim = rgb(item.rgb(theme::Role::TextDim));
        let muted = rgb(item.rgb(theme::Role::TextMuted));
        let accent = rgb(item.rgb(theme::Role::Accent));
        let accent_fg = rgb(item.rgb(theme::Role::AccentFg));
        let border = rgba(item.color(theme::Role::Border));
        let field = rgba(item.color(theme::Role::Field));

        widgets::card_pad()
            .flex()
            .flex_col()
            .gap(px(10.0))
            .child(
                div()
                    .text_size(theme::tiny())
                    .text_color(theme::muted())
                    .child("LIVE PREVIEW"),
            )
            .child(
                div()
                    .rounded(px(12.0))
                    .p(px(14.0))
                    .bg(bg)
                    .border_1()
                    .border_color(border)
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .text_size(theme::h3())
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(text)
                                    .child("Home"),
                            )
                            .child(widgets::chip("Live", item.rgb(theme::Role::Success))),
                    )
                    .child(
                        div()
                            .mt(px(10.0))
                            .flex()
                            .items_start()
                            .gap(px(10.0))
                            .child(
                                div()
                                    .flex_1()
                                    .p(px(11.0))
                                    .rounded(px(10.0))
                                    .bg(panel)
                                    .border_1()
                                    .border_color(border)
                                    .child(
                                        div()
                                            .text_size(theme::small())
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(text)
                                            .child("Console ready"),
                                    )
                                    .child(
                                        div()
                                            .mt(px(3.0))
                                            .text_size(theme::tiny())
                                            .text_color(dim)
                                            .child("192.168.1.21  \u{2022}  Wi-Fi"),
                                    )
                                    .child(
                                        div()
                                            .mt(px(8.0))
                                            .flex()
                                            .items_center()
                                            .gap(px(5.0))
                                            .child(
                                                div()
                                                    .px(px(10.0))
                                                    .h(px(24.0))
                                                    .flex()
                                                    .items_center()
                                                    .rounded(px(7.0))
                                                    .bg(accent)
                                                    .text_size(theme::tiny())
                                                    .font_weight(FontWeight::SEMIBOLD)
                                                    .text_color(accent_fg)
                                                    .child("Connect"),
                                            )
                                            .child(
                                                div()
                                                    .px(px(10.0))
                                                    .h(px(24.0))
                                                    .flex()
                                                    .items_center()
                                                    .rounded(px(7.0))
                                                    .bg(panel_strong)
                                                    .border_1()
                                                    .border_color(border)
                                                    .text_size(theme::tiny())
                                                    .text_color(dim)
                                                    .child("Settings"),
                                            ),
                                    ),
                            )
                            .child(
                                div()
                                    .w(px(132.0))
                                    .p(px(9.0))
                                    .rounded(px(10.0))
                                    .bg(rgba(item.color(theme::Role::Dock)))
                                    .border_1()
                                    .border_color(border)
                                    .child(
                                        div()
                                            .flex()
                                            .justify_between()
                                            .child(swatch(item.rgb(theme::Role::Accent)))
                                            .child(swatch(item.rgb(theme::Role::Info)))
                                            .child(swatch(item.rgb(theme::Role::Success))),
                                    )
                                    .child(
                                        div()
                                            .mt(px(7.0))
                                            .text_size(px(9.0))
                                            .text_color(muted)
                                            .child("Navigation Dock"),
                                    ),
                            ),
                    )
                    .child(
                        div()
                            .mt(px(10.0))
                            .h(px(30.0))
                            .px(px(10.0))
                            .flex()
                            .items_center()
                            .rounded(px(8.0))
                            .bg(field)
                            .border_1()
                            .border_color(border)
                            .text_size(theme::tiny())
                            .text_color(muted)
                            .child("Input field"),
                    )
                    .child(
                        div()
                            .mt(px(10.0))
                            .flex()
                            .items_center()
                            .gap(px(5.0))
                            .child(widgets::chip("Success", item.rgb(theme::Role::Success)))
                            .child(widgets::chip("Warning", item.rgb(theme::Role::Warning)))
                            .child(widgets::chip("Error", item.rgb(theme::Role::Error)))
                            .child(widgets::chip("Info", item.rgb(theme::Role::Info))),
                    ),
            )
            .into_any_element()
    }

    pub(crate) fn page_advanced(&self, cx: &mut Context<Self>) -> AnyElement {
        let updates = group(
            "Updates",
            "GitHub releases",
            vec![
                self.text_row(
                    "general.update_repo",
                    "Repository",
                    "owner/name; releases carry the signed setup.exe and .sig",
                    "owner/repo",
                    220.0,
                    cx,
                ),
                self.seg_int_row(
                    "general.update_channel",
                    "Channel",
                    "Stable skips prereleases; Beta is opt-in and keeps a rollback copy",
                    &[(0, "Stable"), (1, "Beta")],
                    cx,
                ),
                self.update_panel(cx),
            ],
        );
        let shell = group(
            "Shell",
            "Appearance and startup",
            vec![
                self.seg_int_row(
                    "ui.scale",
                    "Text size",
                    "Scales every label and value in the shell",
                    &[(90, "90%"), (100, "100%"), (110, "110%"), (125, "125%")],
                    cx,
                ),
                self.toggle_row(
                    "ui.animated_background",
                    "Animated background",
                    "Aurora layer in the shell (never in the stream)",
                    cx,
                ),
                self.toggle_row(
                    "ui.reduce_motion",
                    "Reduce motion",
                    "Disable the boot animation and drift",
                    cx,
                ),
                self.toggle_row(
                    "ui.boot_animation",
                    "Boot animation",
                    "Short splash on launch",
                    cx,
                ),
                self.toggle_row(
                    "general.start_minimized",
                    "Start minimized",
                    "Open the shell minimized; use Connect from the taskbar",
                    cx,
                ),
            ],
        );

        let system = group(
            "System",
            "Detected hardware",
            vec![
                widgets::kv(
                    "GPU",
                    if self.status.gpu.is_empty() {
                        "Not detected".to_string()
                    } else {
                        self.status.gpu.clone()
                    },
                ),
                widgets::kv(
                    "VRAM",
                    if self.status.vram_mb > 0 {
                        format!("{} MB", self.status.vram_mb)
                    } else {
                        "\u{2014}".to_string()
                    },
                ),
                widgets::kv("Display", self.monitor_label()),
                widgets::kv(
                    "DLSS",
                    format!(
                        "SR {} / Frame Gen {}",
                        yes_no(self.status.dlss_sr_ready),
                        yes_no(self.status.dlss_fg_ready)
                    ),
                ),
                widgets::kv(
                    "FSR",
                    format!(
                        "SR {} / Frame Gen {}{}",
                        yes_no(self.status.fsr_sr_ready),
                        yes_no(self.status.fsr_fg_ready),
                        if self.status.fsr_provider.is_empty() {
                            String::new()
                        } else {
                            format!(" ({})", self.status.fsr_provider)
                        }
                    ),
                ),
                widgets::kv(
                    "AI surface",
                    if self.status.dx12_surface {
                        "DX12".to_string()
                    } else {
                        "D3D11 fallback".to_string()
                    },
                ),
                widgets::kv(
                    "SR backend",
                    if self.status.sr_provider.is_empty() {
                        self.status.sr_backend.clone()
                    } else {
                        format!("{} ({})", self.status.sr_backend, self.status.sr_provider)
                    },
                ),
                widgets::row(
                    "Optimize app settings",
                    "Sets transport, output and the AI stages to what this machine can hold",
                    widgets::button(
                        "Optimize",
                        Tone::Primary,
                        cx.listener(
                            |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.start_optimize(cx);
                            },
                        ),
                    ),
                ),
                widgets::kv(
                    "Processor minimum",
                    match self.system_health.min_cpu {
                        Some(value) => format!("{value}%"),
                        None => "Not exposed".to_string(),
                    },
                ),
                widgets::kv(
                    "PCIe power management",
                    match self.system_health.aspm {
                        Some(0) => "Off".to_string(),
                        Some(_) => "Enabled".to_string(),
                        None => "Not exposed".to_string(),
                    },
                ),
                widgets::kv(
                    "Wi-Fi power saving",
                    match self.system_health.wifi_power {
                        Some(0) => "Maximum performance".to_string(),
                        Some(_) => "Enabled".to_string(),
                        None => "Not exposed".to_string(),
                    },
                ),
                widgets::kv(
                    "Game DVR",
                    match self.system_health.game_dvr {
                        Some(0) => "Off".to_string(),
                        Some(_) => "On (informational)".to_string(),
                        None => "Not exposed".to_string(),
                    },
                ),
                widgets::kv(
                    "GPU scheduling (HAGS)",
                    match self.system_health.hags {
                        Some(2) => "On".to_string(),
                        Some(1) => "Off".to_string(),
                        Some(_) => "Unknown".to_string(),
                        None => "Not exposed".to_string(),
                    },
                ),
                self.toggle_row(
                    "system.auto_optimize",
                    "Optimize system before each stream",
                    "Applies the reversible Windows power tweaks before connecting and restores them on disconnect",
                    cx,
                ),
                widgets::row(
                    "Revert system optimizations",
                    "Restores the values captured before Optimize. Use this after a crash, BSOD, power loss or forced close if the settings were left active.",
                    widgets::button(
                        "Revert",
                        Tone::Subtle,
                        cx.listener(
                            |this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                                this.revert_system(cx);
                            },
                        ),
                    ),
                ),
                div()
                    .text_size(theme::tiny())
                    .text_color(rgb(theme::warning_u32()))
                    .child("Only power settings are changed. Screen timeout, display shutdown and sleep are never touched.")
                    .into_any_element(),
            ],
        );

        let pacing = group(
            "Pacing",
            "Live measurements",
            vec![
                widgets::kv("UI loop p99", format!("{:.2} ms", self.status.loop_p99)),
                widgets::kv(
                    "Cadence p50 / p99",
                    format!(
                        "{:.1} / {:.1} ms",
                        self.status.cadence_p50, self.status.cadence_p99
                    ),
                ),
                widgets::kv(
                    "Scanout",
                    if self.status.scanout_hz > 0.0 {
                        format!("{:.0} Hz", self.status.scanout_hz)
                    } else {
                        "\u{2014}".to_string()
                    },
                ),
                widgets::kv(
                    "Refresh holds",
                    format!("{:.0}/s", self.status.refresh_holds_per_s),
                ),
                widgets::kv(
                    "Excess refresh holds",
                    // A refresh repeating the last picture is expected when the
                    // source is slower than the display (30 fps on 240 Hz).
                    // Only holds beyond that budget are excess holds; they are
                    // not dropped source frames.
                    {
                        let expected = (self.status.scanout_hz - self.status.shown_fps).max(0.0);
                        format!("{:.0}/s", (self.status.refresh_holds_per_s - expected).max(0.0))
                    },
                ),
                widgets::kv("Shown", format!("{:.0} fps", self.status.shown_fps)),
                widgets::kv("Frame age", format!("{:.1} ms", self.status.age_ms)),
                widgets::kv("Present lag", format!("{:.1} ms", self.status.present_lag_ms)),
                widgets::kv(
                    "Input loop",
                    if self.status.input_avg_ms > 0.0 {
                        format!("{:.0} ms", self.status.input_avg_ms)
                    } else {
                        "\u{2014}".to_string()
                    },
                ),
                widgets::kv(
                    "Decode avg / max",
                    format!("{:.1} / {:.1} ms", self.status.decode_ms, self.status.decode_max),
                ),
                widgets::kv(
                    "Frame buffer",
                    format!("{}", self.settings.i("streaming.frame_buffer", 0)),
                ),
            ],
        );

        let diagnostics = group(
            "Diagnostics",
            "Logging",
            vec![
                self.seg_row(
                    "advanced.log_level",
                    "Log level",
                    "All adds Wi-Fi, ping, drop and timing probes; use briefly",
                    &[
                        ("Error", "error"),
                        ("Warn", "warning"),
                        ("Info", "info"),
                        ("Debug", "debug"),
                        ("All", "trace"),
                    ],
                    cx,
                ),
                widgets::row(
                    "Open settings folder",
                    crate::model::config_dir().to_string_lossy().into_owned(),
                    widgets::button("Open", Tone::Ghost, |_: &gpui::ClickEvent, _: &mut Window, _: &mut gpui::App| {
                        let _ = std::process::Command::new("explorer")
                            .arg(crate::model::config_dir())
                            .spawn();
                    }),
                ),
            ],
        );

        let reset = widgets::row(
            "Reset all settings",
            "Restores engine defaults; the current file is backed up first",
            widgets::button(
                "Reset",
                Tone::Danger,
                cx.listener(|this, _: &gpui::ClickEvent, _: &mut Window, cx: &mut Context<Self>| {
                    this.settings.reset();
                    this.persist();
                    cx.notify();
                    this.toast("Settings reset to defaults", false, cx);
                }),
            ),
        );

        let brand = group(
            "About",
            concat!("Veyla ", env!("CARGO_PKG_VERSION")),
            vec![
                widgets::kv("Product", "Veyla"),
                widgets::kv(
                    "Original project",
                    "BetterRemotePlay (trademark of the author)",
                ),
                widgets::kv("Engine", "veyla-engine.exe"),
            ],
        );

        let page = self.settings_page.min(SETTINGS_PAGES.len() - 1);
        let theme_picker = self.theme_group(cx);
        let mut column = div()
            .flex()
            .flex_col()
            .gap(px(20.0))
            .child(widgets::page_title("Settings", SETTINGS_PAGES[page].1));
        column = match page {
            0 => column.child(theme_picker).child(shell),
            1 => column.child(self.console_setup(cx)),
            2 => column.child(updates),
            3 => column.child(system).child(pacing),
            4 => column.child(diagnostics).child(widgets::card_pad().child(reset)),
            _ => column.child(brand),
        };
        column.into_any_element()
    }
}

fn update_orb(accent: u32, fast: bool, seed: u32) -> AnyElement {
    div()
        .relative()
        .flex_none()
        .w(px(52.0))
        .h(px(52.0))
        .child(
            div()
                .absolute()
                .left(px(3.0))
                .top(px(3.0))
                .w(px(46.0))
                .h(px(46.0))
                .rounded(px(23.0))
                .bg(rgba((accent << 8) | 0x1E)),
        )
        .child(
            div()
                .absolute()
                .left(px(22.0))
                .top(px(22.0))
                .w(px(8.0))
                .h(px(8.0))
                .rounded(px(4.0))
                .bg(rgba((accent << 8) | 0xF0))
                .with_animation(
                    SharedString::from(format!("update-orbit-{seed}-{accent}")),
                    Animation::new(Duration::from_millis(if fast { 1100 } else { 2400 }))
                        .repeat(),
                    move |el, t| {
                        let angle = t * std::f32::consts::TAU;
                        el.left(px(22.0 + angle.cos() * 18.0))
                            .top(px(22.0 + angle.sin() * 18.0))
                    },
                ),
        )
        .child(
            div()
                .absolute()
                .left(px(19.0))
                .top(px(19.0))
                .w(px(14.0))
                .h(px(14.0))
                .rounded(px(7.0))
                .bg(rgba((accent << 8) | 0xCC))
                .with_animation(
                    SharedString::from(format!("update-core-{seed}-{accent}")),
                    Animation::new(Duration::from_millis(if fast { 800 } else { 3000 }))
                        .repeat(),
                    |el, t| {
                        let pulse = 0.5 + 0.5 * (t * std::f32::consts::TAU).sin();
                        el.opacity(0.55 + 0.45 * pulse)
                    },
                ),
        )
        .into_any_element()
}

fn address_for(settings: &crate::model::Settings) -> String {
    let address = settings.s("console.address", "");
    if address.is_empty() {
        "Not configured".to_string()
    } else {
        address
    }
}

fn yes_no(value: bool) -> &'static str {
    if value {
        "On"
    } else {
        "Off"
    }
}
