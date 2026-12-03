#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

//! Veyla shared Initial Setup / launcher.
//!
//! Two deployment modes use this one executable:
//!   * `--online` reads `bootstrap.json`, verifies the signed release manifest,
//!     downloads the signed setup, verifies its SHA-256 and installs it.
//!   * `--offline` verifies the extracted portable payload against its signed
//!     install manifest and launches the application.
//!
//! The binary is intentionally small. It contains no application payload and
//! never executes a downloaded file before the release signature and the
//! artifact hash both match. It is a GUI-subsystem executable: a double-click
//! never opens a console window.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, Ordering};

use serde_json::Value;
use veyla_setup::core;
use veyla_setup::net;
use veyla_setup::progress::{self, Progress};

static HEADLESS: AtomicBool = AtomicBool::new(false);

fn arg_value(args: &[String], name: &str) -> Option<String> {
    for (index, arg) in args.iter().enumerate() {
        if let Some(value) = arg.strip_prefix(&format!("{name}=")) {
            if !value.is_empty() {
                return Some(value.to_string());
            }
        }
        if arg == name {
            if let Some(value) = args.get(index + 1) {
                return Some(value.clone());
            }
        }
    }
    None
}

fn has_arg(args: &[String], name: &str) -> bool {
    args.iter().any(|arg| arg == name)
}

fn fatal(message: &str) -> ! {
    if HEADLESS.load(Ordering::SeqCst) {
        eprintln!("Veyla setup: {message}");
    } else {
        progress::error_box(message);
    }
    std::process::exit(1);
}

fn status(progress: Option<&Progress>, phase: &str, fraction: f32, detail: &str) {
    if let Some(progress) = progress {
        progress.set(phase, fraction, detail);
    } else if HEADLESS.load(Ordering::SeqCst) {
        println!("{detail}");
    }
}

fn safe_relative(path: &str) -> Option<PathBuf> {
    let path = Path::new(path);
    if path.is_absolute() {
        return None;
    }
    let mut out = PathBuf::new();
    for part in path.components() {
        match part {
            std::path::Component::Normal(value) => out.push(value),
            std::path::Component::CurDir => {}
            _ => return None,
        }
    }
    if out.as_os_str().is_empty() {
        None
    } else {
        Some(out)
    }
}

fn verify_install(dir: &Path, progress: Option<&Progress>) -> Result<String, String> {
    let manifest = core::installed_manifest(dir)
        .ok_or_else(|| format!("The signed install manifest is missing from {}.", dir.display()))?;
    let total = manifest.files.len().max(1);
    for (index, file) in manifest.files.iter().enumerate() {
        let relative = safe_relative(&file.path)
            .ok_or_else(|| format!("Unsafe path in the install manifest: {}", file.path))?;
        let path = dir.join(relative);
        status(
            progress,
            "Verifying Veyla",
            index as f32 / total as f32,
            &format!("Checking {}", file.path),
        );
        let metadata = fs::metadata(&path)
            .map_err(|_| format!("Missing file: {}", path.display()))?;
        if metadata.len() != file.size {
            return Err(format!("Wrong size: {}", path.display()));
        }
        let hash = core::sha256_text(&path)
            .map_err(|error| format!("Cannot hash {}: {error}", path.display()))?;
        let expected = file
            .hash
            .iter()
            .map(|byte| format!("{byte:02x}"))
            .collect::<String>();
        if hash != expected {
            return Err(format!("Integrity check failed: {}", path.display()));
        }
    }
    status(progress, "Verifying Veyla", 1.0, "Every payload file is verified.");
    Ok(manifest.version)
}

fn find_portable_target(base: &Path) -> Option<PathBuf> {
    if base.join("veyla.exe").is_file() && base.join("install-manifest.txt").is_file() {
        return Some(base.to_path_buf());
    }
    let nested = base.join("Veyla");
    if nested.join("veyla.exe").is_file() && nested.join("install-manifest.txt").is_file() {
        return Some(nested);
    }
    None
}

fn launch(target: &Path) -> Result<(), String> {
    core::launch_app(target)
        .map_err(|error| format!("Veyla was installed but could not be launched: {error}"))
}

