//! Settings model.
//!
//! The engine stores a flat JSON object with dotted keys. We keep that exact
//! shape (no per-field structs) so unknown keys written by the engine survive a
//! round trip and no setting can silently be dropped by the new shell.

use std::collections::BTreeMap;
use std::fs;
use std::io;
use std::path::PathBuf;

use serde_json::{Map, Value};

pub fn config_dir() -> PathBuf {
    let base = std::env::var_os("APPDATA")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("."));
    base.join("BetterRemotePlayNext")
}

pub const APP_VERSION: &str = env!("CARGO_PKG_VERSION");

/// Where the in-app updater looks for releases. Mirrors
/// `GeneralSettings::update_repo` in src/next/core/models.h.
pub const DEFAULT_UPDATE_REPO: &str = "bulinatu/Veyla";

pub fn settings_path() -> PathBuf {
    config_dir().join("next-settings.json")
}

pub fn log_path() -> PathBuf {
    config_dir().join("ui.log")
}

/// Name and host of the paired console from the shared session file. The
/// engine also publishes these once it has a session, but reading the file
/// keeps Home useful before the first connect.
pub fn session_identity() -> (Option<String>, Option<String>) {
    let path = config_dir().join("session.json");
    let Ok(text) = std::fs::read_to_string(path) else {
        return (None, None);
    };
    let Ok(value) = serde_json::from_str::<Value>(&text) else {
        return (None, None);
    };
    let name = value
        .get("name")
        .and_then(Value::as_str)
        .filter(|s| !s.is_empty())
        .map(str::to_string);
    let host = value
        .get("host")
        .and_then(Value::as_str)
        .filter(|s| !s.is_empty())
        .map(str::to_string);
    (name, host)
}

#[derive(Clone, Debug)]
pub struct Settings {
    path: PathBuf,
    values: Map<String, Value>,
    pub dirty: bool,
}

impl Settings {
    pub fn load() -> Self {
        let path = settings_path();
        let mut values = Map::new();
        match fs::read_to_string(&path) {
            Ok(text) => match serde_json::from_str::<Value>(&text) {
                Ok(Value::Object(map)) => values = map,
                Ok(_) => {
                    log_line("settings: root is not an object");
                    Self::quarantine(&path);
                }
                Err(error) => {
                    log_line(&format!("settings: parse failed: {error}"));
                    Self::quarantine(&path);
                }
            },
            Err(error) if error.kind() == io::ErrorKind::NotFound => {}
            Err(error) => {
                log_line(&format!("settings: read failed: {error}"));
            }
        }
        let mut settings = Self {
            path,
            values,
            dirty: false,
        };
        settings.ensure_defaults();
        settings
    }

    /// Moves a file we could not parse out of the way instead of letting the
    /// next save destroy it.
    fn quarantine(path: &PathBuf) {
        let stamp = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let broken = path.with_extension(format!("json.corrupt-{stamp}"));
        if let Err(error) = fs::rename(path, &broken) {
            log_line(&format!("settings: quarantine failed: {error}"));
        }
    }

