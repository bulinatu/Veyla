//! Veyla installer front-end. Uses the same GPUI theme, typography and frost
//! language as the application while the shared engine in `core` owns every
//! install/update/repair/uninstall operation.

use std::ffi::OsString;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use gpui::{
    div, prelude::*, px, relative, rgba, AnyElement, ClickEvent, Context, FontWeight, Window,
};
use veyla_setup::core::{self, Mode, Options, Outcome, Phase};

use crate::{background, theme, widgets};

pub fn fatal(message: &str) {
    core::log(&format!("fatal: {message}"));
    let body = wide(message);
    let title = wide("Veyla Setup");
    unsafe {
        windows_sys::Win32::UI::WindowsAndMessaging::MessageBoxW(
            std::ptr::null_mut(),
            body.as_ptr(),
            title.as_ptr(),
            windows_sys::Win32::UI::WindowsAndMessaging::MB_OK
                | windows_sys::Win32::UI::WindowsAndMessaging::MB_ICONERROR,
        );
    }
}

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

pub fn parse_options(args: impl Iterator<Item = OsString>) -> Result<Options, String> {
    let mut options = Options::default();
    let mut explicit_mode = false;
    let mut args = args.peekable();
    while let Some(argument) = args.next() {
        let text = argument.to_string_lossy();
        let value = |prefix: &str| text.strip_prefix(prefix).map(str::to_string);
        if let Some(value) = value("--mode=") {
            options.mode = match value.as_str() {
                "install" => Mode::Install,
                "update" => Mode::Update,
                "repair" => Mode::Repair,
                "uninstall" => Mode::Uninstall,
                "maintenance" => Mode::Maintenance,
                "dependencies" => Mode::Dependencies,
                _ => return Err(format!("Unknown installer mode: {value}")),
            };
            explicit_mode = true;
        } else if let Some(value) = value("--dir=") {
            if value.is_empty() {
                return Err("--dir requires a folder.".into());
            }
            options.dir = Some(PathBuf::from(value));
        } else if text == "--dir" {
            let value = args.next().ok_or("--dir requires a folder.")?;
            options.dir = Some(PathBuf::from(value));
        } else if let Some(value) = value("--wait-pid=") {
            options.wait_pid = value.parse().map_err(|_| "Invalid --wait-pid.")?;
        } else if let Some(value) = value("--version=") {
            options.expected_version = Some(value);
        } else if let Some(value) = value("--components-manifest=") {
            options.components_manifest = Some(PathBuf::from(value));
        } else if text == "--components-manifest" {
            let value = args.next().ok_or("--components-manifest requires a file.")?;
            options.components_manifest = Some(PathBuf::from(value));
        } else if let Some(value) = value("--components-signature=") {
            options.components_signature = Some(PathBuf::from(value));
        } else if let Some(value) = value("--components-url=") {
            options.components_url = Some(value);
        } else if let Some(value) = value("--components-cache=") {
            options.components_cache = Some(PathBuf::from(value));
        } else if text == "--offline-components" {
            options.offline_components = true;
        } else if text == "--ai-runtime" {
            options.install_ai_runtime = true;
        } else if text == "--no-ai-runtime" {
            options.install_ai_runtime = false;
        } else if text == "--allow-downgrade" {
            options.allow_downgrade = true;
        } else if text == "--headless" {
            options.headless = true;
        } else if text == "--yes" {
            options.yes = true;
        } else if text == "--from-temp" {
            options.from_temp = true;
        } else if text == "--no-launch" {
            options.no_launch = true;
        } else if text == "--elevated" {
            // Internal marker from an elevation relaunch; no action needed.
        } else {
            return Err(format!("Unknown installer argument: {text}"));
        }
    }

    let self_dir = std::env::current_exe()
        .ok()
        .and_then(|path| path.parent().map(Path::to_path_buf));
    let self_is_installed = self_dir
        .as_ref()
        .map(|dir| {
            dir.join(core::MANIFEST_FILE).exists() && dir.join(core::APP_EXE).exists()
        })
        .unwrap_or(false);

    if !explicit_mode {
        options.mode = if self_is_installed {
            Mode::Maintenance
        } else {
            Mode::Install
        };
    }

    if matches!(options.mode, Mode::Update | Mode::Repair | Mode::Uninstall | Mode::Dependencies)
        && options.dir.is_none()
    {
        options.dir = self_dir
            .clone()
            .filter(|dir| dir.join(core::MANIFEST_FILE).exists())
            .or_else(core::existing_install_from_registry);
    }
    if matches!(options.mode, Mode::Update | Mode::Repair | Mode::Uninstall | Mode::Dependencies)
        && options.dir.is_none()
    {
        return Err("This operation needs the existing Veyla installation folder.".into());
    }
    if options.headless && !options.yes {
        return Err("Headless operations require --yes.".into());
    }
    Ok(options)
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Screen {
    Welcome,
    Location,
    Shortcuts,
    Progress,
    Finish,
    Error,
    Maintenance,
    Repair,
    Uninstall,
}

#[derive(Default)]
struct TaskState {
    phase: String,
    fraction: f32,
    message: String,
    done: bool,
    error: Option<String>,
    outcome: Option<Outcome>,
}

pub struct SetupApp {
    options: Options,
    screen: Screen,
    target: PathBuf,
    install_path: String,
    current_version: String,
    new_version: String,
    start_menu: bool,
    desktop: bool,
    launch_after: bool,
    remove_user_data: bool,
    form_error: Option<String>,
    can_stop: bool,
    busy: bool,
    phase: String,
    fraction: f32,
    message: String,
    result: Option<Outcome>,
    error: Option<String>,
    task: Option<Arc<Mutex<TaskState>>>,
}

impl SetupApp {
    pub fn new(options: Options, cx: &mut Context<Self>) -> Self {
        theme::set_theme(theme::resolve_active("", 0, &[]));
        theme::set_text_scale(100);
        let target = options
            .dir
            .clone()
            .unwrap_or_else(core::initial_install_dir);
        let current_version = core::installed_manifest(&target)
            .map(|manifest| manifest.version)
            .or_else(|| core::read_state(&target).map(|state| state.version))
            .unwrap_or_default();
        let new_version = options
            .expected_version
            .clone()
            .unwrap_or_else(|| env!("CARGO_PKG_VERSION").to_string());
        let saved_state = core::read_state(&target);
        let state = saved_state.clone().unwrap_or_default();
        let screen = match options.mode {
            Mode::Update => Screen::Progress,
            Mode::Repair => Screen::Repair,
            Mode::Uninstall => Screen::Uninstall,
            Mode::Maintenance => Screen::Maintenance,
            Mode::Install => Screen::Welcome,
            Mode::Dependencies => Screen::Progress,
        };
        let app = Self {
            options: options.clone(),
            screen,
            target: target.clone(),
            install_path: target.to_string_lossy().into_owned(),
            current_version,
            new_version,
            start_menu: if saved_state.is_some() { state.start_menu } else { true },
            desktop: state.desktop,
            launch_after: true,
            remove_user_data: false,
            form_error: None,
            can_stop: false,
            busy: false,
            phase: Phase::Preparing.label().to_string(),
            fraction: 0.0,
            message: "Preparing setup".into(),
            result: None,
            error: None,
            task: None,
        };
        if options.mode == Mode::Update {
            let handle = cx.entity().downgrade();
            cx.spawn(async move |_, cx| {
                cx.background_executor()
                    .timer(Duration::from_millis(350))
                    .await;
                let _ = handle.update(cx, |this, cx| this.start_task(cx));
            })
            .detach();
        }
        app
    }

    fn close(&mut self, cx: &mut Context<Self>) {
        if self.options.from_temp && self.options.mode == Mode::Uninstall {
            core::schedule_self_delete();
        }
        cx.quit();
    }

    fn start_task(&mut self, cx: &mut Context<Self>) {
        if self.busy {
            return;
        }
        if matches!(
            self.options.mode,
            Mode::Install | Mode::Update | Mode::Repair | Mode::Dependencies
        ) {
            let target = PathBuf::from(&self.install_path);
            if let Err(error) = core::validate_install_path(&target) {
                self.form_error = Some(error);
                cx.notify();
                return;
            }
        }
        if self.options.mode == Mode::Uninstall {
            let running = core::veyla_processes_running();
            if !running.is_empty() && !self.can_stop {
                self.form_error = Some(format!(
                    "Close {} before removing Veyla, or use Stop Veyla and continue.",
                    running.join(", ")
                ));
                self.can_stop = true;
                cx.notify();
                return;
            }
            if self.can_stop && !running.is_empty() {
                let _ = core::stop_veyla_processes();
                std::thread::sleep(Duration::from_millis(700));
            }
        }
        self.can_stop = false;
        self.form_error = None;
        self.busy = true;
        self.screen = Screen::Progress;
        self.phase = Phase::Preparing.label().to_string();
        self.fraction = 0.0;
        self.message = "Preparing".into();
        self.result = None;
        self.error = None;
        let shared = Arc::new(Mutex::new(TaskState::default()));
        self.task = Some(shared.clone());
        let options = Options {
            dir: Some(PathBuf::from(&self.install_path)),
            ..self.options.clone()
        };
        let target = PathBuf::from(&self.install_path);
        let start_menu = self.start_menu;
        let desktop = self.desktop;
        let remove_user_data = self.remove_user_data;
        let task = shared.clone();
        std::thread::spawn(move || {
            let progress = |phase: Phase, fraction: f32, message: &str| {
                if let Ok(mut state) = task.lock() {
                    state.phase = phase.label().to_string();
                    state.fraction = fraction;
                    state.message = message.to_string();
                }
            };
            let result = match options.mode {
                Mode::Install | Mode::Update => core::install_or_update(
                    &options,
                    &target,
                    start_menu,
                    desktop,
                    false,
                    &progress,
                ),
                Mode::Repair => core::repair(&options, &target, &progress),
                Mode::Uninstall => core::uninstall(&options, &target, remove_user_data, &progress),
                Mode::Maintenance => Err("Maintenance mode has no operation.".into()),
                Mode::Dependencies => (|| -> Result<Outcome, String> {
                    let report = veyla_setup::dependencies::ensure_from_options(
                        &options, &target, &progress,
                    )?
                    .ok_or("No dependency manifest was supplied.")?;
                    let version = std::fs::read_to_string(target.join("version.txt"))
                        .unwrap_or_default()
                        .trim()
                        .to_string();
                    Ok(Outcome {
                        mode: Mode::Dependencies,
                        version,
                        install_dir: target.clone(),
                        files_written: 0,
                        files_removed: 0,
                        warning: (!report.is_empty()).then_some(report),
                    })
                })(),
            };
            let mut state = task.lock().unwrap();
            state.done = true;
            state.fraction = 1.0;
            match result {
                Ok(outcome) => {
                    state.phase = "Complete".into();
                    state.message = "Complete".into();
                    state.outcome = Some(outcome);
                }
                Err(error) => {
                    state.phase = "Error".into();
                    state.message = "Setup stopped".into();
                    state.error = Some(error);
                }
            }
        });
        let handle = cx.entity().downgrade();
        cx.spawn(async move |_, cx| loop {
            cx.background_executor()
                .timer(Duration::from_millis(100))
                .await;
            let done = handle
                .update(cx, |this, cx| this.sync_task(cx))
                .unwrap_or(true);
            if done {
                break;
            }
        })
        .detach();
        cx.notify();
    }

    fn sync_task(&mut self, cx: &mut Context<Self>) -> bool {
        let Some(task) = self.task.as_ref() else {
            return true;
        };
        let (done, phase, fraction, message, error, outcome) = {
            let state = task.lock().unwrap();
            (
                state.done,
                state.phase.clone(),
                state.fraction,
                state.message.clone(),
                state.error.clone(),
                state.outcome.clone(),
            )
        };
        self.phase = phase;
        self.fraction = fraction;
        self.message = message;
        if !done {
            cx.notify();
            return false;
        }
        self.busy = false;
        self.error = error.clone();
        self.result = outcome.clone();
        if let Some(outcome) = outcome {
            self.current_version = outcome.version.clone();
            self.screen = Screen::Finish;
            if self.launch_after && self.options.mode != Mode::Uninstall {
                let target = self.target.clone();
                cx.spawn(async move |this, cx| {
                    cx.background_executor()
                        .timer(Duration::from_millis(1200))
                        .await;
                    match core::launch_app(&target) {
                        Ok(()) => {
                            let _ = this.update(cx, |this, cx| this.close(cx));
                        }
                        Err(error) => {
                            let _ = this.update(cx, |this, cx| {
                                this.error = Some(error);
                                this.screen = Screen::Error;
                                cx.notify();
                            });
                        }
                    }
                })
                .detach();
            }
        } else {
            self.screen = Screen::Error;
        }
        cx.notify();
        true
    }

    fn screen_title(&self) -> (&'static str, &'static str) {
        match self.screen {
            Screen::Welcome => ("Install Veyla", "Remote Play, rebuilt for the desktop."),
            Screen::Location => ("Choose a folder", "Veyla installs per user by default."),
            Screen::Shortcuts => ("Shortcuts", "Choose how Veyla appears on this PC."),
            Screen::Progress => match self.options.mode {
                Mode::Update => ("Updating Veyla", "The signed package is being applied."),
                Mode::Repair => ("Repairing Veyla", "Checking and restoring installed files."),
                Mode::Uninstall => ("Removing Veyla", "Cleaning up this installation."),
                _ => ("Installing Veyla", "The signed package is being applied."),
            },
            Screen::Finish => match self.options.mode {
                Mode::Update => ("Veyla is up to date", "The update completed successfully."),
                Mode::Repair => ("Veyla is repaired", "Installed files are verified."),
                Mode::Uninstall => ("Veyla was removed", "The application files are gone."),
                _ => ("Veyla is installed", "You are ready to play."),
            },
            Screen::Error => ("Setup could not finish", "Nothing was reported as successful."),
            Screen::Maintenance => ("Veyla is installed", "Repair or remove this installation."),
            Screen::Repair => ("Repair Veyla", "Restore missing or damaged files."),
            Screen::Uninstall => ("Remove Veyla", "Remove the application from this PC."),
        }
    }

    fn step_index(&self) -> usize {
        match self.screen {
            Screen::Welcome => 0,
            Screen::Location => 1,
            Screen::Shortcuts => 2,
            Screen::Progress | Screen::Finish => 3,
            _ => 0,
        }
    }

    fn header(&self, cx: &mut Context<Self>) -> AnyElement {
        div()
            .absolute()
            .top(px(0.0))
            .left(px(0.0))
            .right(px(0.0))
            .h(px(70.0))
            .flex()
            .items_center()
            .gap(px(12.0))
            .px(px(26.0))
            .child(widgets::logo_mark(30.0))
            .child(
                div()
                    .flex()
                    .items_baseline()
                    .gap(px(8.0))
                    .child(
                        div()
                            .text_size(theme::h3())
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text())
                            .child("Veyla"),
                    )
                    .child(
                        div()
                            .text_size(theme::small())
                            .text_color(theme::dim())
                            .child("Setup"),
                    ),
            )
            .child(
                div()
                    .ml_auto()
                    .flex()
                    .items_center()
                    .gap(px(12.0))
                    .child(
                        div()
                            .px(px(10.0))
                            .py(px(5.0))
                            .rounded(px(999.0))
                            .border_1()
                            .border_color(rgba(0xFFFFFF18))
                            .bg(rgba(0xFFFFFF08))
                            .text_size(theme::tiny())
                            .font_weight(FontWeight::MEDIUM)
                            .text_color(theme::dim())
                            .child(env!("CARGO_PKG_VERSION")),
                    )
                    .child(
                        div()
                            .id("setup-close")
                            .w(px(30.0))
                            .h(px(30.0))
                            .rounded(px(9.0))
                            .flex()
                            .items_center()
                            .justify_center()
                            .cursor_pointer()
                            .text_color(theme::dim())
                            .hover(|style| style.bg(rgba(0xFFFFFF12)).text_color(theme::text()))
                            .on_click(cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                                this.close(cx)
                            }))
                            .child("\u{2715}"),
                    ),
            )
            .into_any_element()
    }

    fn stepper(&self) -> AnyElement {
        if !matches!(
            self.screen,
            Screen::Welcome | Screen::Location | Screen::Shortcuts | Screen::Progress | Screen::Finish
        ) {
            return div().into_any_element();
        }
        let index = self.step_index();
        let labels = ["Welcome", "Location", "Shortcuts", "Install"];
        let mut row = div().flex().items_center().gap(px(10.0));
        for (step, label) in labels.iter().enumerate() {
            let active = step <= index;
            row = row
                .child(
                    div()
                        .flex()
                        .items_center()
                        .gap(px(7.0))
                        .child(
                            div()
                                .w(px(8.0))
                                .h(px(8.0))
                                .rounded(px(999.0))
                                .bg(if active {
                                    theme::accent_rgba(0xFF)
                                } else {
                                    rgba(0xFFFFFF22)
                                }),
                        )
                        .child(
                            div()
                                .text_size(theme::tiny())
                                .font_weight(if step == index {
                                    FontWeight::SEMIBOLD
                                } else {
                                    FontWeight::MEDIUM
                                })
                                .text_color(if active { theme::text() } else { theme::muted() })
                                .child(*label),
                        ),
                )
                .when(step + 1 < labels.len(), |el| {
                    el.child(div().w(px(28.0)).h(px(1.0)).bg(rgba(0xFFFFFF10)))
                });
        }
        row.into_any_element()
    }

    fn body(&self, cx: &mut Context<Self>) -> AnyElement {
        match self.screen {
            Screen::Welcome => self.body_welcome(),
            Screen::Location => self.body_location(cx),
            Screen::Shortcuts => self.body_shortcuts(cx),
            Screen::Progress => self.body_progress(),
            Screen::Finish => self.body_finish(),
            Screen::Error => self.body_error(),
            Screen::Maintenance => self.body_maintenance(),
            Screen::Repair => self.body_repair(),
            Screen::Uninstall => self.body_uninstall(cx),
        }
    }

    fn body_welcome(&self) -> AnyElement {
        let existing = !self.current_version.is_empty();
        let mut card = widgets::card()
            .p(px(26.0))
            .flex()
            .flex_col()
            .gap(px(14.0))
            .child(
                div()
                    .text_size(theme::small())
                    .font_weight(FontWeight::SEMIBOLD)
                    .text_color(theme::accent())
                    .child("DESKTOP STREAMING"),
            )
            .child(
                div()
                    .text_size(theme::h2())
                    .font_weight(FontWeight::SEMIBOLD)
                    .text_color(theme::text())
                    .child(if existing {
                        "A newer Veyla is ready for this PC."
                    } else {
                        "Veyla brings your PS5 to this desktop."
                    }),
            )
            .child(
                div()
                    .text_size(theme::body())
                    .text_color(theme::dim())
                    .child(
                        "Low-latency Remote Play, native DLSS and FSR upscaling, frame generation and a control center built for a controller.",
                    ),
            )
            .child(widgets::divider())
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .flex()
                            .flex_col()
                            .gap(px(3.0))
                            .child(
                                div()
                                    .text_size(theme::body())
                                    .font_weight(FontWeight::MEDIUM)
                                    .text_color(theme::text())
                                    .child(if existing {
                                        format!("Installed version {}", self.current_version)
                                    } else {
                                        "Install for this Windows account".to_string()
                                    }),
                            )
                            .child(
                                div()
                                    .text_size(theme::small())
                                    .text_color(theme::muted())
                                    .child("Your settings, profiles and pairing are kept exactly where they are."),
                            ),
                    )
                    .child(widgets::chip("PER-USER", theme::success_u32())),
            );
        if existing {
            card = card.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::dim())
                    .child("Continuing will update this installation. The previous files stay recoverable until validation succeeds."),
            );
        }
        card.into_any_element()
    }

    fn body_location(&self, cx: &mut Context<Self>) -> AnyElement {
        let mut card = widgets::card()
            .p(px(24.0))
            .flex()
            .flex_col()
            .gap(px(14.0))
            .child(
                div()
                    .text_size(theme::body())
                    .font_weight(FontWeight::MEDIUM)
                    .text_color(theme::text())
                    .child("Installation folder"),
            )
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(10.0))
                    .child(
                        div()
                            .flex_1()
                            .min_w(px(0.0))
                            .px(px(12.0))
                            .py(px(10.0))
                            .rounded(px(9.0))
                            .border_1()
                            .border_color(rgba(0xFFFFFF14))
                            .bg(rgba(0x00000045))
                            .font_family(theme::MONO_FONT)
                            .text_size(theme::mono())
                            .text_color(theme::text())
                            .child(self.install_path.clone()),
                    )
                    .child(widgets::button(
                        "Browse...",
                        widgets::Tone::Ghost,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            let initial = PathBuf::from(&this.install_path);
                            match core::choose_folder(&initial) {
                                Ok(path) => {
                                    this.install_path = path.to_string_lossy().into_owned();
                                    this.form_error = None;
                                    cx.notify();
                                }
                                Err(error) if error == "No folder selected." => {}
                                Err(error) => {
                                    this.form_error = Some(error);
                                    cx.notify();
                                }
                            }
                        }),
                    )),
            )
            .child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child("The default folder is inside your user profile; changing it to a protected folder may require administrator permission."),
            );
        if let Some(error) = &self.form_error {
            card = card.child(
                div()
                    .text_size(theme::small())
                    .text_color(gpui::rgb(theme::error_u32()))
                    .child(error.clone()),
            );
        }
        card.into_any_element()
    }

    fn body_shortcuts(&self, cx: &mut Context<Self>) -> AnyElement {
        widgets::card()
            .p(px(24.0))
            .flex()
            .flex_col()
            .gap(px(6.0))
            .child(widgets::row(
                "Start Menu shortcut",
                "Add Veyla to the Start Menu.",
                self.switch_element("start-menu", self.start_menu, SwitchField::StartMenu, cx),
            ))
            .child(widgets::divider())
            .child(widgets::row(
                "Desktop shortcut",
                "Place a Veyla shortcut on the desktop.",
                self.switch_element("desktop-shortcut", self.desktop, SwitchField::Desktop, cx),
            ))
            .child(widgets::divider())
            .child(widgets::row(
                "Launch Veyla after setup",
                "Open Veyla when the installation or update finishes.",
                self.switch_element("launch-after", self.launch_after, SwitchField::Launch, cx),
            ))
            .into_any_element()
    }

    fn body_progress(&self) -> AnyElement {
        let mut card = widgets::card()
            .p(px(26.0))
            .flex()
            .flex_col()
            .gap(px(16.0))
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .text_size(theme::body())
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text())
                            .child(self.phase.clone()),
                    )
                    .child(
                        div()
                            .text_size(theme::tiny())
                            .font_family(theme::MONO_FONT)
                            .text_color(theme::dim())
                            .child(format!("{:.0}%", self.fraction * 100.0)),
                    ),
            )
            .child(
                div()
                    .h(px(8.0))
                    .w_full()
                    .rounded(px(999.0))
                    .bg(rgba(0xFFFFFF12))
                    .child(
                        div()
                            .h_full()
                            .w(relative(self.fraction.clamp(0.02, 1.0)))
                            .rounded(px(999.0))
                            .bg(theme::accent_rgba(0xFF)),
                    ),
            )
            .child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::dim())
                    .child(self.message.clone()),
            );
        if self.options.mode == Mode::Update {
            card = card.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child(format!(
                        "{}  ->  {}",
                        if self.current_version.is_empty() {
                            "Installed".to_string()
                        } else {
                            self.current_version.clone()
                        },
                        self.new_version
                    )),
            );
        }
        card.child(
            div()
                .text_size(theme::tiny())
                .text_color(theme::muted())
                .child("Keep this window open. Veyla will never report success before the installed files are verified."),
        )
        .into_any_element()
    }

    fn body_finish(&self) -> AnyElement {
        let mut card = widgets::card()
            .p(px(26.0))
            .flex()
            .flex_col()
            .gap(px(12.0))
            .child(
                div()
                    .text_size(theme::h3())
                    .font_weight(FontWeight::SEMIBOLD)
                    .text_color(theme::text())
                    .child(format!("Veyla {}", self.current_version)),
            )
            .child(
                div()
                    .font_family(theme::MONO_FONT)
                    .text_size(theme::small())
                    .text_color(theme::dim())
                    .child(self.target.display().to_string()),
            );
        if let Some(outcome) = &self.result {
            card = card.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child(format!(
                        "{} file(s) written, {} removed.",
                        outcome.files_written, outcome.files_removed
                    )),
            );
            if let Some(warning) = &outcome.warning {
                card = card.child(
                    div()
                        .text_size(theme::small())
                        .text_color(gpui::rgb(theme::warning_u32()))
                        .child(warning.clone()),
                );
            }
        }
        if self.options.mode != Mode::Uninstall {
            card = card.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child("Shortcuts are ready. To pin Veyla to the taskbar, right-click it in the Start Menu and choose Pin to taskbar."),
            );
        }
        card.into_any_element()
    }

    fn body_error(&self) -> AnyElement {
        let mut card = widgets::card()
            .p(px(24.0))
            .flex()
            .flex_col()
            .gap(px(12.0))
            .child(
                div()
                    .text_size(theme::body())
                    .font_weight(FontWeight::SEMIBOLD)
                    .text_color(gpui::rgb(theme::error_u32()))
                    .child("The operation did not complete."),
            );
        if let Some(error) = &self.error {
            card = card.child(
                div()
                    .text_size(theme::small())
                    .text_color(theme::text())
                    .child(error.clone()),
            );
        }
        card = card.child(
            div()
                .text_size(theme::tiny())
                .font_family(theme::MONO_FONT)
                .text_color(theme::muted())
                .child(format!("Log: {}", core::log_path().display())),
        );
        card.into_any_element()
    }

    fn body_maintenance(&self) -> AnyElement {
        widgets::card()
            .w_full()
            .p(px(26.0))
            .flex()
            .flex_col()
            .gap(px(12.0))
            .child(
                div()
                    .text_size(theme::body())
                    .font_weight(FontWeight::SEMIBOLD)
                    .text_color(theme::text())
                    .child(format!(
                        "{} is installed{}",
                        "Veyla",
                        if self.current_version.is_empty() {
                            ".".to_string()
                        } else {
                            format!(" ({}).", self.current_version)
                        }
                    )),
            )
            .child(
                div()
                    .font_family(theme::MONO_FONT)
                    .text_size(theme::small())
                    .text_color(theme::dim())
                    .child(self.target.display().to_string()),
            )
            .child(widgets::divider())
            .child(
                div()
                    .w_full()
                    .min_w(px(0.0))
                    .whitespace_normal()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child("Repair checks the installation against the signed manifest and restores missing files. Remove deletes only the files Veyla owns; settings are kept by default."),
            )
            .into_any_element()
    }

    fn body_repair(&self) -> AnyElement {
        widgets::card()
            .w_full()
            .p(px(26.0))
            .flex()
            .flex_col()
            .gap(px(12.0))
            .child(
                div()
                    .text_size(theme::body())
                    .font_weight(FontWeight::SEMIBOLD)
                    .text_color(theme::text())
                    .child("Verify and restore this installation"),
            )
            .child(
                div()
                    .font_family(theme::MONO_FONT)
                    .text_size(theme::small())
                    .text_color(theme::dim())
                    .child(self.target.display().to_string()),
            )
            .child(
                div()
                    .w_full()
                    .min_w(px(0.0))
                    .whitespace_normal()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child("Every file is checked against the signed package manifest. Missing or damaged files are replaced; your settings and profiles are not touched."),
            )
            .into_any_element()
    }

    fn body_uninstall(&self, cx: &mut Context<Self>) -> AnyElement {
        let mut card = widgets::card()
            .w_full()
            .p(px(26.0))
            .flex()
            .flex_col()
            .gap(px(12.0))
            .child(
                div()
                    .text_size(theme::body())
                    .font_weight(FontWeight::SEMIBOLD)
                    .text_color(theme::text())
                    .child("Remove Veyla from this PC"),
            )
            .child(
                div()
                    .font_family(theme::MONO_FONT)
                    .text_size(theme::small())
                    .text_color(theme::dim())
                    .child(self.target.display().to_string()),
            )
            .child(
                div()
                    .w_full()
                    .min_w(px(0.0))
                    .whitespace_normal()
                    .text_size(theme::small())
                    .text_color(theme::muted())
                    .child("Only files listed in the installation manifest and shortcuts created by Veyla are removed. Your settings, profiles and pairing are kept by default."),
            )
            .child(widgets::divider())
            .child(widgets::row(
                "Also remove my settings and pairing",
                "Deletes %APPDATA%\\BetterRemotePlayNext. This cannot be undone.",
                self.switch_element("remove-data", self.remove_user_data, SwitchField::RemoveData, cx),
            ));
        if self.remove_user_data {
            card = card.child(
                div()
                    .text_size(theme::small())
                    .text_color(gpui::rgb(theme::error_u32()))
                    .child("Your profiles, settings and console pairing will be permanently deleted."),
            );
        }
        if let Some(error) = &self.form_error {
            card = card.child(
                div()
                    .text_size(theme::small())
                    .text_color(gpui::rgb(theme::warning_u32()))
                    .child(error.clone()),
            );
        }
        card.into_any_element()
    }

    fn footer(&self, cx: &mut Context<Self>) -> AnyElement {
        let mut row = div()
            .w_full()
            .flex()
            .items_center()
            .justify_end()
            .gap(px(10.0));
        match self.screen {
            Screen::Welcome => {
                row = row.child(widgets::button(
                    "Continue",
                    widgets::Tone::Primary,
                    cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                        this.screen = Screen::Location;
                        this.form_error = None;
                        cx.notify();
                    }),
                ));
            }
            Screen::Location => {
                row = row
                    .child(widgets::button(
                        "Back",
                        widgets::Tone::Ghost,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.screen = Screen::Welcome;
                            cx.notify();
                        }),
                    ))
                    .child(widgets::button(
                        "Continue",
                        widgets::Tone::Primary,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            let path = PathBuf::from(&this.install_path);
                            match core::validate_install_path(&path)
                                .and_then(|_| core::writable(&path))
                            {
                                Ok(()) => {
                                    this.form_error = None;
                                    this.screen = Screen::Shortcuts;
                                }
                                Err(error) => this.form_error = Some(error),
                            }
                            cx.notify();
                        }),
                    ));
            }
            Screen::Shortcuts => {
                row = row
                    .child(widgets::button(
                        "Back",
                        widgets::Tone::Ghost,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.screen = Screen::Location;
                            cx.notify();
                        }),
                    ))
                    .child(widgets::button(
                        if self.options.mode == Mode::Install {
                            "Install Veyla"
                        } else {
                            "Install update"
                        },
                        widgets::Tone::Primary,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.start_task(cx);
                        }),
                    ));
            }
            Screen::Progress => {
                row = row.child(
                    div()
                        .text_size(theme::tiny())
                        .text_color(theme::muted())
                        .child("Applying the signed package..."),
                );
            }
            Screen::Finish => {
                if self.options.mode != Mode::Uninstall {
                    row = row
                        .child(widgets::button(
                            "Open folder",
                            widgets::Tone::Ghost,
                            cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                                let _ = std::process::Command::new("explorer.exe")
                                    .arg(&this.target)
                                    .spawn();
                                cx.notify();
                            }),
                        ))
                        .child(widgets::button(
                            "Launch Veyla",
                            widgets::Tone::Primary,
                            cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                                match core::launch_app(&this.target) {
                                    Ok(()) => this.close(cx),
                                    Err(error) => {
                                        this.error = Some(error);
                                        this.screen = Screen::Error;
                                        cx.notify();
                                    }
                                }
                            }),
                        ));
                }
                row = row.child(widgets::button(
                    "Close",
                    widgets::Tone::Ghost,
                    cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| this.close(cx)),
                ));
            }
            Screen::Error => {
                row = row
                    .child(widgets::button(
                        "Open log",
                        widgets::Tone::Ghost,
                        cx.listener(|_this, _: &ClickEvent, _: &mut Window, cx| {
                            let _ = std::process::Command::new("notepad.exe")
                                .arg(core::log_path())
                                .spawn();
                            cx.notify();
                        }),
                    ))
                    .child(widgets::button(
                        "Retry",
                        widgets::Tone::Primary,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.start_task(cx);
                        }),
                    ))
                    .child(widgets::button(
                        "Close",
                        widgets::Tone::Ghost,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| this.close(cx)),
                    ));
            }
            Screen::Maintenance => {
                row = row
                    .child(widgets::button(
                        "Remove Veyla",
                        widgets::Tone::Danger,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.options.mode = Mode::Uninstall;
                            this.screen = Screen::Uninstall;
                            this.form_error = None;
                            this.can_stop = false;
                            cx.notify();
                        }),
                    ))
                    .child(widgets::button(
                        "Repair",
                        widgets::Tone::Ghost,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.options.mode = Mode::Repair;
                            this.screen = Screen::Repair;
                            this.form_error = None;
                            cx.notify();
                        }),
                    ))
                    .child(widgets::button(
                        "Close",
                        widgets::Tone::Ghost,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| this.close(cx)),
                    ));
            }
            Screen::Repair => {
                row = row
                    .child(widgets::button(
                        "Back",
                        widgets::Tone::Ghost,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.options.mode = Mode::Maintenance;
                            this.screen = Screen::Maintenance;
                            cx.notify();
                        }),
                    ))
                    .child(widgets::button(
                        "Verify and repair",
                        widgets::Tone::Primary,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.start_task(cx);
                        }),
                    ));
            }
            Screen::Uninstall => {
                if self.can_stop {
                    row = row.child(widgets::button(
                        "Stop Veyla and continue",
                        widgets::Tone::Danger,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.start_task(cx);
                        }),
                    ));
                }
                row = row
                    .child(widgets::button(
                        "Back",
                        widgets::Tone::Ghost,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.options.mode = Mode::Maintenance;
                            this.screen = Screen::Maintenance;
                            cx.notify();
                        }),
                    ))
                    .child(widgets::button(
                        "Remove Veyla",
                        widgets::Tone::Danger,
                        cx.listener(|this, _: &ClickEvent, _: &mut Window, cx| {
                            this.start_task(cx);
                        }),
                    ));
            }
        }
        row.into_any_element()
    }
}