fn offline_impl(
    base: &Path,
    target: Option<PathBuf>,
    no_launch: bool,
    progress: Option<&Progress>,
) -> Result<(), String> {
    let target = target
        .or_else(|| find_portable_target(base))
        .unwrap_or_else(|| base.to_path_buf());
    status(
        progress,
        "Verifying Veyla",
        0.0,
        &format!("Verifying the extracted payload in {}.", target.display()),
    );
    let installed_version = fs::read_to_string(target.join("version.txt"))
        .unwrap_or_default()
        .trim()
        .to_string();
    let components_dir = base.join("components");
    let components_manifest = components_dir.join(format!("Veyla-Components-{installed_version}.json"));
    if components_manifest.is_file() {
        let opts = core::Options {
            components_manifest: Some(components_manifest),
            components_cache: Some(components_dir),
            offline_components: true,
            install_ai_runtime: false,
            ..Default::default()
        };
        let report = if let Some(progress) = progress {
            veyla_setup::dependencies::ensure_from_options(
                &opts,
                &target,
                &|phase, fraction, detail| progress.set(phase.label(), fraction, detail),
            )?
        } else {
            veyla_setup::dependencies::ensure_from_options(&opts, &target, &|_, _, _| {})?
        };
        if let Some(report) = report {
            status(progress, "Verifying Veyla", 1.0, &report);
        }
    }
    let version = verify_install(&target, progress)?;
    status(
        progress,
        "Ready",
        1.0,
        &format!("Veyla {version} is complete and verified."),
    );
    if !no_launch {
        launch(&target)?;
    }
    Ok(())
}