    /// Defaults mirror the engine's own defaults so a fresh install behaves
    /// exactly like the C++ shell.
    pub fn ensure_defaults(&mut self) {
        let defaults: &[(&str, Value)] = &[
            ("schema", Value::from(1)),
            ("general.theme", Value::from("dark")),
            ("general.start_minimized", Value::from(false)),
            ("system.auto_optimized", Value::from(false)),
            // Opt-in: apply the reversible Windows power tweaks before every
            // stream. Kept separate from `system.auto_optimized`, which only
            // picks Veyla's own transport/AI settings.
            ("system.auto_optimize", Value::from(false)),
            ("general.close_to_tray", Value::from(false)),
            ("general.notifications", Value::from(true)),
            ("general.check_updates", Value::from(true)),
            ("general.update_channel", Value::from(0)),
            ("general.update_repo", Value::from(DEFAULT_UPDATE_REPO)),
            ("general.telemetry", Value::from(false)),
            ("console.name", Value::from("PS5")),
            ("console.address", Value::from("")),
            ("console.manual_address", Value::from("")),
            ("console.address_override", Value::from(false)),
            ("console.auto_discover", Value::from(true)),
            ("console.auto_reconnect", Value::from(true)),
            ("console.reconnect_delay_ms", Value::from(1500)),
            ("streaming.input", Value::from("1080p")),
            ("streaming.fps", Value::from(60)),
            ("streaming.codec", Value::from("auto")),
            ("streaming.decoder", Value::from("auto")),
            ("streaming.bitrate_kbps", Value::from(50000)),
            ("streaming.frame_buffer", Value::from(1)),
            ("streaming.hdr", Value::from(false)),
            ("video.vsync", Value::from(true)),
            ("video.vrr", Value::from(true)),
            ("video.hdr", Value::from(false)),
            ("video.color_space", Value::from("auto")),
            ("video.sharpening", Value::from(10)),
            ("video.render_target", Value::from(0)),
            ("ai.super_resolution", Value::from(false)),
            ("ai.sr_output", Value::from("native")),
            ("ai.sr_model", Value::from("auto")),
            ("ai.sr_quality", Value::from(4)),
    ("ai.fsr_quality", Value::from(2)),
    ("ai.fsr_sharpness", Value::from(30)),
            ("ai.temporal", Value::from(false)),
            ("ai.frame_generation", Value::from(false)),
            ("ai.fg_backend", Value::from("none")),
            ("ai.fg_multiplier", Value::from(2)),
            // DLSS-G preset: 0 = A, 1 = B, 2 = C. Written into the proxy INI
            // by the shell; the proxy reads it at process start.
            ("ai.dlssg_preset", Value::from(0)),
            ("ai.quality", Value::from(1)),
            ("ai.occlusion", Value::from(true)),
            ("ai.adaptive", Value::from(true)),
            ("ai.neural_render", Value::from(false)),
            ("ai.neural_style", Value::from(2)),
            ("ai.neural_intensity", Value::from(100)),
            ("ai.neural_tone", Value::from(100)),
            ("ai.neural_structure", Value::from(50)),
            ("ai.neural_skin", Value::from(75)),
            ("ai.neural_passes", Value::from(1)),
            ("ai.neural_scale", Value::from(100)),
            ("ai.neural_unlock", Value::from(false)),
            ("ai.neural_ui", Value::from(false)),
            ("ai.neural_mask", Value::from(false)),
            ("gpu.device", Value::from(0)),
            ("gpu.fp16", Value::from(true)),
            ("gpu.int8", Value::from(false)),
            ("gpu.frame_buffers", Value::from(2)),
            ("gpu.memory_limit_mb", Value::from(0)),
            ("gpu.priority", Value::from(0)),
            ("display.monitor", Value::from(0)),
            ("display.refresh", Value::from("match")),
            ("display.vsync", Value::from(true)),
            ("display.vrr", Value::from(true)),
            ("display.fullscreen_on_play", Value::from(true)),
            ("display.output_format", Value::from("auto")),
            ("display.bit_depth", Value::from(8)),
            ("overlay.enabled", Value::from(false)),
            ("overlay.compact", Value::from(false)),
            ("overlay.opacity", Value::from(0.85)),
            ("overlay.position", Value::from(1)),
            ("overlay.side", Value::from(1)),
            ("overlay.scale", Value::from(125)),
            ("overlay.interval_ms", Value::from(250)),
            ("overlay.show_performance", Value::from(true)),
            ("overlay.show_gpu", Value::from(true)),
            ("overlay.show_stream", Value::from(true)),
            ("overlay.show_processing", Value::from(true)),
            ("overlay.hotkey", Value::from("F10")),
            ("audio.device", Value::from("default")),
            ("audio.buffer_ms", Value::from(20)),
            ("audio.volume", Value::from(100)),
            ("audio.mute", Value::from(false)),
            ("controller.enabled", Value::from(true)),
            ("controller.haptics", Value::from(true)),
            ("controller.adaptive_triggers", Value::from(true)),
            ("controller.rumble_strength", Value::from(5)),
            ("controller.poll_hz", Value::from(250)),
            ("controller.lightbar", Value::from(0)),
            ("advanced.experimental", Value::from(false)),
            ("advanced.debug_log", Value::from(false)),
            ("advanced.log_level", Value::from("info")),
            ("advanced.prefer_gpu_present", Value::from(true)),
            ("ui.scale", Value::from(100)),
            // Empty means "use the legacy ui.palette index"; built-in ids and
            // custom ids are resolved by theme::resolve_active.
            ("ui.theme_active", Value::from("")),
            ("ui.custom_themes", Value::from("")),
            ("ui.animated_background", Value::from(true)),
            ("ui.boot_animation", Value::from(true)),
            ("ui.reduce_motion", Value::from(false)),
        ];
        for (key, value) in defaults {
            self.values.entry((*key).to_string()).or_insert_with(|| value.clone());
        }
        // An older build wrote an empty string here, which silently disabled
        // the update check ("Set a GitHub repository first"). An empty value is
        // never a meaningful choice, so fall back to the default.
        if self
            .values
            .get("general.update_repo")
            .and_then(Value::as_str)
            .map(str::trim)
            .unwrap_or("")
            .is_empty()
        {
            self.set("general.update_repo", Value::from(DEFAULT_UPDATE_REPO));
        }
        // The engine serialises Warning as "warning"; older shell saves used
        // "warn". Normalise so the Warn pill stays selected instead of showing
        // no choice at all.
        if self.s("advanced.log_level", "info") == "warn" {
            self.set("advanced.log_level", Value::from("warning"));
        }
    }