#[derive(Clone, Copy)]
enum SwitchField {
    StartMenu,
    Desktop,
    Launch,
    RemoveData,
}

impl SetupApp {
    fn switch_element(
        &self,
        id: &'static str,
        value: bool,
        field: SwitchField,
        cx: &mut Context<Self>,
    ) -> AnyElement {
        widgets::switch(
            id,
            value,
            cx.listener(move |this, _: &ClickEvent, _: &mut Window, cx| {
                match field {
                    SwitchField::StartMenu => this.start_menu = !this.start_menu,
                    SwitchField::Desktop => this.desktop = !this.desktop,
                    SwitchField::Launch => this.launch_after = !this.launch_after,
                    SwitchField::RemoveData => this.remove_user_data = !this.remove_user_data,
                }
                cx.notify();
            }),
        )
    }
}


impl gpui::Render for SetupApp {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let (title, subtitle) = self.screen_title();
        let content = div()
            .relative()
            .flex_1()
            .min_h(px(0.0))
            .flex()
            .flex_col()
            .gap(px(14.0))
            .px(px(30.0))
            .pt(px(22.0))
            .child(
                div()
                    .flex()
                    .items_end()
                    .justify_between()
                    .child(
                        div()
                            .flex()
                            .flex_col()
                            .gap(px(4.0))
                            .child(
                                div()
                                    .text_size(theme::h1())
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text())
                                    .child(title),
                            )
                            .child(
                                div()
                                    .text_size(theme::small())
                                    .text_color(theme::dim())
                                    .child(subtitle),
                            ),
                    )
                    .child(self.stepper()),
            )
            .child(self.body(cx))
            .child(div().flex_1())
            .child(
                div()
                    .pb(px(22.0))
                    .child(self.footer(cx)),
            );

        div()
            .relative()
            .size_full()
            .overflow_hidden()
            .bg(rgba((theme::bg_u32() << 8) | 0xFF))
            .child(background::aurora(false, true))
            .child(self.header(cx))
            .child(
                div()
                    .absolute()
                    .top(px(70.0))
                    .left(px(0.0))
                    .right(px(0.0))
                    .bottom(px(0.0))
                    .flex()
                    .child(content),
            )
            .into_any_element()
    }
}
