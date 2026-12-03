//! Small styled building blocks shared by every page.

use gpui::{
    div, hsla, point, prelude::*, px, rgba, rgb, App, BoxShadow, Context, Div, FontWeight,
    InteractiveElement, IntoElement, Render, SharedString, StatefulInteractiveElement, Window,
};
use gpui::{AnyElement, ClickEvent};

use crate::theme;
use std::rc::Rc;

/// Marker value for the slider drag. Each slider carries its key so a drag that
/// started on one row cannot move another one while the pointer passes over it.
pub struct SliderDrag(pub SharedString);

struct SliderGhost;

impl Render for SliderGhost {
    fn render(&mut self, _: &mut Window, _: &mut Context<Self>) -> impl IntoElement {
        div().w(px(0.0)).h(px(0.0))
    }
}

/// Horizontal value bar: click anywhere to jump, drag for continuous changes.
/// The keyboard/numeric entry lives in the row that owns the slider.
pub fn slider(
    id: impl Into<SharedString>,
    value: i64,
    min: i64,
    max: i64,
    width: f32,
    on_set: impl Fn(i64, &mut Window, &mut App) + 'static,
) -> AnyElement {
    let id: SharedString = id.into();
    let on_set: Rc<dyn Fn(i64, &mut Window, &mut App)> = Rc::new(on_set);
    let span = (max - min).max(1) as f32;
    let t = (((value - min) as f32) / span).clamp(0.0, 1.0);
    let knob_x = (width - 16.0) * t;

    let drag_set = on_set.clone();
    let drag_id = id.clone();
    let drag = move |event: &gpui::DragMoveEvent<SliderDrag>, window: &mut Window, cx: &mut App| {
        let current = event.drag(&*cx).0.clone();
        if current != drag_id {
            return;
        }
        let x = event.event.position.x - event.bounds.left();
        let frac = (x / event.bounds.size.width.max(px(1.0))).clamp(0.0, 1.0);
        let value = min + (frac * span).round() as i64;
        drag_set(value.clamp(min, max), window, cx);
    };

    const CELLS: usize = 40;
    let mut cells = div().absolute().left(px(0.0)).top(px(0.0)).w(px(width)).h(px(22.0)).flex();
    for index in 0..CELLS {
        let set = on_set.clone();
        let step = min + ((index as f32 / (CELLS - 1) as f32) * span).round() as i64;
        cells = cells.child(
            div()
                .id(SharedString::from(format!("slider-cell-{id}-{index}")))
                .flex_1()
                .h_full()
                .cursor_pointer()
                .on_click(move |_: &ClickEvent, window: &mut Window, cx: &mut App| {
                    set(step.clamp(min, max), window, cx);
                }),
        );
    }

    div()
        .id(SharedString::from(format!("slider-{id}")))
        .relative()
        .w(px(width))
        .h(px(22.0))
        .cursor_pointer()
        .on_drag(SliderDrag(id), |_, _, _window, cx| {
            cx.new(|_| SliderGhost)
        })
        .on_drag_move::<SliderDrag>(drag)
        .child(
            div()
                .absolute()
                .left(px(0.0))
                .top(px(9.0))
                .w(px(width))
                .h(px(4.0))
                .rounded(px(2.0))
                .bg(theme::ink_rgba(0x1F)),
        )
        .child(
            div()
                .absolute()
                .left(px(0.0))
                .top(px(9.0))
                .w(px(knob_x + 8.0))
                .h(px(4.0))
                .rounded(px(2.0))
                .bg(theme::accent_rgba(0xFF)),
        )
        .child(
            div()
                .absolute()
                .left(px(knob_x))
                .top(px(4.0))
                .w(px(16.0))
                .h(px(14.0))
                .rounded(px(7.0))
                .bg(theme::text())
                .shadow_sm(),
        )
        .child(cells)
        .into_any_element()
}