    pub fn b(&self, key: &str, fallback: bool) -> bool {
        self.values
            .get(key)
            .and_then(Value::as_bool)
            .unwrap_or(fallback)
    }

    pub fn i(&self, key: &str, fallback: i64) -> i64 {
        self.values
            .get(key)
            .and_then(Value::as_i64)
            .unwrap_or(fallback)
    }

    pub fn f(&self, key: &str, fallback: f64) -> f64 {
        self.values
            .get(key)
            .and_then(Value::as_f64)
            .unwrap_or(fallback)
    }

    pub fn s(&self, key: &str, fallback: &str) -> String {
        self.values
            .get(key)
            .and_then(Value::as_str)
            .unwrap_or(fallback)
            .to_string()
    }

    pub fn set(&mut self, key: &str, value: Value) {
        if self.values.get(key) != Some(&value) {
            self.values.insert(key.to_string(), value);
            self.dirty = true;
            self.enforce_ai_pairing(key);
        }
    }

    /// Frame generation is paired with its own upscaler: DLSS-G only with
    /// DLSS SR, FSR-G only with FSR SR. Any write that would mix the two
    /// drops the generator instead of letting it run on the other family.
    fn enforce_ai_pairing(&mut self, key: &str) {
        let sr = self.s("ai.sr_model", "auto");
        let fg = self.s("ai.fg_backend", "none");
        let fsr = sr == "fsr4" || sr == "fsr3";
        let dlss = sr == "dlss";
        if (fsr && fg == "dlss-fg") || (dlss && fg == "fsr-fg") {
            self.values
                .insert("ai.fg_backend".to_string(), Value::from("none"));
            self.values
                .insert("ai.frame_generation".to_string(), Value::from(false));
            self.dirty = true;
            return;
        }
        // Switching the generator on with an explicit SR backend picks the
        // only generator that may run with it. It never mixes the families.
        if key == "ai.frame_generation"
            && fg == "none"
            && self.b("ai.frame_generation", false)
        {
            let backend = if dlss {
                Some("dlss-fg")
            } else if fsr {
                Some("fsr-fg")
            } else {
                None
            };
            if let Some(backend) = backend {
                self.values
                    .insert("ai.fg_backend".to_string(), Value::from(backend));
                self.dirty = true;
            }
        }
    }

    pub fn set_bool(&mut self, key: &str, value: bool) {
        self.set(key, Value::from(value));
    }

    pub fn set_int(&mut self, key: &str, value: i64) {
        self.set(key, Value::from(value));
    }

    pub fn set_float(&mut self, key: &str, value: f64) {
        self.set(key, Value::from(value));
    }

    pub fn set_str(&mut self, key: &str, value: &str) {
        self.set(key, Value::from(value));
    }

    pub fn flip(&mut self, key: &str) {
        let next = !self.b(key, false);
        self.set_bool(key, next);
    }

    pub fn bump(&mut self, key: &str, delta: i64, min: i64, max: i64, fallback: i64) {
        let next = (self.i(key, fallback) + delta).clamp(min, max);
        self.set_int(key, next);
    }

    pub fn bump_f(&mut self, key: &str, delta: f64, min: f64, max: f64, fallback: f64) {
        let next = (self.f(key, fallback) + delta).clamp(min, max);
        self.set_float(key, (next * 100.0).round() / 100.0);
    }

