//! Bridge to the C++ stream engine.
//!
//! The engine (`veyla-engine.exe --engine --bridge-port N`) owns streaming,
//! decode, audio, input, DLSS and the in-stream overlay. The shell owns the
//! window and the settings UI. Commands are plain lines over a loopback TCP
//! socket; status snapshots come back as `S <json>`.
//!
//! The port is chosen by the shell and passed on the command line, so the
//! bridge never listens on a well-known port and never triggers a firewall
//! prompt: loopback traffic is not filtered.

use std::io::{BufRead, BufReader, Write};
use std::net::{TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::mpsc::{self, Sender};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

use serde_json::Value;

use crate::model::Status;

#[derive(Clone, Debug, Default)]
pub struct Device {
    pub id: String,
    pub name: String,
    pub is_default: bool,
}

#[derive(Clone, Debug, Default)]
pub struct Monitor {
    pub index: i64,
    pub name: String,
    pub width: i64,
    pub height: i64,
    pub hz: i64,
    pub primary: bool,
}

#[derive(Clone, Debug, Default)]
pub struct ProfileInfo {
    pub id: String,
    pub name: String,
    pub is_default: bool,
}

#[derive(Clone, Debug, Default)]
pub struct Devices {
    pub audio: Vec<Device>,
    pub monitors: Vec<Monitor>,
    pub gpus: Vec<String>,
}

impl Devices {
    fn from_json(value: &Value) -> Self {
        let mut devices = Devices::default();
        if let Some(list) = value.get("audio").and_then(Value::as_array) {
            for item in list {
                devices.audio.push(Device {
                    id: item.get("id").and_then(Value::as_str).unwrap_or_default().to_string(),
                    name: item.get("name").and_then(Value::as_str).unwrap_or_default().to_string(),
                    is_default: item.get("default").and_then(Value::as_bool).unwrap_or(false),
                });
            }
        }
        if let Some(list) = value.get("monitors").and_then(Value::as_array) {
            for item in list {
                devices.monitors.push(Monitor {
                    index: item.get("index").and_then(Value::as_i64).unwrap_or(0),
                    name: item.get("name").and_then(Value::as_str).unwrap_or_default().to_string(),
                    width: item.get("width").and_then(Value::as_i64).unwrap_or(0),
                    height: item.get("height").and_then(Value::as_i64).unwrap_or(0),
                    hz: item.get("hz").and_then(Value::as_i64).unwrap_or(0),
                    primary: item.get("primary").and_then(Value::as_bool).unwrap_or(false),
                });
            }
        }
        if let Some(list) = value.get("gpus").and_then(Value::as_array) {
            for item in list {
                if let Some(name) = item.as_str() {
                    devices.gpus.push(name.to_string());
                }
            }
        }
        devices
    }
}

#[derive(Clone, Default)]
pub struct ConsoleInfo {
    pub name: String,
    pub address: String,
    pub kind: String,
    pub status: String,
}

#[derive(Default)]
pub struct Shared {
    pub status: Status,
    pub rev: u64,
    pub online: bool,
    pub devices: Option<Devices>,
    pub devices_rev: u64,
    pub profiles: Vec<ProfileInfo>,
    pub profiles_rev: u64,
    pub consoles: Vec<ConsoleInfo>,
    pub consoles_rev: u64,
    pub psn_url: Option<String>,
    pub events: Vec<String>,
    /// Set once the engine confirms that the setup process started. The shell
    /// quits only after this is true, so a rejected signature or a failed
    /// launch leaves the app open with an explanation.
    pub update_launched: bool,
}

struct EngineInner {
    child: Mutex<Child>,
    tx: Sender<String>,
}

#[derive(Clone)]
pub struct Engine {
    inner: Arc<EngineInner>,
    pub shared: Arc<Mutex<Shared>>,
}

impl Engine {
    pub fn start(path: &Path) -> Option<Self> {
        // Reserve a free loopback port, then hand it to the engine.
        let listener = TcpListener::bind("127.0.0.1:0").ok()?;
        let port = listener.local_addr().ok()?.port();
        drop(listener);

        let mut child = Command::new(path)
            .arg("--engine")
            .arg("--bridge-port")
            .arg(port.to_string())
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .env("VEYLA_PARENT_PID", std::process::id().to_string())
            .spawn()
            .ok()?;
        let (tx, rx) = mpsc::channel::<String>();
        let shared = Arc::new(Mutex::new(Shared::default()));
        let state = Arc::clone(&shared);

        thread::spawn(move || {
            crate::model::log_line(&format!("bridge: connecting to 127.0.0.1:{port}"));
            let mut pipe: Option<TcpStream> = None;
            for _ in 0..200 {
                match TcpStream::connect(("127.0.0.1", port)) {
                    Ok(stream) => {
                        pipe = Some(stream);
                        break;
                    }
                    Err(_) => thread::sleep(Duration::from_millis(50)),
                }
            }
            let Some(stream) = pipe else {
                crate::model::log_line("bridge: connect failed");
                return;
            };
            let _ = stream.set_nodelay(true);
            let Ok(reader_stream) = stream.try_clone() else {
                crate::model::log_line("bridge: clone failed");
                return;
            };
            crate::model::log_line("bridge: connected");
            state.lock().unwrap().online = true;

            thread::spawn(move || {
                let mut stream = stream;
                for command in rx {
                    crate::model::log_line(&format!("bridge: send {command}"));
                    if writeln!(stream, "{command}").is_err() {
                        crate::model::log_line("bridge: write failed");
                        break;
                    }
                    let _ = stream.flush();
                }
            });

            let mut reader = BufReader::new(reader_stream);
            let mut line = String::new();
            loop {
                line.clear();
                match reader.read_line(&mut line) {
                    Ok(0) | Err(_) => break,
                    Ok(_) => {}
                }
                if let Some(body) = line.strip_prefix("E ") {
                    let body = body.trim();
                    if body == "overlay-toggle" {
                        crate::model::log_line("bridge: event overlay-toggle");
                        let mut state = state.lock().unwrap();
                        state.events.push("overlay-toggle".to_string());
                    } else if body == "update-launched" {
                        crate::model::log_line("bridge: event update-launched");
                        let mut state = state.lock().unwrap();
                        state.update_launched = true;
                    } else if let Ok(value) = serde_json::from_str::<Value>(body) {
                        match value.get("kind").and_then(Value::as_str) {
                            Some("profiles") => {
                            let mut state = state.lock().unwrap();
                            state.profiles.clear();
                            if let Some(items) = value.get("items").and_then(Value::as_array) {
                                for item in items {
                                    state.profiles.push(ProfileInfo {
                                        id: item.get("id").and_then(Value::as_str).unwrap_or_default().to_string(),
                                        name: item.get("name").and_then(Value::as_str).unwrap_or_default().to_string(),
                                        is_default: item.get("default").and_then(Value::as_bool).unwrap_or(false),
                                    });
                                }
                            }
                            state.profiles_rev += 1;
                            }
                            Some("consoles") => {
                                let mut state = state.lock().unwrap();
                                state.consoles.clear();
                                if let Some(items) = value.get("items").and_then(Value::as_array) {
                                    for item in items {
                                        state.consoles.push(ConsoleInfo {
                                            name: item.get("name").and_then(Value::as_str).unwrap_or_default().to_string(),
                                            address: item.get("address").and_then(Value::as_str).unwrap_or_default().to_string(),
                                            kind: item.get("type").and_then(Value::as_str).unwrap_or_default().to_string(),
                                            status: item.get("status").and_then(Value::as_str).unwrap_or_default().to_string(),
                                        });
                                    }
                                }
                                state.consoles_rev += 1;
                            }
                            Some("psn_url") => {
                                let mut state = state.lock().unwrap();
                                state.psn_url = value.get("url").and_then(Value::as_str).map(|s| s.to_string());
                            }
                            Some("devices") => {
                            let devices = Devices::from_json(&value);
                            let mut state = state.lock().unwrap();
                            state.devices = Some(devices);
                            state.devices_rev += 1;
                            if state.devices_rev <= 2 {
                                let a = state.devices.as_ref().map(|d| d.audio.len()).unwrap_or(0);
                                let m = state.devices.as_ref().map(|d| d.monitors.len()).unwrap_or(0);
                                let g = state.devices.as_ref().map(|d| d.gpus.len()).unwrap_or(0);
                                drop(state);
                                crate::model::log_line(&format!(
                                    "bridge: devices audio={a} monitors={m} gpus={g}"
                                ));
                            }
                            }
                            _ => {}
                        }
                    }
                    continue;
                }
                let Some(body) = line.strip_prefix("S ") else {
                    continue;
                };
                let Ok(value) = serde_json::from_str::<Value>(body.trim()) else {
                    continue;
                };
                let status = Status::from_json(&value);
                let mut state = state.lock().unwrap();
                state.status = status;
                state.rev += 1;
                if state.rev <= 3 {
                    let rev = state.rev;
                    let name = state.status.state.clone();
                    drop(state);
                    crate::model::log_line(&format!("bridge: status rev {rev} state {name}"));
                }
            }
            crate::model::log_line("bridge: reader ended");
            state.lock().unwrap().online = false;
        });

        if let Ok(Some(_)) = child.try_wait() {
            return None;
        }

        Some(Self {
            inner: Arc::new(EngineInner {
                child: Mutex::new(child),
                tx,
            }),
            shared,
        })
    }

    pub fn send(&self, command: &str) {
        let _ = self.inner.tx.send(command.to_string());
    }

    pub fn online(&self) -> bool {
        self.shared.lock().map(|s| s.online).unwrap_or(false)
    }
}

impl Drop for EngineInner {
    fn drop(&mut self) {
        let _ = self.tx.send("shutdown".to_string());
        let Ok(mut child) = self.child.lock() else {
            return;
        };
        for _ in 0..12 {
            if let Ok(Some(_)) = child.try_wait() {
                return;
            }
            thread::sleep(Duration::from_millis(25));
        }
        let _ = child.kill();
        let _ = child.wait();
    }
}

/// Locates the engine next to the shell, or in the development build tree.
/// Write the DLSS-G preset into the proxy INI before the engine starts. The
/// proxy reads this file once at process start; changing it while the engine
/// is running only takes effect on the next launch.
pub fn sync_dlssg_preset(preset: i64) {
    let value = match preset {
        1 => "B",
        2 => "C",
        _ => "A",
    };
    let Ok(exe) = std::env::current_exe() else {
        return;
    };
    let Some(dir) = exe.parent() else {
        return;
    };
    let path = dir.join("dlssg_sm86.ini");
    let Ok(text) = std::fs::read_to_string(&path) else {
        return;
    };
    let mut out = String::with_capacity(text.len() + 16);
    let mut in_dlssg = false;
    let mut replaced = false;
    for line in text.split_inclusive('\n') {
        let trimmed = line.trim_start();
        if trimmed.starts_with('[') {
            in_dlssg = trimmed
                .trim_end_matches(|c: char| c == '\r' || c == '\n')
                .eq_ignore_ascii_case("[DLSSG]");
        }
        if in_dlssg && !replaced && trimmed.starts_with("Preset=") {
            let ending = if line.ends_with("\r\n") {
                "\r\n"
            } else if line.ends_with('\n') {
                "\n"
            } else {
                ""
            };
            out.push_str(&format!("Preset={value}{ending}"));
            replaced = true;
        } else {
            out.push_str(line);
        }
    }
    if replaced && out != text {
        if std::fs::write(&path, out).is_ok() {
            crate::model::log_line(&format!("DLSS-G preset -> {value}"));
        }
    }
}

pub fn engine_path() -> Option<PathBuf> {
    if let Some(path) = std::env::var_os("BRP_ENGINE") {
        let path = PathBuf::from(path);
        if path.exists() {
            return Some(path);
        }
    }
    let exe = std::env::current_exe().ok()?;
    let dir = exe.parent()?.to_path_buf();
    let mut candidates = vec![dir.join("veyla-engine.exe")];
    // A source-tree `cargo run` or debug build finds the current engine here.
    candidates.push(dir.join(r"..\..\..\build-perf\Release\veyla-engine.exe"));
    candidates.push(dir.join(r"..\..\..\build\Release\veyla-engine.exe"));
    candidates.into_iter().find(|path| path.exists())
}