/// One card look for the whole shell: a translucent frost over the aurora
/// (the moving background stays visible through it), a hairline border and a
/// soft gaussian rim instead of an opaque slab. Every panel, tile and preset
/// on every page is built from this so the pages read as one surface.
pub fn card() -> Div {
    div()
        .rounded(px(16.0))
        .border_1()
        .border_color(theme::border())
        .bg(theme::panel())
        .shadow(vec![
            BoxShadow {
                color: hsla(0.0, 0.0, 0.0, 0.28),
                offset: point(px(0.0), px(16.0)),
                blur_radius: px(52.0),
                spread_radius: px(-22.0),
            },
            BoxShadow {
                color: hsla(0.72, 0.70, 0.62, 0.05),
                offset: point(px(0.0), px(0.0)),
                blur_radius: px(60.0),
                spread_radius: px(-28.0),
            },
        ])
}

pub fn card_pad() -> Div {
    card().p(px(20.0))
}

pub fn divider() -> AnyElement {
    div().h(px(1.0)).w_full().bg(theme::separator()).into_any_element()
}

pub fn page_title(title: &'static str, subtitle: &'static str) -> AnyElement {
    div()
        .flex()
        .flex_col()
        .gap(px(6.0))
        .child(
            div()
                .text_size(theme::h1())
                .font_weight(FontWeight::SEMIBOLD)
                .text_color(theme::text())
                .child(title),
        )
        // An empty subtitle draws an empty line of text and leaves a gap; skip
        // it so a page can show just its name.
        .when(!subtitle.trim().is_empty(), |el| {
            el.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::dim())
                    .child(subtitle),
            )
        })
        .into_any_element()
}

pub fn section(title: impl Into<SharedString>, hint: impl Into<SharedString>) -> AnyElement {
    let title: SharedString = title.into();
    let hint: SharedString = hint.into();
    div()
        .flex()
        .items_center()
        .justify_between()
        .gap(px(12.0))
        .child(
            div()
                .flex()
                .items_center()
                .gap(px(10.0))
                .child(
                    div()
                        .text_size(theme::tiny())
                        .font_weight(FontWeight::SEMIBOLD)
                        .text_color(theme::accent())
                        .child(title.to_uppercase()),
                )
                .child(div().h(px(1.0)).w(px(28.0)).bg(theme::accent_rgba(0x40))),
        )
        .child(
            div()
                .text_size(theme::tiny())
                .text_color(theme::muted())
                .child(hint),
        )
        .into_any_element()
}