    /// Saves through a temporary file and keeps one backup of the previous
    /// file. Both the engine and the shell read this path, so a half-written
    /// file would break the next launch.
    pub fn save(&mut self) -> io::Result<()> {
        if let Some(parent) = self.path.parent() {
            fs::create_dir_all(parent)?;
        }
        let body = serde_json::to_string_pretty(&Value::Object(self.values.clone()))
            .map_err(io::Error::other)?;
        let tmp = self.path.with_extension("json.tmp");
        fs::write(&tmp, body.as_bytes())?;
        let backup = self.path.with_extension("json.bak");
        let had_old = self.path.exists();
        if had_old {
            let _ = fs::copy(&self.path, &backup);
        }
        // Windows cannot rename over an existing file.
        let _ = fs::remove_file(&self.path);
        if let Err(error) = fs::rename(&tmp, &self.path) {
            // Never leave the app with no settings file when the rename fails.
            if had_old {
                let _ = fs::copy(&backup, &self.path);
            }
            return Err(error);
        }
        self.dirty = false;
        Ok(())
    }

    pub fn reload(&mut self) {
        *self = Self::load();
    }

    /// Modification time of the settings file, for detecting edits made by the
    /// overlay window or by the engine.
    pub fn file_mtime(&self) -> Option<std::time::SystemTime> {
        fs::metadata(&self.path).and_then(|meta| meta.modified()).ok()
    }

    pub fn reset(&mut self) {
        self.values.clear();
        self.ensure_defaults();
        self.dirty = true;
    }
    /// A named bundle of settings. Each preset writes real values only.
    pub fn apply_preset(&mut self, preset: Preset) {
        match preset {
            Preset::Balanced => {
                self.set_int("streaming.fps", 60);
                self.set_int("streaming.frame_buffer", 1);
                self.set_int("streaming.bitrate_kbps", 60000);
                self.set_bool("ai.super_resolution", true);
                self.set_int("ai.sr_quality", 3);
                self.set_bool("ai.frame_generation", false);
                self.set_int("controller.poll_hz", 500);
            }
            Preset::Performance => {
                self.set_int("streaming.fps", 60);
                self.set_int("streaming.frame_buffer", 0);
                self.set_int("streaming.bitrate_kbps", 45000);
                self.set_bool("ai.super_resolution", false);
                self.set_bool("ai.frame_generation", true);
                self.set_int("ai.fg_multiplier", 2);
                self.set_bool("ai.occlusion", true);
                self.set_int("controller.poll_hz", 1000);
            }
            Preset::Cinematic => {
                self.set_int("streaming.fps", 30);
                self.set_int("streaming.frame_buffer", 1);
                self.set_int("streaming.bitrate_kbps", 100000);
                self.set_bool("ai.super_resolution", true);
                self.set_int("ai.sr_quality", 5);
                self.set_bool("ai.frame_generation", true);
                self.set_int("ai.fg_multiplier", 2);
                self.set_int("controller.poll_hz", 1000);
            }
            Preset::LowLatency => {
                self.set_int("streaming.fps", 60);
                self.set_int("streaming.frame_buffer", 0);
                self.set_int("streaming.bitrate_kbps", 50000);
                self.set_bool("ai.super_resolution", false);
                self.set_bool("ai.frame_generation", false);
                self.set_int("controller.poll_hz", 1000);
            }
        }
        self.dirty = true;
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Preset {
    LowLatency,
    Performance,
    Balanced,
    Cinematic,
}

impl Preset {
    pub fn label(self) -> &'static str {
        match self {
            Preset::LowLatency => "Low latency",
            Preset::Performance => "Performance",
            Preset::Balanced => "Balanced",
            Preset::Cinematic => "Cinematic",
        }
    }

    pub fn hint(self) -> &'static str {
        match self {
            Preset::LowLatency => "Buffer 0 - no AI - 60 fps",
            Preset::Performance => "FG on - buffer 0 - 1000 Hz",
            Preset::Balanced => "SR quality - buffer 1",
            Preset::Cinematic => "30 fps - DLAA - FG 2x",
        }
    }
}

