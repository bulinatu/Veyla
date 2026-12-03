#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

#[path = "../../ui/src/theme.rs"]
mod theme;
#[path = "../../ui/src/widgets.rs"]
mod widgets;
#[path = "../../ui/src/background.rs"]
mod background;

mod ui;

use gpui::{prelude::*, px, size, App, Application, Bounds, TitlebarOptions, WindowBounds, WindowOptions};

fn main() {
    let options = match ui::parse_options(std::env::args_os().skip(1)) {
        Ok(options) => options,
        Err(message) => {
            ui::fatal(&message);
            return;
        }
    };
    // The installed setup is also the maintenance/uninstall entry point. Run
    // it from %TEMP% whenever it lives inside the installation folder: the
    // process can then replace app-local runtime DLLs and delete the installed
    // setup without trying to unmap its own executable.
    let needs_temp_copy = matches!(
        options.mode,
        veyla_setup::core::Mode::Maintenance
            | veyla_setup::core::Mode::Repair
            | veyla_setup::core::Mode::Uninstall
            | veyla_setup::core::Mode::Update
    ) && !options.from_temp;
    if needs_temp_copy {
        let target = options
            .dir
            .clone()
            .unwrap_or_else(veyla_setup::core::initial_install_dir);
        if let Ok(self_exe) = veyla_setup::core::current_exe() {
            let normalize = |path: &std::path::Path| {
                let canonical = std::fs::canonicalize(path).unwrap_or_else(|_| path.to_path_buf());
                canonical
                    .to_string_lossy()
                    .trim_start_matches(r"\\?\")
                    .to_ascii_lowercase()
            };
            let same_parent = self_exe
                .parent()
                .map(|parent| normalize(parent) == normalize(&target))
                .unwrap_or(false);
            veyla_setup::core::log(&format!(
                "maintenance path check: self={} target={} same={same_parent} mode={:?}",
                self_exe.display(),
                target.display(),
                options.mode
            ));
            if same_parent {
                let temp = std::env::temp_dir().join(format!(
                    "VeylaSetup-{}-{}.exe",
                    std::process::id(),
                    std::time::SystemTime::now()
                        .duration_since(std::time::UNIX_EPOCH)
                        .map(|d| d.as_nanos())
                        .unwrap_or(0)
                ));
                veyla_setup::core::log(&format!(
                    "maintenance self-copy: {} -> {}",
                    self_exe.display(),
                    temp.display()
                ));
                if let Err(error) = std::fs::copy(&self_exe, &temp) {
                    ui::fatal(&format!("Cannot prepare the installer: {error}"));
                    return;
                }
                let mode = match options.mode {
                    veyla_setup::core::Mode::Maintenance => "maintenance",
                    veyla_setup::core::Mode::Repair => "repair",
                    veyla_setup::core::Mode::Uninstall => "uninstall",
                    veyla_setup::core::Mode::Update => "update",
                    veyla_setup::core::Mode::Install => "install",
                    veyla_setup::core::Mode::Dependencies => "dependencies",
                };
                let mut command = std::process::Command::new(&temp);
                command
                    .arg(format!("--mode={mode}"))
                    .arg(format!("--dir={}", target.display()))
                    .arg("--from-temp");
                if options.headless {
                    command.arg("--headless");
                }
                if options.yes {
                    command.arg("--yes");
                }
                if let Some(version) = &options.expected_version {
                    command.arg(format!("--version={version}"));
                }
                if options.no_launch {
                    command.arg("--no-launch");
                }
                if let Some(path) = &options.components_manifest {
                    command.arg(format!("--components-manifest={}", path.display()));
                }
                if let Some(path) = &options.components_signature {
                    command.arg(format!("--components-signature={}", path.display()));
                }
                if let Some(url) = &options.components_url {
                    command.arg(format!("--components-url={url}"));
                }
                if let Some(path) = &options.components_cache {
                    command.arg(format!("--components-cache={}", path.display()));
                }
                if options.offline_components {
                    command.arg("--offline-components");
                }
                if options.install_ai_runtime {
                    command.arg("--ai-runtime");
                } else {
                    command.arg("--no-ai-runtime");
                }
                if let Err(error) = command.spawn() {
                    ui::fatal(&format!("Cannot start the installer: {error}"));
                }
                return;
            }
        }
    }

    if options.headless {
        let target = options
            .dir
            .clone()
            .unwrap_or_else(veyla_setup::core::initial_install_dir);
        match veyla_setup::core::run_headless(&options, &target, true, true) {
            Ok(outcome) => {
                println!(
                    "{} {} at {} ({} files written, {} removed)",
                    outcome.mode.label(),
                    outcome.version,
                    outcome.install_dir.display(),
                    outcome.files_written,
                    outcome.files_removed
                );
                if let Some(warning) = outcome.warning {
                    eprintln!("warning: {warning}");
                }
                if options.from_temp && options.mode == veyla_setup::core::Mode::Uninstall {
                    veyla_setup::core::schedule_self_delete();
                }
            }
            Err(error) => {
                eprintln!("error: {error}");
                if options.from_temp && options.mode == veyla_setup::core::Mode::Uninstall {
                    veyla_setup::core::schedule_self_delete();
                }
                std::process::exit(1);
            }
        }
        return;
    }

    Application::new().run(move |cx: &mut App| {
        let fonts: Vec<std::borrow::Cow<'static, [u8]>> = vec![
            std::borrow::Cow::Borrowed(include_bytes!("../../ui/assets/fonts/Inter-Regular.ttf")),
            std::borrow::Cow::Borrowed(include_bytes!("../../ui/assets/fonts/Inter-Medium.ttf")),
            std::borrow::Cow::Borrowed(include_bytes!("../../ui/assets/fonts/Inter-SemiBold.ttf")),
            std::borrow::Cow::Borrowed(include_bytes!("../../ui/assets/fonts/Inter-Bold.ttf")),
            std::borrow::Cow::Borrowed(include_bytes!("../../ui/assets/fonts/JetBrainsMono-Regular.ttf")),
        ];
        if let Err(error) = cx.text_system().add_fonts(fonts) {
            eprintln!("font load failed: {error}");
        }
        let bounds = Bounds::centered(None, size(px(940.0), px(650.0)), cx);
        let window = WindowOptions {
            window_bounds: Some(WindowBounds::Windowed(bounds)),
            titlebar: Some(TitlebarOptions {
                title: Some("Veyla Setup".into()),
                appears_transparent: true,
                traffic_light_position: None,
            }),
            window_min_size: Some(size(px(920.0), px(640.0))),
            app_id: Some("VeylaSetup".to_string()),
            focus: true,
            show: true,
            ..Default::default()
        };
        let options = options.clone();
        cx.open_window(window, move |_window, cx| {
            cx.new(|cx| ui::SetupApp::new(options, cx))
        })
        .expect("open installer window");
        cx.activate(true);
    });
}