fn online_impl(
    base: &Path,
    dir: Option<PathBuf>,
    expected: Option<String>,
    no_launch: bool,
    headless: bool,
    progress: Option<&Progress>,
) -> Result<(), String> {
    let config_path = base.join("bootstrap.json");
    let raw = fs::read(&config_path)
        .map_err(|error| format!("Cannot read {}: {error}", config_path.display()))?;
    let config: Value = serde_json::from_slice(&raw)
        .map_err(|error| format!("bootstrap.json is invalid: {error}"))?;
    let manifest_url = config
        .get("manifest_url")
        .and_then(Value::as_str)
        .ok_or_else(|| "bootstrap.json has no manifest_url.".to_string())?;
    let signature_url = config
        .get("manifest_signature_url")
        .and_then(Value::as_str)
        .ok_or_else(|| "bootstrap.json has no manifest_signature_url.".to_string())?;
    let channel = config
        .get("channel")
        .and_then(Value::as_str)
        .unwrap_or("beta");
    status(
        progress,
        "Release verification",
        0.05,
        &format!("Contacting the official GitHub release channel ({channel})..."),
    );
    let manifest_bytes = net::get(manifest_url)
        .map_err(|error| format!("Cannot download the release manifest: {error}"))?;
    let signature_bytes = net::get(signature_url)
        .map_err(|error| format!("Cannot download the manifest signature: {error}"))?;
    let signature_text = std::str::from_utf8(&signature_bytes)
        .map_err(|_| "The manifest signature is not text.".to_string())?
        .trim();
    if !core::verify_signed_bytes(&manifest_bytes, signature_text) {
        return Err("The release manifest signature is invalid. Refusing to run the download."
            .into());
    }
    let manifest: Value = serde_json::from_slice(&manifest_bytes)
        .map_err(|error| format!("The release manifest is invalid: {error}"))?;
    let version = manifest
        .get("version")
        .and_then(Value::as_str)
        .ok_or_else(|| "The release manifest has no version.".to_string())?
        .to_string();
    if let Some(expected) = expected {
        if expected != version {
            return Err(format!(
                "The release manifest is {version}, but the bootstrap expects {expected}."
            ));
        }
    }
    let setup = manifest
        .get("setup")
        .ok_or_else(|| "The release manifest has no setup component.".to_string())?;
    let setup_url = setup
        .get("url")
        .and_then(Value::as_str)
        .ok_or_else(|| "The setup component has no URL.".to_string())?;
    let setup_hash = setup
        .get("sha256")
        .and_then(Value::as_str)
        .ok_or_else(|| "The setup component has no SHA-256.".to_string())?
        .to_ascii_lowercase();
    let components_url = manifest
        .get("components")
        .and_then(|value| value.get("url"))
        .and_then(Value::as_str)
        .map(str::to_string);
    let include_ai_runtime = config
        .get("include_ai_runtime")
        .and_then(Value::as_bool)
        .unwrap_or(false);
    status(
        progress,
        "Release verification",
        0.15,
        &format!("Signed release manifest verified for Veyla {version}."),
    );
    let target = dir.unwrap_or_else(core::initial_install_dir);
    if target.join("veyla.exe").is_file() && target.join("version.txt").is_file() {
        if let Ok(installed) = fs::read_to_string(target.join("version.txt")) {
            if installed.trim() == version && verify_install(&target, progress).is_ok() {
                status(
                    progress,
                    "Ready",
                    1.0,
                    &format!("Veyla {version} is already installed and verified."),
                );
                if !no_launch {
                    launch(&target)?;
                }
                return Ok(());
            }
        }
    }
    let temp = std::env::temp_dir().join(format!("Veyla-{version}-setup.exe"));
    let mut need_download = true;
    if temp.is_file() {
        if let Ok(hash) = core::sha256_text(&temp) {
            if hash == setup_hash {
                status(
                    progress,
                    "Download",
                    1.0,
                    &format!("Using the verified cached setup in {}.", temp.display()),
                );
                need_download = false;
            }
        }
    }
    if need_download {
        status(
            progress,
            "Download",
            0.0,
            &format!("Downloading Veyla {version}..."),
        );
        net::download_with_progress(setup_url, &temp, |done, total| {
            if let Some(progress) = progress {
                let fraction = if total > 0 {
                    done as f32 / total as f32
                } else {
                    0.0
                };
                let detail = if total > 0 {
                    format!(
                        "Downloading Veyla: {} / {} MB",
                        done / 1_048_576,
                        total / 1_048_576
                    )
                } else {
                    format!("Downloading Veyla: {} MB", done / 1_048_576)
                };
                progress.set("Download", fraction, &detail);
                !progress.canceled()
            } else {
                true
            }
        })
        .map_err(|error| format!("The download failed: {error}"))?;
    }
    status(
        progress,
        "Verification",
        0.9,
        "Verifying the downloaded setup SHA-256...",
    );
    let actual = core::sha256_text(&temp)
        .map_err(|error| format!("Cannot hash the downloaded setup: {error}"))?;
    if actual != setup_hash {
        let _ = fs::remove_file(&temp);
        return Err(
            "The downloaded setup failed SHA-256 verification. Nothing was executed.".into(),
        );
    }
    status(
        progress,
        "Installation",
        1.0,
        "Download verified. Starting the signed installer...",
    );
    let mut command = Command::new(&temp);
    command
        .arg("--mode=install")
        .arg(format!("--dir={}", target.display()))
        .arg(format!("--version={version}"));
    if let Some(url) = &components_url {
        command.arg(format!("--components-url={url}"));
    }
    if include_ai_runtime {
        command.arg("--ai-runtime");
    } else {
        command.arg("--no-ai-runtime");
    }
    if headless {
        command.arg("--headless").arg("--yes");
    }
    if no_launch {
        command.arg("--no-launch");
    }
    if headless {
        let status = command
            .status()
            .map_err(|error| format!("Cannot start the installer: {error}"))?;
        if !status.success() {
            return Err(
                "The signed installer did not complete. The previous installation was left in place."
                    .into(),
            );
        }
    } else {
        // The setup is the GUI installer and owns the completion/launch screen.
        command
            .spawn()
            .map_err(|error| format!("Cannot start the installer: {error}"))?;
    }
    Ok(())
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let headless = has_arg(&args, "--headless");
    HEADLESS.store(headless, Ordering::SeqCst);
    let base = std::env::current_exe()
        .ok()
        .and_then(|path| path.parent().map(Path::to_path_buf))
        .unwrap_or_else(|| PathBuf::from("."));
    let dir = arg_value(&args, "--dir").map(PathBuf::from);
    let expected = arg_value(&args, "--version");
    let no_launch = has_arg(&args, "--no-launch");
    let force_online = has_arg(&args, "--online");
    let force_offline = has_arg(&args, "--offline");

    let offline_mode = force_offline || (!force_online && find_portable_target(&base).is_some());
    if !offline_mode && !force_online && !base.join("bootstrap.json").is_file() {
        fatal("This package is incomplete: no portable payload or bootstrap.json was found.");
    }

    if headless {
        let result = if offline_mode {
            offline_impl(&base, dir, no_launch, None)
        } else {
            online_impl(&base, dir, expected, no_launch, true, None)
        };
        if let Err(error) = result {
            fatal(&error);
        }
        return;
    }

    let title = "Veyla Setup";
    let (phase, detail) = if offline_mode {
        ("Verifying Veyla", "Preparing the offline verification.")
    } else {
        ("Preparing setup", "Checking the signed release channel.")
    };
    let result = progress::run(title, phase, detail, move |progress| {
        if offline_mode {
            offline_impl(&base, dir, no_launch, Some(&progress))
        } else {
            online_impl(&base, dir, expected, no_launch, false, Some(&progress))
        }
    });
    match result {
        Ok(progress::Outcome::Completed) => {}
        Ok(progress::Outcome::Canceled) => {}
        Err(error) => fatal(&error),
    }
}