/// Status pushed by the engine over the bridge.
#[derive(Clone, Debug, Default)]
pub struct Status {
    pub engine_version: String,
    pub state: String,
    pub connected: bool,
    pub streaming: bool,
    pub connecting: bool,
    pub armed: bool,
    pub message: String,
    pub message_seq: u64,
    pub message_kind: String,
    pub message_age_ms: f64,
    pub retry_eligible: bool,
    pub auto_retry: bool,
    pub failure: String,
    pub retry_hint: String,
    pub console_name: String,
    pub console_address: String,
    pub codec: String,
    pub width: i64,
    pub height: i64,
    pub fps: f64,
    pub content_fps: f64,
    pub bitrate_kbps: f64,
    pub loss_percent: f64,
    pub jitter_ms: f64,
    pub decode_ms: f64,
    pub decode_max: f64,
    pub loop_p99: f64,
    pub drops: i64,
    pub cadence_p50: f64,
    pub cadence_p99: f64,
    pub scanout_hz: f64,
    pub refresh_holds_per_s: f64,
    pub shown_fps: f64,
    pub age_ms: f64,
    pub present_lag_ms: f64,
    pub input_ms: f64,
    pub input_avg_ms: f64,
    pub update_state: String,
    pub update_version: String,
    pub update_notes: String,
    pub update_url: String,
    pub update_error: String,
    pub update_progress: f64,
    pub restart_pending: bool,
    pub sr_ms: f64,
    pub fg_ms: f64,
    pub generated: i64,
    pub fg_requested_multiplier: i64,
    pub fg_effective_multiplier: i64,
    pub fg_max_multiplier: i64,
    pub dlss_fg_ready: bool,
    pub dlss_fg_multi: bool,
    pub dlss_sr_ready: bool,
    pub fsr_sr_ready: bool,
    pub fsr_fg_ready: bool,
    pub dx12_surface: bool,
    pub sr_backend: String,
    pub fg_backend: String,
    pub sr_provider: String,
    pub fsr_provider: String,
    pub nr_runtime: bool,
    pub nr_runtime_valid: bool,
    pub nr_initialized: bool,
    pub nr_active: bool,
    pub nr_processing: bool,
    pub nr_child_pid: i64,
    pub nr_error: String,
    pub nr_ready: bool,
    pub nr_ms: f64,
    pub worker_ready: bool,
    pub sr_active: bool,
    pub dlaa_active: bool,
    pub dlssg_active: bool,
    pub mfg_active: bool,
    pub proxy_supported: bool,
    pub proxy_present: bool,
    pub proxy_mapped: bool,
    pub proxy_ready: bool,
    pub proxy_error: String,
    pub fallback_active: bool,
    pub fallback_reason: String,
    pub ai_pipeline_mode: i64,
    pub active_features: String,
    pub initialization_errors: String,
    pub gpu: String,
    pub driver: String,
    /// "wifi", "ethernet", "other" or "unknown": the adapter carrying the
    /// default route, published by the engine.
    pub link: String,
    pub has_credentials: bool,
    pub discovering: bool,
    pub pairing: bool,
    pub pairing_message: String,
    pub pairing_seq: u64,
    pub pairing_kind: String,
    pub pairing_age_ms: f64,
    pub notice_seq: u64,
    pub notice_kind: String,
    pub notice_text: String,
    pub notice_action: String,
    pub notice_age_ms: f64,
    pub psn_id: String,
    pub vram_mb: i64,
}

/// The last operation-result sequences the shell has already shown. Keeping
/// this separate from `Status` means a status refresh cannot replay an old
/// success or error, and a late worker cannot overwrite a newer result.
#[derive(Clone, Debug, Default)]
pub struct SeenNotices {
    pub message: u64,
    pub pairing: u64,
    pub notice: u64,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UiNotice {
    pub text: String,
    pub error: bool,
    pub action: String,
    /// "shell", "pairing" or "message". Tests and diagnostics use it to prove
    /// which result won when two channels became ready together.
    pub source: &'static str,
}

impl Status {
    /// The engine only enables NR when the runtime is present *and* valid.
    /// Presets and controls must use the same condition.
    pub fn nr_usable(&self) -> bool {
        self.nr_runtime && self.nr_runtime_valid
    }