/// One settings row: label + explanation on the left, control on the right.
pub fn row(label: impl Into<SharedString>, hint: impl Into<SharedString>, control: AnyElement) -> AnyElement {
    div()
        .flex()
        .items_center()
        .justify_between()
        .gap(px(24.0))
        .py(px(12.0))
        .child(
            div()
                .flex()
                .flex_col()
                .gap(px(3.0))
                .flex_1()
                .min_w(px(0.0))
                .child(
                    div()
                        .text_size(theme::body())
                        .font_weight(FontWeight::MEDIUM)
                        .text_color(theme::text())
                        .child(label.into()),
                )
                .child(
                    div()
                        .text_size(theme::small())
                        .text_color(theme::muted())
                        .child(hint.into()),
                ),
        )
        .child(div().flex_none().child(control))
        .into_any_element()
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Tone {
    Primary,
    Ghost,
    Danger,
    Subtle,
}

pub fn button(
    label: impl Into<SharedString>,
    tone: Tone,
    on_click: impl Fn(&ClickEvent, &mut Window, &mut App) + 'static,
) -> AnyElement {
    let label: SharedString = label.into();
    let element_id = SharedString::from(format!("btn-{label}"));
    button_with_id(element_id, label, tone, on_click)
}

/// Same button, but with an explicit element id. Lists that repeat a label
/// ("Apply" once per row) must not share one id: GPUI keeps hover and press
/// state per id, so shared ids make every copy react at once.
pub fn button_with_id(
    id: impl Into<SharedString>,
    label: impl Into<SharedString>,
    tone: Tone,
    on_click: impl Fn(&ClickEvent, &mut Window, &mut App) + 'static,
) -> AnyElement {
    let label: SharedString = label.into();
    let element_id: SharedString = id.into();
    let (bg, fg, border) = match tone {
        Tone::Primary => (theme::accent_packed(0xFF), theme::accent_fg_u32(), 0),
        Tone::Ghost => (theme::ink_packed(0x0F), theme::text_u32(), theme::border_packed()),
        Tone::Danger => (
            theme::alpha_color(theme::Role::Error, 0x1F),
            theme::error_u32(),
            theme::alpha_color(theme::Role::Error, 0x55),
        ),
        Tone::Subtle => (0, theme::dim_u32(), 0),
    };
    let hover = match tone {
        Tone::Primary => theme::accent_hover_packed(),
        Tone::Ghost => theme::ink_packed(0x1A),
        Tone::Danger => theme::alpha_color(theme::Role::Error, 0x33),
        Tone::Subtle => theme::ink_packed(0x0F),
    };
    div()
        .id(element_id)
        .flex()
        .items_center()
        .justify_center()
        .gap(px(8.0))
        .h(px(40.0))
        .px(px(18.0))
        .rounded(px(11.0))
        .bg(rgba(bg))
        .when(border != 0, |el| el.border_1().border_color(rgba(border)))
        .text_size(theme::small())
        .font_weight(FontWeight::SEMIBOLD)
        .text_color(rgb(fg))
        .cursor_pointer()
        .hover(move |s| s.bg(rgba(hover)))
        .active(|s| s.opacity(0.82))
        .on_click(on_click)
        .child(label)
        .into_any_element()
}

/// Compact action used inside dense cards (theme presets, profile rows). It
/// keeps the same tone language as the main button without forcing a 40 px
/// control into a 200 px card.
pub fn button_compact(
    id: impl Into<SharedString>,
    label: impl Into<SharedString>,
    tone: Tone,
    on_click: impl Fn(&ClickEvent, &mut Window, &mut App) + 'static,
) -> AnyElement {
    let label: SharedString = label.into();
    let (bg, fg, border) = match tone {
        Tone::Primary => (theme::accent_packed(0xFF), theme::accent_fg_u32(), 0),
        Tone::Ghost => (theme::ink_packed(0x0F), theme::text_u32(), theme::border_packed()),
        Tone::Danger => (
            theme::alpha_color(theme::Role::Error, 0x1F),
            theme::error_u32(),
            theme::alpha_color(theme::Role::Error, 0x55),
        ),
        Tone::Subtle => (0, theme::dim_u32(), 0),
    };
    let hover = match tone {
        Tone::Primary => theme::accent_hover_packed(),
        Tone::Ghost => theme::ink_packed(0x1A),
        Tone::Danger => theme::alpha_color(theme::Role::Error, 0x33),
        Tone::Subtle => theme::ink_packed(0x0F),
    };
    div()
        .id(id.into())
        .flex()
        .items_center()
        .justify_center()
        .h(px(30.0))
        .px(px(10.0))
        .rounded(px(8.0))
        .bg(rgba(bg))
        .when(border != 0, |el| el.border_1().border_color(rgba(border)))
        .text_size(theme::tiny())
        .font_weight(FontWeight::SEMIBOLD)
        .text_color(rgb(fg))
        .cursor_pointer()
        .hover(move |s| s.bg(rgba(hover)))
        .active(|s| s.opacity(0.82))
        .on_click(on_click)
        .child(label)
        .into_any_element()
}

pub fn switch(
    id: impl Into<SharedString>,
    on: bool,
    on_click: impl Fn(&ClickEvent, &mut Window, &mut App) + 'static,
) -> AnyElement {
    switch_enabled(id, on, true, on_click)
}

pub fn switch_enabled(
    id: impl Into<SharedString>,
    on: bool,
    enabled: bool,
    on_click: impl Fn(&ClickEvent, &mut Window, &mut App) + 'static,
) -> AnyElement {
    div()
        .id(id.into())
        .w(px(46.0))
        .h(px(26.0))
        .rounded(px(13.0))
        .bg(if !enabled {
            theme::ink_rgba(0x0A)
        } else if on {
            theme::accent_rgba(0xFF)
        } else {
            theme::ink_rgba(0x1F)
        })
        .when(enabled, |el| el.cursor_pointer())
        .when(enabled, |el| {
            el.hover(move |s| {
                if on {
                    s.bg(theme::accent_hover())
                } else {
                    s.bg(theme::ink_rgba(0x2A))
                }
            })
            .on_click(on_click)
        })
        .child(
            div()
                .w(px(20.0))
                .h(px(20.0))
                .mt(px(3.0))
                .ml(px(if on { 23.0 } else { 3.0 }))
                .rounded(px(10.0))
                .bg(if !enabled {
                    theme::disabled_text()
                } else if on {
                    theme::accent_fg()
                } else {
                    theme::text()
                })
                .when(on, |el| el.shadow_sm()),
        )
        .into_any_element()
}

pub fn chip(label: impl Into<SharedString>, color: u32) -> AnyElement {
    div()
        .flex()
        .items_center()
        .h(px(24.0))
        .px(px(10.0))
        .rounded(px(6.0))
        .bg(rgba((color << 8) | 0x22))
        .border_1()
        .border_color(rgba((color << 8) | 0x44))
        .text_size(theme::tiny())
        .font_weight(FontWeight::MEDIUM)
        .text_color(rgb(color))
        .child(label.into())
        .into_any_element()
}

pub fn dot(color: u32) -> AnyElement {
    div()
        .w(px(7.0))
        .h(px(7.0))
        .rounded(px(4.0))
        .bg(rgb(color))
        .into_any_element()
}

pub fn stat_tile(label: &'static str, value: impl Into<SharedString>, color: u32) -> AnyElement {
    card()
        .flex()
        .flex_col()
        .gap(px(6.0))
        .flex_1()
        .min_w(px(0.0))
        .p(px(14.0))
        .child(
            div()
                .text_size(theme::tiny())
                .text_color(theme::muted())
                .child(label.to_uppercase()),
        )
        .child(
            div()
                .font_family(theme::MONO_FONT)
                .text_size(px(17.0))
                .font_weight(FontWeight::MEDIUM)
                .text_color(rgb(color))
                .child(value.into()),
        )
        .into_any_element()
}

pub fn kv(label: &'static str, value: impl Into<SharedString>) -> AnyElement {
    div()
        .flex()
        .items_center()
        .justify_between()
        .py(px(6.0))
        .child(
            div()
                .text_size(theme::small())
                .text_color(theme::muted())
                .child(label),
        )
        .child(
            div()
                .font_family(theme::MONO_FONT)
                .text_size(theme::mono())
                .text_color(theme::dim())
                .child(value.into()),
        )
        .into_any_element()
}

pub fn logo_mark(size: f32) -> AnyElement {
    div()
        .w(px(size))
        .h(px(size))
        .rounded(px(size * 0.28))
        .bg(gpui::linear_gradient(
            140.0,
            gpui::linear_color_stop(theme::accent_rgba(0xFF), 0.0),
            gpui::linear_color_stop(theme::accent_deep_rgba(0xFF), 1.0),
        ))
        .flex()
        .items_center()
        .justify_center()
        .shadow_lg()
        .child(
            div()
                .text_size(px(size * 0.46))
                .font_weight(FontWeight::BOLD)
                .text_color(theme::accent_fg())
                // Same 0.6% optical nudge as tools/make_logo_icon.py: a V's
                // mass sits in the upper strokes, so a text-centred glyph reads
                // high. Keep the window icon and this mark identical.
                .relative()
                .top(px(size * 0.006))
                .child("V"),
        )
        .into_any_element()
}