    pub fn from_json(value: &Value) -> Self {
        let g = |k: &str| value.get(k);
        let s = |k: &str| g(k).and_then(Value::as_str).unwrap_or_default().to_string();
        let i = |k: &str| g(k).and_then(Value::as_i64).unwrap_or(0);
        let u = |k: &str| g(k).and_then(Value::as_u64).unwrap_or(0);
        let f = |k: &str| g(k).and_then(Value::as_f64).unwrap_or(0.0);
        let b = |k: &str| g(k).and_then(Value::as_bool).unwrap_or(false);
        Self {
            engine_version: s("engine_version"),
            state: s("state"),
            connected: b("connected"),
            streaming: b("streaming"),
            connecting: b("connecting"),
            armed: b("armed"),
            message: s("message"),
            message_seq: u("message_seq"),
            message_kind: s("message_kind"),
            message_age_ms: f("message_age_ms"),
            retry_eligible: b("retry_eligible"),
            auto_retry: b("auto_retry"),
            failure: s("failure"),
            retry_hint: s("retry_hint"),
            console_name: s("console_name"),
            console_address: s("console_address"),
            codec: s("codec"),
            width: i("width"),
            height: i("height"),
            fps: f("fps"),
            content_fps: f("content_fps"),
            bitrate_kbps: f("bitrate"),
            loss_percent: f("loss"),
            jitter_ms: f("jitter"),
            decode_ms: f("decode_ms"),
            decode_max: f("decode_max"),
            loop_p99: f("loop_p99"),
            drops: i("drops"),
            cadence_p50: f("cadence_p50"),
            cadence_p99: f("cadence_p99"),
            scanout_hz: f("scanout_hz"),
            refresh_holds_per_s: f("refresh_holds_per_s"),
            shown_fps: f("shown_fps"),
            age_ms: f("age_ms").max(0.0),
            present_lag_ms: f("present_lag_ms").max(0.0),
            input_ms: f("input_ms"),
            input_avg_ms: f("input_avg_ms"),
            update_state: s("update_state"),
            update_version: s("update_version"),
            update_notes: s("update_notes"),
            update_url: s("update_url"),
            update_error: s("update_error"),
            update_progress: f("update_progress"),
            restart_pending: b("restart_pending"),
            sr_ms: f("sr_ms"),
            fg_ms: f("fg_ms"),
            generated: i("generated"),
            fg_requested_multiplier: i("fg_requested_multiplier"),
            fg_effective_multiplier: i("fg_effective_multiplier"),
            fg_max_multiplier: i("fg_max_multiplier"),
            dlss_fg_ready: b("dlss_fg_ready"),
            dlss_fg_multi: b("dlss_fg_multi"),
            dlss_sr_ready: b("dlss_sr_ready"),
            fsr_sr_ready: b("fsr_sr_ready"),
            fsr_fg_ready: b("fsr_fg_ready"),
            dx12_surface: b("dx12_surface"),
            sr_backend: s("sr_backend"),
            fg_backend: s("fg_backend"),
            sr_provider: s("sr_provider"),
            fsr_provider: s("fsr_provider"),
            nr_runtime: b("nr_runtime"),
            nr_runtime_valid: b("nr_runtime_valid"),
            nr_initialized: b("nr_initialized"),
            nr_active: b("nr_active"),
            nr_processing: b("nr_processing"),
            nr_child_pid: i("nr_child_pid"),
            nr_error: s("nr_error"),
            nr_ready: b("nr_ready"),
            nr_ms: f("nr_ms"),
            worker_ready: b("worker_ready"),
            sr_active: b("sr_active"),
            dlaa_active: b("dlaa_active"),
            dlssg_active: b("dlssg_active"),
            mfg_active: b("mfg_active"),
            proxy_supported: b("proxy_supported"),
            proxy_present: b("proxy_present"),
            proxy_mapped: b("proxy_mapped"),
            proxy_ready: b("proxy_ready"),
            proxy_error: s("proxy_error"),
            fallback_active: b("fallback_active"),
            fallback_reason: s("fallback_reason"),
            ai_pipeline_mode: i("ai_pipeline_mode"),
            active_features: s("active_features"),
            initialization_errors: s("initialization_errors"),
            gpu: s("gpu"),
            driver: s("driver"),
            link: s("link"),
            has_credentials: b("has_credentials"),
            discovering: b("discovering"),
            pairing: b("pairing"),
            pairing_message: s("pairing_message"),
            pairing_seq: u("pairing_seq"),
            pairing_kind: s("pairing_kind"),
            pairing_age_ms: f("pairing_age_ms"),
            notice_seq: u("notice_seq"),
            notice_kind: s("notice_kind"),
            notice_text: s("notice_text"),
            notice_action: s("notice_action"),
            notice_age_ms: f("notice_age_ms"),
            psn_id: s("psn_id"),
            vram_mb: i("vram_mb"),
        }
    }

    /// Returns the next operation result exactly once per sequence. Results
    /// older than ten seconds are marked seen but not replayed: a shell that
    /// reconnects after a failure must not present it as a fresh success.
    pub fn take_notice(&self, seen: &mut SeenNotices) -> Option<UiNotice> {
        const MAX_AGE_MS: f64 = 10_000.0;
        let fresh = |age: f64| age >= 0.0 && age <= MAX_AGE_MS;

        if self.notice_seq > seen.notice {
            seen.notice = self.notice_seq;
            if fresh(self.notice_age_ms)
                && !self.notice_text.is_empty()
                && self.notice_kind != "progress"
            {
                // Suppress service results that are older than this shell
                // operation. A genuinely newer service result (for example a
                // connect failure that completed after the shell action) stays
                // unseen and is allowed to appear on the next snapshot.
                if self.pairing_age_ms >= self.notice_age_ms {
                    seen.pairing = self.pairing_seq;
                }
                if self.message_age_ms >= self.notice_age_ms {
                    seen.message = self.message_seq;
                }
                return Some(UiNotice {
                    text: self.notice_text.clone(),
                    error: self.notice_kind == "error",
                    action: self.notice_action.clone(),
                    source: "shell",
                });
            }
        }
        if self.pairing_seq > seen.pairing {
            seen.pairing = self.pairing_seq;
            if fresh(self.pairing_age_ms)
                && !self.pairing_message.is_empty()
                && self.pairing_kind != "progress"
            {
                // If the connect result is older, it is not allowed to follow
                // the pairing result as a separate stale toast.
                if self.message_age_ms >= self.pairing_age_ms {
                    seen.message = self.message_seq;
                }
                return Some(UiNotice {
                    text: self.pairing_message.clone(),
                    error: self.pairing_kind == "error",
                    action: String::new(),
                    source: "pairing",
                });
            }
        }
        if self.message_seq > seen.message {
            seen.message = self.message_seq;
            if fresh(self.message_age_ms)
                && !self.message.is_empty()
                && self.message_kind != "progress"
            {
                if self.pairing_age_ms >= self.message_age_ms {
                    seen.pairing = self.pairing_seq;
                }
                return Some(UiNotice {
                    text: self.message.clone(),
                    error: self.message_kind == "error",
                    action: String::new(),
                    source: "message",
                });
            }
        }
        None
    }

    pub fn is_live(&self) -> bool {
        self.streaming
    }

    pub fn headline(&self) -> &'static str {
        if self.connecting {
            "Connecting"
        } else if self.streaming {
            "Streaming"
        } else if self.connected {
            "Connected"
        } else {
            "Idle"
        }
    }
}

pub type MapAlias = BTreeMap<String, Value>;

/// Small append-only log for shell-side diagnostics. The engine keeps its own
/// log next to this file.
pub fn log_line(message: &str) {
    use std::io::Write;
    static LOG_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());
    let _guard = LOG_LOCK.lock();
    let stamp = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    if let Ok(mut file) = std::fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(log_path())
    {
        let _ = writeln!(file, "{stamp} {message}");
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn parses_operation_result_fields() {
        let status = Status::from_json(&json!({
            "message": "Remote Play on Console is already in use",
            "message_seq": 7,
            "message_kind": "error",
            "message_age_ms": 120.0,
            "retry_eligible": true,
            "auto_retry": false,
            "failure": "in_use",
            "retry_hint": "Console is still releasing the previous session",
            "pairing_message": "Registration failed (wrong PIN or unreachable console)",
            "pairing_seq": 3,
            "pairing_kind": "error",
            "pairing_age_ms": 80.0,
            "notice_seq": 11,
            "notice_kind": "success",
            "notice_text": "Manual console address applied",
            "notice_action": "pairing",
            "notice_age_ms": 40.0
        }));
        assert_eq!(status.message_seq, 7);
        assert_eq!(status.message_kind, "error");
        assert!(status.retry_eligible);
        assert!(!status.auto_retry);
        assert_eq!(status.failure, "in_use");
        assert!(status.retry_hint.contains("releasing"));
        assert_eq!(status.pairing_seq, 3);
        assert_eq!(status.pairing_kind, "error");
        assert_eq!(status.notice_seq, 11);
        assert_eq!(status.notice_text, "Manual console address applied");
        assert_eq!(status.notice_action, "pairing");
    }

    #[test]
    fn parses_refresh_holds_separately_from_drops() {
        let status = Status::from_json(&json!({
            "refresh_holds_per_s": 180.0,
            "shown_fps": 60.0,
            "drops": 3
        }));
        assert!((status.refresh_holds_per_s - 180.0).abs() < 0.001);
        assert_eq!(status.drops, 3);
    }

    #[test]
    fn nr_runtime_requires_presence_and_validity() {
        let mut status = Status::default();
        assert!(!status.nr_usable());
        status.nr_runtime = true;
        assert!(!status.nr_usable());
        status.nr_runtime_valid = true;
        assert!(status.nr_usable());
        status.nr_runtime = false;
        assert!(!status.nr_usable());
    }

    #[test]
    fn live_status_blocks_update_install() {
        let mut status = Status::default();
        assert!(!status.is_live());
        status.streaming = true;
        assert!(status.is_live());
        status.streaming = false;
        status.connected = true;
        assert!(!status.is_live());
    }

    #[test]
    fn shows_each_notice_once_and_keeps_action() {
        let mut status = Status {
            notice_seq: 1,
            notice_kind: "success".into(),
            notice_text: "Profile applied: Balanced".into(),
            notice_action: "pairing".into(),
            notice_age_ms: 10.0,
            ..Status::default()
        };
        let mut seen = SeenNotices::default();
        let notice = status.take_notice(&mut seen).expect("notice is shown");
        assert_eq!(notice.text, "Profile applied: Balanced");
        assert!(!notice.error);
        assert_eq!(notice.action, "pairing");
        assert_eq!(notice.source, "shell");
        assert!(status.take_notice(&mut seen).is_none());

        status.notice_seq = 2;
        status.notice_kind = "error".into();
        status.notice_text = "Profile apply failed: Access is denied".into();
        status.notice_action.clear();
        let notice = status.take_notice(&mut seen).expect("new error is shown");
        assert!(notice.error);
        assert!(notice.action.is_empty());
    }

    #[test]
    fn ignores_stale_sequence_and_old_age() {
        let mut status = Status {
            message_seq: 4,
            message_kind: "success".into(),
            message: "Streaming 1920x1080@60".into(),
            message_age_ms: 50.0,
            ..Status::default()
        };
        let mut seen = SeenNotices {
            message: 4,
            ..SeenNotices::default()
        };
        assert!(status.take_notice(&mut seen).is_none());

        status.message_seq = 5;
        status.message_age_ms = 20_000.0;
        assert!(status.take_notice(&mut seen).is_none());
        // Marked seen even though it was too old: it must not replay later.
        status.message_age_ms = 50.0;
        assert!(status.take_notice(&mut seen).is_none());
    }

    #[test]
    fn progress_is_not_a_notice_but_terminal_pairing_is() {
        let mut status = Status {
            pairing_seq: 2,
            pairing_kind: "progress".into(),
            pairing_message: "Pairing...".into(),
            pairing_age_ms: 20.0,
            ..Status::default()
        };
        let mut seen = SeenNotices::default();
        assert!(status.take_notice(&mut seen).is_none());

        status.pairing_seq = 3;
        status.pairing_kind = "success".into();
        status.pairing_message = "Paired successfully".into();
        let notice = status.take_notice(&mut seen).expect("pairing result");
        assert_eq!(notice.text, "Paired successfully");
        assert!(!notice.error);
        assert_eq!(notice.source, "pairing");
    }

    #[test]
    fn shell_notice_supersedes_older_service_results() {
        let status = Status {
            notice_seq: 1,
            notice_kind: "success".into(),
            notice_text: "Manual console address applied".into(),
            notice_age_ms: 10.0,
            pairing_seq: 1,
            pairing_kind: "error".into(),
            pairing_message: "old pairing error".into(),
            pairing_age_ms: 20.0,
            message_seq: 1,
            message_kind: "error".into(),
            message: "old connect error".into(),
            message_age_ms: 30.0,
            ..Status::default()
        };
        let mut seen = SeenNotices::default();
        let notice = status.take_notice(&mut seen).expect("shell notice");
        assert_eq!(notice.text, "Manual console address applied");
        assert_eq!(notice.source, "shell");
        assert!(status.take_notice(&mut seen).is_none());
    }

    #[test]
    fn newer_service_result_survives_shell_notice() {
        let status = Status {
            notice_seq: 1,
            notice_kind: "success".into(),
            notice_text: "Manual console address applied".into(),
            notice_age_ms: 100.0,
            message_seq: 1,
            message_kind: "error".into(),
            message: "connect failed after the shell action".into(),
            message_age_ms: 10.0,
            ..Status::default()
        };
        let mut seen = SeenNotices::default();
        let shell = status.take_notice(&mut seen).expect("shell notice");
        assert_eq!(shell.source, "shell");
        let newer = status.take_notice(&mut seen).expect("newer service result");
        assert_eq!(newer.text, "connect failed after the shell action");
        assert_eq!(newer.source, "message");
    }
}
