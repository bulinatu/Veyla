//! Veyla unified installer engine.
//!
//! One executable owns install, update, repair and uninstall. The setup carries
//! a ZIP payload plus a signed manifest; the app verifies the setup hash before
//! launching it. Nothing here touches `%APPDATA%` except the explicit opt-in
//! uninstall action.

use std::collections::BTreeSet;
use std::ffi::OsStr;
use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom, Write};
use std::os::windows::ffi::OsStrExt;
use std::os::windows::process::CommandExt;
use std::path::{Component, Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use sha2::{Digest, Sha256};
use windows_sys::Win32::Foundation::{
    CloseHandle, GetLastError, ERROR_ALREADY_EXISTS, HANDLE, INVALID_HANDLE_VALUE,
};
use windows_sys::Win32::Storage::FileSystem::{
    GetDiskFreeSpaceExW, MoveFileExW, MOVEFILE_REPLACE_EXISTING, MOVEFILE_WRITE_THROUGH,
};
use windows_sys::Win32::System::Diagnostics::ToolHelp::{
    CreateToolhelp32Snapshot, Process32FirstW, Process32NextW, PROCESSENTRY32W,
    TH32CS_SNAPPROCESS,
};
use windows_sys::Win32::System::Threading::{
    CreateMutexW, OpenProcess, WaitForSingleObject, PROCESS_SYNCHRONIZE,
};
use winreg::enums::HKEY_CURRENT_USER;
use winreg::RegKey;

use crate::release_key;

pub const PRODUCT: &str = "Veyla";
pub const APP_EXE: &str = "veyla.exe";
pub const SETUP_EXE: &str = "veyla-setup.exe";
pub const MANIFEST_FILE: &str = "install-manifest.txt";
pub const SIGNATURE_FILE: &str = "install-manifest.sig";
pub const STATE_FILE: &str = "install-state.txt";
pub const INSTALLER_PROTOCOL: u32 = 1;
pub const FOOTER_MAGIC: &[u8; 8] = b"VYLSET01";
pub const CREATE_NO_WINDOW: u32 = 0x0800_0000;
const MAX_MANIFEST_BYTES: u64 = 4 * 1024 * 1024;
const MIN_FREE_MARGIN: u64 = 96 * 1024 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Mode {
    Install,
    Update,
    Repair,
    Uninstall,
    Maintenance,
    Dependencies,
}

impl Mode {
    pub fn label(self) -> &'static str {
        match self {
            Mode::Install => "Install",
            Mode::Update => "Update",
            Mode::Repair => "Repair",
            Mode::Uninstall => "Uninstall",
            Mode::Maintenance => "Maintenance",
            Mode::Dependencies => "Dependencies",
        }
    }
}

#[derive(Clone, Debug)]
pub struct Options {
    pub mode: Mode,
    pub dir: Option<PathBuf>,
    pub wait_pid: u32,
    pub expected_version: Option<String>,
    pub allow_downgrade: bool,
    pub headless: bool,
    pub yes: bool,
    pub from_temp: bool,
    pub no_launch: bool,
    pub components_manifest: Option<PathBuf>,
    pub components_signature: Option<PathBuf>,
    pub components_url: Option<String>,
    pub components_cache: Option<PathBuf>,
    pub offline_components: bool,
    pub install_ai_runtime: bool,
}

impl Default for Options {
    fn default() -> Self {
        Self {
            mode: Mode::Install,
            dir: None,
            wait_pid: 0,
            expected_version: None,
            allow_downgrade: false,
            headless: false,
            yes: false,
            from_temp: false,
            no_launch: false,
            components_manifest: None,
            components_signature: None,
            components_url: None,
            components_cache: None,
            offline_components: false,
            install_ai_runtime: true,
        }
    }
}

#[derive(Clone, Debug)]
pub struct ManifestFile {
    pub path: String,
    pub size: u64,
    pub hash: [u8; 32],
}

#[derive(Clone, Debug)]
pub struct Manifest {
    pub version: String,
    pub installer_protocol: u32,
    pub files: Vec<ManifestFile>,
    pub raw: Vec<u8>,
    pub signature: Vec<u8>,
}

#[derive(Clone, Debug, Default)]
pub struct InstallState {
    pub version: String,
    pub install_dir: PathBuf,
    pub setup_sha256: String,
    pub start_menu: bool,
    pub desktop: bool,
    pub installed_at: u64,
}

#[derive(Clone, Debug)]
pub struct Outcome {
    pub mode: Mode,
    pub version: String,
    pub install_dir: PathBuf,
    pub files_written: usize,
    pub files_removed: usize,
    pub warning: Option<String>,
}

#[derive(Clone, Copy, Debug)]
pub enum Phase {
    Preparing,
    Extracting,
    Verifying,
    BackingUp,
    Installing,
    Finalizing,
    Removing,
    Done,
}

impl Phase {
    pub fn label(self) -> &'static str {
        match self {
            Phase::Preparing => "Preparing",
            Phase::Extracting => "Extracting verified package",
            Phase::Verifying => "Verifying files",
            Phase::BackingUp => "Protecting the existing installation",
            Phase::Installing => "Installing files",
            Phase::Finalizing => "Finishing",
            Phase::Removing => "Removing files",
            Phase::Done => "Complete",
        }
    }
}

pub type ProgressFn<'a> = dyn Fn(Phase, f32, &str) + 'a;

pub fn progress(progress: &ProgressFn<'_>, phase: Phase, fraction: f32, message: &str) {
    progress(phase, fraction.clamp(0.0, 1.0), message);
}

fn wide(text: impl AsRef<OsStr>) -> Vec<u16> {
    text.as_ref().encode_wide().chain(std::iter::once(0)).collect()
}

fn last_error() -> std::io::Error {
    std::io::Error::last_os_error()
}

fn hash_bytes(data: &[u8]) -> [u8; 32] {
    let mut hasher = Sha256::new();
    hasher.update(data);
    hasher.finalize().into()
}

fn hash_file(path: &Path) -> std::io::Result<[u8; 32]> {
    let mut file = File::open(path)?;
    let mut hasher = Sha256::new();
    let mut buffer = vec![0u8; 1024 * 1024];
    loop {
        let read = file.read(&mut buffer)?;
        if read == 0 {
            break;
        }
        hasher.update(&buffer[..read]);
    }
    Ok(hasher.finalize().into())
}

pub fn hex(bytes: &[u8]) -> String {
    const DIGITS: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(bytes.len() * 2);
    for &byte in bytes {
        out.push(DIGITS[(byte >> 4) as usize] as char);
        out.push(DIGITS[(byte & 0xf) as usize] as char);
    }
    out
}

pub fn sha256_text(path: &Path) -> std::io::Result<String> {
    Ok(hex(&hash_file(path)?))
}

fn encode_base64(bytes: &[u8]) -> String {
    const ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity((bytes.len() + 2) / 3 * 4);
    let mut index = 0;
    while index + 3 <= bytes.len() {
        let value = ((bytes[index] as u32) << 16)
            | ((bytes[index + 1] as u32) << 8)
            | bytes[index + 2] as u32;
        out.push(ALPHABET[((value >> 18) & 63) as usize] as char);
        out.push(ALPHABET[((value >> 12) & 63) as usize] as char);
        out.push(ALPHABET[((value >> 6) & 63) as usize] as char);
        out.push(ALPHABET[(value & 63) as usize] as char);
        index += 3;
    }
    match bytes.len() - index {
        1 => {
            let value = (bytes[index] as u32) << 16;
            out.push(ALPHABET[((value >> 18) & 63) as usize] as char);
            out.push(ALPHABET[((value >> 12) & 63) as usize] as char);
            out.push_str("==");
        }
        2 => {
            let value = ((bytes[index] as u32) << 16) | ((bytes[index + 1] as u32) << 8);
            out.push(ALPHABET[((value >> 18) & 63) as usize] as char);
            out.push(ALPHABET[((value >> 12) & 63) as usize] as char);
            out.push(ALPHABET[((value >> 6) & 63) as usize] as char);
            out.push('=');
        }
        _ => {}
    }
    out
}

fn write_atomic_bytes(target: &Path, bytes: &[u8]) -> Result<(), String> {
    let temp = target.with_extension(format!(
        "{}.veyla-new",
        target.extension().and_then(|e| e.to_str()).unwrap_or_default()
    ));
    let _ = fs::remove_file(&temp);
    fs::write(&temp, bytes).map_err(|e| format!("Cannot stage {}: {e}", target.display()))?;
    if let Err(error) = atomic_move(&temp, target) {
        let _ = fs::remove_file(&temp);
        return Err(error);
    }
    Ok(())
}

fn decode_base64(text: &str) -> Option<Vec<u8>> {
    let mut values = Vec::new();
    for byte in text.bytes() {
        let value = match byte {
            b'A'..=b'Z' => byte - b'A',
            b'a'..=b'z' => byte - b'a' + 26,
            b'0'..=b'9' => byte - b'0' + 52,
            b'+' => 62,
            b'/' => 63,
            b'=' | b'\r' | b'\n' | b' ' | b'\t' => continue,
            _ => return None,
        };
        values.push(value);
    }
    if values.len() % 4 == 1 {
        return None;
    }
    let mut out = Vec::with_capacity(values.len() * 3 / 4);
    let mut index = 0;
    while index + 3 < values.len() {
        out.push((values[index] << 2) | (values[index + 1] >> 4));
        out.push((values[index + 1] << 4) | (values[index + 2] >> 2));
        out.push((values[index + 2] << 6) | values[index + 3]);
        index += 4;
    }
    match values.len() - index {
        2 => out.push((values[index] << 2) | (values[index + 1] >> 4)),
        3 => {
            out.push((values[index] << 2) | (values[index + 1] >> 4));
            out.push((values[index + 1] << 4) | (values[index + 2] >> 2));
        }
        _ => {}
    }
    Some(out)
}

fn verify_release_signature(data: &[u8], signature: &[u8]) -> bool {
    let Some(modulus) = release_key::decode_hex(release_key::RELEASE_MODULUS_HEX) else {
        return false;
    };
    let Some(exponent) = release_key::decode_hex(release_key::RELEASE_EXPONENT_HEX) else {
        return false;
    };
    let key = ring::signature::RsaPublicKeyComponents {
        n: modulus.as_slice(),
        e: exponent.as_slice(),
    };
    key.verify(
        &ring::signature::RSA_PKCS1_2048_8192_SHA256,
        data,
        signature,
    )
    .is_ok()
}

pub fn verify_signed_bytes(data: &[u8], signature_base64: &str) -> bool {
    decode_base64(signature_base64)
        .map(|signature| verify_release_signature(data, &signature))
        .unwrap_or(false)
}

pub fn parse_version(text: &str) -> (Vec<u64>, Option<Vec<String>>) {
    let (base, pre) = match text.split_once('-') {
        Some((base, pre)) => (base, Some(pre)),
        None => (text, None),
    };
    let numbers = base
        .split('.')
        .map(|part| part.parse::<u64>().unwrap_or(0))
        .collect();
    let pre = pre.map(|value| {
        value
            .split('.')
            .map(|part| part.to_ascii_lowercase())
            .collect()
    });
    (numbers, pre)
}

/// Returns true when `new` is a higher version than `old`.
pub fn version_is_newer(new: &str, old: &str) -> bool {
    let (a, apre) = parse_version(new);
    let (b, bpre) = parse_version(old);
    if a != b {
        return a > b;
    }
    match (apre, bpre) {
        (None, None) => false,
        (None, Some(_)) => true,
        (Some(_), None) => false,
        (Some(a), Some(b)) => {
            for (left, right) in a.iter().zip(b.iter()) {
                if left != right {
                    return left > right;
                }
            }
            a.len() > b.len()
        }
    }
}

pub fn default_install_dir() -> PathBuf {
    if let Ok(local) = std::env::var("LOCALAPPDATA") {
        return PathBuf::from(local).join("Programs").join(PRODUCT);
    }
    if let Ok(appdata) = std::env::var("APPDATA") {
        return PathBuf::from(appdata).join(PRODUCT);
    }
    PathBuf::from("C:\\Veyla")
}

pub fn existing_install_from_registry() -> Option<PathBuf> {
    let key = RegKey::predef(HKEY_CURRENT_USER)
        .open_subkey(r"Software\Microsoft\Windows\CurrentVersion\Uninstall\Veyla")
        .ok()?;
    let location: String = key.get_value("InstallLocation").ok()?;
    let path = PathBuf::from(location);
    path.is_dir().then_some(path)
}

pub fn initial_install_dir() -> PathBuf {
    existing_install_from_registry().unwrap_or_else(default_install_dir)
}

pub fn start_menu_shortcut() -> Option<PathBuf> {
    Some(
        PathBuf::from(std::env::var_os("APPDATA")?)
            .join("Microsoft\\Windows\\Start Menu\\Programs\\Veyla.lnk"),
    )
}

pub fn desktop_shortcut() -> Option<PathBuf> {
    Some(PathBuf::from(std::env::var_os("USERPROFILE")?).join("Desktop\\Veyla.lnk"))
}

pub fn current_exe() -> std::io::Result<PathBuf> {
    std::env::current_exe()
}

pub fn normalize_absolute(path: &Path) -> PathBuf {
    std::path::absolute(path).unwrap_or_else(|_| path.to_path_buf())
}

fn path_string(path: &Path) -> String {
    path.to_string_lossy().into_owned()
}

fn same_path(a: &Path, b: &Path) -> bool {
    path_string(a).eq_ignore_ascii_case(&path_string(b))
}

fn is_under(path: &Path, parent: &Path) -> bool {
    let path = path_string(path).to_ascii_lowercase();
    let parent = path_string(parent).to_ascii_lowercase();
    path == parent
        || path
            .strip_prefix(&parent)
            .is_some_and(|rest| rest.starts_with('\\') || rest.starts_with('/'))
}

/// Rejects paths that would write into Windows or into a drive root. A plain
/// application folder below Program Files is allowed when the user has rights
/// (the installer will report an elevation requirement instead of guessing).
pub fn validate_install_path(path: &Path) -> Result<(), String> {
    if !path.is_absolute() {
        return Err("Choose an absolute installation folder.".into());
    }
    let mut components = path.components();
    match components.next() {
        Some(Component::Prefix(prefix)) => {
            if !matches!(prefix.kind(), std::path::Prefix::Disk(_)) {
                return Err("Network and device paths are not supported.".into());
            }
        }
        _ => return Err("Choose a local drive folder.".into()),
    }
    let root = path.ancestors().last().unwrap_or(path);
    if same_path(path, root) {
        return Err("Choose a folder, not a drive root.".into());
    }
    let text = path_string(path);
    if text.len() > 220 {
        return Err("The installation path is too long.".into());
    }
    for component in path.components() {
        if let Component::Normal(value) = component {
            let value = value.to_string_lossy();
            if value.is_empty()
                || value.ends_with('.')
                || value.ends_with(' ')
                || value.chars().any(|c| matches!(c, '<' | '>' | ':' | '"' | '|' | '?' | '*'))
            {
                return Err("The installation path contains an invalid name.".into());
            }
        }
    }
    let lower = text.to_ascii_lowercase();
    let windows = std::env::var("WINDIR")
        .unwrap_or_else(|_| "C:\\Windows".into())
        .to_ascii_lowercase();
    if lower == windows || lower.starts_with(&(windows + "\\")) {
        return Err("Windows system folders cannot be used.".into());
    }
    let profile = std::env::var("USERPROFILE").unwrap_or_default().to_ascii_lowercase();
    if !profile.is_empty() && lower == profile {
        return Err("Choose a folder inside your profile, not the profile root.".into());
    }
    Ok(())
}

pub fn writable(path: &Path) -> Result<(), String> {
    let mut probe = path.to_path_buf();
    while !probe.exists() {
        if !probe.pop() {
            return Err("The destination has no writable parent folder.".into());
        }
    }
    let test = probe.join(format!(".veyla-write-{}", std::process::id()));
    match File::create(&test) {
        Ok(_) => {
            let _ = fs::remove_file(&test);
            Ok(())
        }
        Err(error) => Err(format!(
            "The destination is not writable ({}). Choose another folder or restart as administrator.",
            error
        )),
    }
}

pub fn free_space(path: &Path) -> Option<u64> {
    let mut probe = path.to_path_buf();
    while !probe.exists() {
        if !probe.pop() {
            return None;
        }
    }
    let mut available = 0u64;
    let root = wide(probe);
    let ok = unsafe {
        GetDiskFreeSpaceExW(
            root.as_ptr(),
            &mut available,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
        )
    };
    (ok != 0).then_some(available)
}

fn install_lock_name(dir: &Path) -> Vec<u16> {
    let digest = hash_bytes(path_string(dir).to_ascii_lowercase().as_bytes());
    wide(format!("Local\\VeylaInstaller-{}", hex(&digest[..12])))
}

struct InstallLock(HANDLE);

impl Drop for InstallLock {
    fn drop(&mut self) {
        unsafe {
            CloseHandle(self.0);
        }
    }
}

fn acquire_install_lock(dir: &Path) -> Result<InstallLock, String> {
    let name = install_lock_name(dir);
    let handle = unsafe { CreateMutexW(std::ptr::null(), 1, name.as_ptr()) };
    if handle.is_null() {
        return Err(format!("Cannot create the installer lock ({})", last_error()));
    }
    if unsafe { GetLastError() } == ERROR_ALREADY_EXISTS {
        unsafe {
            CloseHandle(handle);
        }
        return Err("Another Veyla installer is already working on this installation.".into());
    }
    Ok(InstallLock(handle))
}

fn running_process_names() -> Vec<String> {
    let mut names = Vec::new();
    let snapshot = unsafe { CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0) };
    if snapshot == INVALID_HANDLE_VALUE {
        return names;
    }
    let mut entry: PROCESSENTRY32W = unsafe { std::mem::zeroed() };
    entry.dwSize = std::mem::size_of::<PROCESSENTRY32W>() as u32;
    let mut ok = unsafe { Process32FirstW(snapshot, &mut entry) };
    while ok != 0 {
        let end = entry
            .szExeFile
            .iter()
            .position(|&c| c == 0)
            .unwrap_or(entry.szExeFile.len());
        let name = String::from_utf16_lossy(&entry.szExeFile[..end]);
        names.push(name);
        ok = unsafe { Process32NextW(snapshot, &mut entry) };
    }
    unsafe {
        CloseHandle(snapshot);
    }
    names
}

pub fn veyla_processes_running() -> Vec<String> {
    ["veyla.exe", "veyla-engine.exe", "veyla-ai-worker.exe", "veyla-setup.exe"]
        .iter()
        .filter(|wanted| {
            running_process_names()
                .iter()
                .any(|name| name.eq_ignore_ascii_case(wanted))
        })
        .map(|name| name.to_string())
        .collect()
}

pub fn stop_veyla_processes() -> Result<(), String> {
    // Called only after an explicit UI confirmation. It never runs as part of
    // a normal update; the application closes itself first.
    let system = std::env::var("WINDIR").unwrap_or_else(|_| "C:\\Windows".into());
    let taskkill = Path::new(&system).join("System32\\taskkill.exe");
    for image in ["veyla.exe", "veyla-engine.exe", "veyla-ai-worker.exe"] {
        let _ = Command::new(&taskkill)
            .args(["/IM", image, "/F", "/T"])
            .creation_flags(CREATE_NO_WINDOW)
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status();
    }
    Ok(())
}

fn wait_for_pid(pid: u32, timeout: Duration) -> Result<(), String> {
    if pid == 0 {
        return Ok(());
    }
    let handle = unsafe { OpenProcess(PROCESS_SYNCHRONIZE, 0, pid) };
    if handle.is_null() {
        return Ok(());
    }
    let result = unsafe { WaitForSingleObject(handle, timeout.as_millis() as u32) };
    unsafe {
        CloseHandle(handle);
    }
    if result == 0 {
        Ok(())
    } else {
        Err("Veyla did not close in time. Close it and retry the update.".into())
    }
}

fn wait_for_veyla_exit(timeout: Duration) -> Result<(), String> {
    let start = SystemTime::now();
    loop {
        let running = veyla_processes_running();
        let running: Vec<_> = running
            .into_iter()
            .filter(|name| {
                let lower = name.to_ascii_lowercase();
                !lower.contains("setup") && !lower.contains("uninstall")
            })
            .collect();
        if running.is_empty() {
            return Ok(());
        }
        if start.elapsed().unwrap_or_default() >= timeout {
            return Err(format!(
                "Close Veyla before continuing (still running: {}).",
                running.join(", ")
            ));
        }
        std::thread::sleep(Duration::from_millis(250));
    }
}

fn app_path(dir: &Path) -> PathBuf {
    dir.join(APP_EXE)
}

fn setup_path(dir: &Path) -> PathBuf {
    dir.join(SETUP_EXE)
}

fn manifest_path(dir: &Path) -> PathBuf {
    dir.join(MANIFEST_FILE)
}

fn signature_path(dir: &Path) -> PathBuf {
    dir.join(SIGNATURE_FILE)
}

fn state_path(dir: &Path) -> PathBuf {
    dir.join(STATE_FILE)
}

fn safe_relative(path: &str) -> Option<PathBuf> {
    let normalized = path.replace('\\', "/");
    if normalized.is_empty() || normalized.starts_with('/') {
        return None;
    }
    let mut out = PathBuf::new();
    for component in normalized.split('/') {
        if component.is_empty() || component == "." || component == ".." {
            return None;
        }
        if component.contains(':') {
            return None;
        }
        out.push(component);
    }
    Some(out)
}

pub fn parse_manifest(raw: &[u8], signature: Vec<u8>) -> Result<Manifest, String> {
    let text = std::str::from_utf8(raw).map_err(|_| "Manifest is not UTF-8.")?;
    let mut version = String::new();
    let mut installer_protocol = 0u32;
    let mut files = Vec::new();
    let mut saw_header = false;
    for line in text.lines() {
        let line = line.trim_end_matches('\r');
        if line.is_empty() {
            continue;
        }
        if !saw_header {
            if line != "VEYLA-MANIFEST 1" {
                return Err("The package manifest is not a Veyla manifest.".into());
            }
            saw_header = true;
            continue;
        }
        if let Some(value) = line.strip_prefix("version=") {
            version = value.trim().to_string();
        } else if let Some(value) = line.strip_prefix("installer=") {
            installer_protocol = value.trim().parse().unwrap_or(0);
        } else if let Some(rest) = line.strip_prefix("file ") {
            let mut parts = rest.splitn(3, ' ');
            let hash = parts.next().ok_or("Malformed manifest file entry.")?;
            let size = parts
                .next()
                .ok_or("Malformed manifest file entry.")?
                .parse::<u64>()
                .map_err(|_| "Malformed manifest file size.")?;
            let relative = parts.next().ok_or("Malformed manifest file path.")?;
            let relative = safe_relative(relative)
                .ok_or_else(|| format!("Unsafe path in manifest: {relative}"))?;
            let mut bytes = [0u8; 32];
            let decoded = release_key::decode_hex(hash)
                .ok_or_else(|| format!("Malformed file hash: {hash}"))?;
            if decoded.len() != 32 {
                return Err(format!("Malformed file hash: {hash}"));
            }
            bytes.copy_from_slice(&decoded);
            files.push(ManifestFile {
                path: relative.to_string_lossy().replace('\\', "/"),
                size,
                hash: bytes,
            });
        }
    }
    if !saw_header || version.is_empty() || installer_protocol == 0 {
        return Err("The package manifest is incomplete.".into());
    }
    if installer_protocol > INSTALLER_PROTOCOL {
        return Err(format!(
            "This package needs a newer Veyla installer (format {}).",
            installer_protocol
        ));
    }
    if files.is_empty() {
        return Err("The package manifest contains no files.".into());
    }
    if files.len() > 20_000 {
        return Err("The package manifest contains too many files.".into());
    }
    Ok(Manifest {
        version,
        installer_protocol,
        files,
        raw: raw.to_vec(),
        signature,
    })
}

fn read_embedded_zip() -> Result<(PathBuf, PathBuf), String> {
    let exe = current_exe().map_err(|e| format!("Cannot locate the installer: {e}"))?;
    let mut file = File::open(&exe).map_err(|e| format!("Cannot open the installer: {e}"))?;
    let size = file
        .metadata()
        .map_err(|e| format!("Cannot read the installer: {e}"))?
        .len();
    if size < 24 {
        return Err("This setup has no embedded Veyla package.".into());
    }
    file.seek(SeekFrom::End(-24))
        .map_err(|e| format!("Cannot read the installer payload: {e}"))?;
    let mut footer = [0u8; 24];
    file.read_exact(&mut footer)
        .map_err(|e| format!("Cannot read the installer payload: {e}"))?;
    if &footer[..8] != FOOTER_MAGIC {
        return Err("This setup has no embedded Veyla package.".into());
    }
    let offset = u64::from_le_bytes(footer[8..16].try_into().unwrap());
    let length = u64::from_le_bytes(footer[16..24].try_into().unwrap());
    if length == 0 || offset < 24 || offset + length > size {
        return Err("The embedded package is truncated.".into());
    }
    let root = std::env::temp_dir().join(format!(
        "VeylaSetup-{}-{}",
        std::process::id(),
        SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0)
    ));
    fs::create_dir_all(&root).map_err(|e| format!("Cannot create the setup staging folder: {e}"))?;
    let zip = root.join("payload.zip");
    let mut source = File::open(&exe).map_err(|e| format!("Cannot open the installer: {e}"))?;
    source
        .seek(SeekFrom::Start(offset))
        .map_err(|e| format!("Cannot seek the installer payload: {e}"))?;
    let mut out = File::create(&zip).map_err(|e| format!("Cannot write the setup payload: {e}"))?;
    let mut left = length;
    let mut buffer = vec![0u8; 1024 * 1024];
    while left > 0 {
        let take = left.min(buffer.len() as u64) as usize;
        source
            .read_exact(&mut buffer[..take])
            .map_err(|e| format!("The embedded package is truncated: {e}"))?;
        out.write_all(&buffer[..take])
            .map_err(|e| format!("Cannot write the setup payload: {e}"))?;
        left -= take as u64;
    }
    Ok((zip, root))
}

fn read_zip_member(zip: &mut zip::ZipArchive<File>, name: &str) -> Result<Vec<u8>, String> {
    let mut entry = zip
        .by_name(name)
        .map_err(|_| format!("The package is missing {name}."))?;
    if entry.size() > MAX_MANIFEST_BYTES {
        return Err(format!("{name} is unexpectedly large."));
    }
    let mut data = Vec::with_capacity(entry.size() as usize);
    entry
        .read_to_end(&mut data)
        .map_err(|e| format!("Cannot read {name}: {e}"))?;
    Ok(data)
}

pub fn embedded_manifest() -> Result<Manifest, String> {
    let (zip_path, root) = read_embedded_zip()?;
    let file = File::open(&zip_path).map_err(|e| format!("Cannot open the package: {e}"))?;
    let mut archive =
        zip::ZipArchive::new(file).map_err(|e| format!("The package is damaged: {e}"))?;
    let raw = read_zip_member(&mut archive, MANIFEST_FILE)?;
    let signature_text = read_zip_member(&mut archive, SIGNATURE_FILE)?;
    let signature_text = std::str::from_utf8(&signature_text)
        .map_err(|_| "The package signature is not text.")?
        .trim();
    let signature = decode_base64(signature_text)
        .ok_or_else(|| "The package signature is malformed.".to_string())?;
    if !verify_release_signature(&raw, &signature) {
        let _ = fs::remove_dir_all(&root);
        return Err("The package signature is invalid. Download Veyla again.".into());
    }
    let manifest = parse_manifest(&raw, signature)?;
    let _ = fs::remove_dir_all(&root);
    Ok(manifest)
}

fn load_payload() -> Result<(Manifest, PathBuf, PathBuf), String> {
    let (zip_path, root) = read_embedded_zip()?;
    let file = File::open(&zip_path).map_err(|e| format!("Cannot open the package: {e}"))?;
    let mut archive =
        zip::ZipArchive::new(file).map_err(|e| format!("The package is damaged: {e}"))?;
    let raw = read_zip_member(&mut archive, MANIFEST_FILE)?;
    let signature_text = read_zip_member(&mut archive, SIGNATURE_FILE)?;
    let signature_text = std::str::from_utf8(&signature_text)
        .map_err(|_| "The package signature is not text.")?
        .trim();
    let signature = decode_base64(signature_text)
        .ok_or_else(|| "The package signature is malformed.".to_string())?;
    if !verify_release_signature(&raw, &signature) {
        return Err("The package signature is invalid. Download Veyla again.".into());
    }
    let manifest = parse_manifest(&raw, signature)?;
    Ok((manifest, zip_path, root))
}

fn extract_payload(
    manifest: &Manifest,
    zip_path: &Path,
    staging: &Path,
    progress: &ProgressFn<'_>,
) -> Result<(), String> {
    fs::create_dir_all(staging).map_err(|e| format!("Cannot create staging: {e}"))?;
    let file = File::open(zip_path).map_err(|e| format!("Cannot open package: {e}"))?;
    let mut archive =
        zip::ZipArchive::new(file).map_err(|e| format!("Package is damaged: {e}"))?;
    let expected: BTreeSet<String> = manifest.files.iter().map(|f| f.path.clone()).collect();
    let total: u64 = manifest.files.iter().map(|f| f.size).sum();
    let mut done = 0u64;
    let mut seen = BTreeSet::new();
    for index in 0..archive.len() {
        let mut entry = archive
            .by_index(index)
            .map_err(|e| format!("Cannot read package entry: {e}"))?;
        if entry.is_dir() {
            continue;
        }
        let name = entry.name().replace('\\', "/");
        if name == MANIFEST_FILE || name == SIGNATURE_FILE {
            continue;
        }
        if !expected.contains(&name) {
            return Err(format!("Package contains an unexpected file: {name}"));
        }
        if !seen.insert(name.clone()) {
            return Err(format!("Package contains {name} twice."));
        }
        let relative =
            safe_relative(&name).ok_or_else(|| format!("Unsafe package path: {name}"))?;
        let target = staging.join(&relative);
        if let Some(parent) = target.parent() {
            fs::create_dir_all(parent)
                .map_err(|e| format!("Cannot create {}: {e}", parent.display()))?;
        }
        let mut out =
            File::create(&target).map_err(|e| format!("Cannot write {}: {e}", target.display()))?;
        let mut hasher = Sha256::new();
        let mut buffer = vec![0u8; 1024 * 1024];
        let mut written = 0u64;
        loop {
            let read = entry
                .read(&mut buffer)
                .map_err(|e| format!("Cannot read {name}: {e}"))?;
            if read == 0 {
                break;
            }
            out.write_all(&buffer[..read])
                .map_err(|e| format!("Cannot write {name}: {e}"))?;
            hasher.update(&buffer[..read]);
            written += read as u64;
            done += read as u64;
            progress(
                Phase::Extracting,
                if total == 0 { 0.5 } else { 0.15 + 0.55 * done as f32 / total as f32 },
                &format!("Extracting {name}"),
            );
        }
        out.flush()
            .map_err(|e| format!("Cannot finish {name}: {e}"))?;
        if written != entry.size() {
            return Err(format!("Package entry {name} is truncated."));
        }
        let digest: [u8; 32] = hasher.finalize().into();
        let expected_file = manifest
            .files
            .iter()
            .find(|f| f.path == name)
            .ok_or_else(|| format!("Package manifest lost {name}."))?;
        if digest != expected_file.hash || written != expected_file.size {
            return Err(format!("Package file {name} failed verification."));
        }
    }
    for file in &manifest.files {
        if !seen.contains(&file.path) {
            return Err(format!("Package is missing {}.", file.path));
        }
    }
    progress(Phase::Verifying, 0.72, "Package verified");
    Ok(())
}

fn read_manifest_from_dir(dir: &Path) -> Result<Manifest, String> {
    let raw = fs::read(manifest_path(dir))
        .map_err(|_| "The installed manifest is missing.".to_string())?;
    let signature_text = fs::read_to_string(signature_path(dir))
        .map_err(|_| "The installed manifest signature is missing.".to_string())?;
    let signature = decode_base64(signature_text.trim())
        .ok_or_else(|| "The installed manifest signature is malformed.".to_string())?;
    if !verify_release_signature(&raw, &signature) {
        return Err("The installed manifest signature is invalid.".into());
    }
    parse_manifest(&raw, signature)
}

pub fn installed_manifest(dir: &Path) -> Option<Manifest> {
    read_manifest_from_dir(dir).ok()
}

pub fn read_state(dir: &Path) -> Option<InstallState> {
    let text = fs::read_to_string(state_path(dir)).ok()?;
    let mut state = InstallState::default();
    for line in text.lines() {
        let Some((key, value)) = line.split_once('=') else {
            continue;
        };
        match key {
            "version" => state.version = value.to_string(),
            "install_dir" => state.install_dir = PathBuf::from(value),
            "setup_sha256" => state.setup_sha256 = value.to_string(),
            "start_menu" => state.start_menu = value == "1",
            "desktop" => state.desktop = value == "1",
            "installed_at" => state.installed_at = value.parse().unwrap_or(0),
            _ => {}
        }
    }
    Some(state)
}

fn write_state(dir: &Path, state: &InstallState) -> Result<(), String> {
    let body = format!(
        "version={}\ninstall_dir={}\nsetup_sha256={}\nstart_menu={}\ndesktop={}\ninstalled_at={}\n",
        state.version,
        state.install_dir.to_string_lossy(),
        state.setup_sha256,
        if state.start_menu { 1 } else { 0 },
        if state.desktop { 1 } else { 0 },
        state.installed_at
    );
    fs::write(state_path(dir), body).map_err(|e| format!("Cannot write installation state: {e}"))
}

fn now_stamp() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

fn atomic_move(source: &Path, target: &Path) -> Result<(), String> {
    if let Some(parent) = target.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("Cannot create {}: {e}", parent.display()))?;
    }
    let source_w = wide(source);
    let target_w = wide(target);
    let ok = unsafe {
        MoveFileExW(
            source_w.as_ptr(),
            target_w.as_ptr(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH,
        )
    };
    if ok == 0 {
        return Err(format!(
            "Cannot replace {}: {}",
            target.display(),
            last_error()
        ));
    }
    Ok(())
}

fn copy_atomic(source: &Path, target: &Path) -> Result<(), String> {
    let temp = target.with_extension(format!(
        "{}.veyla-new",
        target
            .extension()
            .and_then(|e| e.to_str())
            .unwrap_or_default()
    ));
    let _ = fs::remove_file(&temp);
    fs::copy(source, &temp)
        .map_err(|e| format!("Cannot stage {}: {e}", target.display()))?;
    if let Err(error) = atomic_move(&temp, target) {
        let _ = fs::remove_file(&temp);
        return Err(error);
    }
    Ok(())
}

fn backup_file(backup: &Path, dir: &Path, relative: &Path) -> Result<(), String> {
    let source = dir.join(relative);
    if !source.exists() {
        return Ok(());
    }
    let target = backup.join(relative);
    if let Some(parent) = target.parent() {
        fs::create_dir_all(parent)
            .map_err(|e| format!("Cannot create backup folder: {e}"))?;
    }
    fs::copy(&source, &target)
        .map_err(|e| format!("Cannot back up {}: {e}", source.display()))?;
    Ok(())
}

fn restore_backup(backup: &Path, dir: &Path) -> Result<(), String> {
    let mut failed = Vec::new();
    for entry in walk_files(backup) {
        let relative = entry
            .strip_prefix(backup)
            .map_err(|_| "Backup path mismatch.".to_string())?;
        let target = dir.join(relative);
        if target.exists()
            && hash_file(&target).ok() == hash_file(&entry).ok()
        {
            continue;
        }
        if target.exists() {
            if let Ok(metadata) = fs::metadata(&target) {
                let mut permissions = metadata.permissions();
                permissions.set_readonly(false);
                let _ = fs::set_permissions(&target, permissions);
            }
        }
        if let Err(error) = copy_atomic(&entry, &target) {
            failed.push(format!("{}: {error}", relative.display()));
        }
    }
    if failed.is_empty() {
        Ok(())
    } else {
        Err(format!("Could not restore: {}", failed.join("; ")))
    }
}

fn walk_files(root: &Path) -> Vec<PathBuf> {
    let mut out = Vec::new();
    let mut stack = vec![root.to_path_buf()];
    while let Some(dir) = stack.pop() {
        let Ok(entries) = fs::read_dir(&dir) else {
            continue;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                stack.push(path);
            } else if path.is_file() {
                out.push(path);
            }
        }
    }
    out
}

fn remove_empty_dirs(root: &Path) {
    let mut dirs = Vec::new();
    let mut stack = vec![root.to_path_buf()];
    while let Some(dir) = stack.pop() {
        if dir != root {
            dirs.push(dir.clone());
        }
        if let Ok(entries) = fs::read_dir(&dir) {
            for entry in entries.flatten() {
                let path = entry.path();
                if path.is_dir() {
                    stack.push(path);
                }
            }
        }
    }
    dirs.sort_by_key(|p| std::cmp::Reverse(p.components().count()));
    for dir in dirs {
        let _ = fs::remove_dir(&dir);
    }
}

fn make_shortcut(link: &Path, target: &Path, working: &Path, icon: &Path) -> Result<(), String> {
    let script = std::env::temp_dir().join(format!(
        "veyla-shortcut-{}-{}.ps1",
        std::process::id(),
        now_stamp()
    ));
    let body = r#"param([string]$Target,[string]$Link,[string]$Working,[string]$Icon)
$shell = New-Object -ComObject WScript.Shell
$shortcut = $shell.CreateShortcut($Link)
$shortcut.TargetPath = $Target
$shortcut.WorkingDirectory = $Working
$shortcut.IconLocation = $Icon
$shortcut.Description = 'Veyla'
$shortcut.Save()
"#;
    fs::write(&script, body).map_err(|e| format!("Cannot prepare shortcut: {e}"))?;
    let status = Command::new("powershell.exe")
        .args([
            "-NoProfile",
            "-NonInteractive",
            "-ExecutionPolicy",
            "Bypass",
            "-File",
        ])
        .arg(&script)
        .arg("-Target")
        .arg(target)
        .arg("-Link")
        .arg(link)
        .arg("-Working")
        .arg(working)
        .arg("-Icon")
        .arg(icon)
        .creation_flags(CREATE_NO_WINDOW)
        .status();
    let _ = fs::remove_file(&script);
    match status {
        Ok(s) if s.success() => Ok(()),
        Ok(s) => Err(format!("Shortcut creation failed (exit {}).", s.code().unwrap_or(1))),
        Err(e) => Err(format!("Cannot create shortcut: {e}")),
    }
}

fn delete_shortcut(link: &Path, install_dir: &Path) {
    if !link.exists() {
        return;
    }
    let script = std::env::temp_dir().join(format!(
        "veyla-shortcut-del-{}-{}.ps1",
        std::process::id(),
        now_stamp()
    ));
    let body = r#"param([string]$Link,[string]$Install)
if (Test-Path -LiteralPath $Link) {
  try {
    $shell = New-Object -ComObject WScript.Shell
    $shortcut = $shell.CreateShortcut($Link)
    $target = [IO.Path]::GetFullPath($shortcut.TargetPath)
    $root = [IO.Path]::GetFullPath($Install)
    if ($target.StartsWith($root, [StringComparison]::OrdinalIgnoreCase)) {
      Remove-Item -LiteralPath $Link -Force
    }
  } catch {}
}
"#;
    if fs::write(&script, body).is_ok() {
        let _ = Command::new("powershell.exe")
            .args(["-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File"])
            .arg(&script)
            .arg("-Link")
            .arg(link)
            .arg("-Install")
            .arg(install_dir)
            .creation_flags(CREATE_NO_WINDOW)
            .status();
    }
    let _ = fs::remove_file(&script);
}

pub fn choose_folder(initial: &Path) -> Result<PathBuf, String> {
    let script = std::env::temp_dir().join(format!("veyla-folder-{}.ps1", std::process::id()));
    let body = r#"param([string]$Initial)
Add-Type -AssemblyName System.Windows.Forms
$dialog = New-Object System.Windows.Forms.FolderBrowserDialog
$dialog.Description = 'Choose the Veyla installation folder'
$dialog.ShowNewFolderButton = $true
if ($Initial -and (Test-Path -LiteralPath $Initial)) { $dialog.SelectedPath = $Initial }
if ($dialog.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) { [Console]::Out.Write($dialog.SelectedPath) }
"#;
    fs::write(&script, body).map_err(|e| format!("Cannot open the folder picker: {e}"))?;
    let output = Command::new("powershell.exe")
        .args(["-NoProfile", "-STA", "-ExecutionPolicy", "Bypass", "-File"])
        .arg(&script)
        .arg("-Initial")
        .arg(initial)
        .creation_flags(CREATE_NO_WINDOW)
        .output();
    let _ = fs::remove_file(&script);
    let output = output.map_err(|e| format!("Cannot open the folder picker: {e}"))?;
    let text = String::from_utf8_lossy(&output.stdout).trim().to_string();
    if text.is_empty() {
        Err("No folder selected.".into())
    } else {
        Ok(PathBuf::from(text))
    }
}

fn write_registry(install_dir: &Path, version: &str, state: &InstallState) -> Result<(), String> {
    let key = RegKey::predef(HKEY_CURRENT_USER)
        .create_subkey(r"Software\Microsoft\Windows\CurrentVersion\Uninstall\Veyla")
        .map_err(|e| format!("Cannot register Veyla: {e}"))?
        .0;
    let setup = setup_path(install_dir);
    let uninstall = format!(
        "\"{}\" --mode=uninstall --dir=\"{}\"",
        setup.display(),
        install_dir.display()
    );
    key.set_value("DisplayName", &"Veyla".to_string())
        .map_err(|e| format!("Cannot register Veyla: {e}"))?;
    key.set_value("DisplayVersion", &version.to_string())
        .map_err(|e| format!("Cannot register Veyla: {e}"))?;
    key.set_value("Publisher", &"Veyla".to_string())
        .map_err(|e| format!("Cannot register Veyla: {e}"))?;
    key.set_value("InstallLocation", &install_dir.to_string_lossy().to_string())
        .map_err(|e| format!("Cannot register Veyla: {e}"))?;
    key.set_value("DisplayIcon", &format!("{},0", app_path(install_dir).display()))
        .map_err(|e| format!("Cannot register Veyla: {e}"))?;
    key.set_value("UninstallString", &uninstall)
        .map_err(|e| format!("Cannot register Veyla: {e}"))?;
    key.set_value("QuietUninstallString", &uninstall)
        .map_err(|e| format!("Cannot register Veyla: {e}"))?;
    key.set_value("ModifyPath", &format!("{} --mode=repair --dir=\"{}\"", setup.display(), install_dir.display()))
        .map_err(|e| format!("Cannot register Veyla: {e}"))?;
    key.set_value("NoModify", &0u32)
        .map_err(|e| format!("Cannot register Veyla: {e}"))?;
    key.set_value("NoRepair", &0u32)
        .map_err(|e| format!("Cannot register Veyla: {e}"))?;
    key.set_value("EstimatedSize", &(state.installed_at.max(1) as u32))
        .ok();
    Ok(())
}

fn remove_registry() {
    let _ = RegKey::predef(HKEY_CURRENT_USER)
        .delete_subkey_all(r"Software\Microsoft\Windows\CurrentVersion\Uninstall\Veyla");
}

pub fn launch_app(dir: &Path) -> Result<(), String> {
    let app = app_path(dir);
    if !app.exists() {
        return Err("Veyla is not present after installation.".into());
    }
    Command::new(&app)
        .current_dir(dir)
        .spawn()
        .map(|_| ())
        .map_err(|e| format!("Cannot start Veyla: {e}"))
}

pub fn log_path() -> PathBuf {
    std::env::temp_dir().join("veyla-setup.log")
}

pub fn log(message: &str) {
    if let Ok(mut file) = fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(log_path())
    {
        let _ = writeln!(file, "[{}] {}", now_stamp(), message);
    }
}

pub fn apply_install(
    target: &Path,
    manifest: &Manifest,
    zip_path: &Path,
    staging: &Path,
    setup_source: &Path,
    opts: &Options,
    state: &mut InstallState,
    progress: &ProgressFn<'_>,
) -> Result<Outcome, String> {
    validate_install_path(target)?;
    writable(target)?;
    log(&format!("apply mode={:?} target={}", opts.mode, target.display()));
    let _lock = acquire_install_lock(target)?;
    if opts.wait_pid != 0 {
        progress(Phase::Preparing, 0.02, "Waiting for Veyla to close");
        wait_for_pid(opts.wait_pid, Duration::from_secs(30))?;
    }
    wait_for_veyla_exit(Duration::from_secs(25))?;
    fs::create_dir_all(target)
        .map_err(|e| format!("Cannot create {}: {e}", target.display()))?;

    let old_manifest = read_manifest_from_dir(target).ok();
    let old_version = old_manifest
        .as_ref()
        .map(|m| m.version.clone())
        .or_else(|| read_state(target).map(|s| s.version))
        .unwrap_or_default();
    if !old_version.is_empty() && version_is_newer(&old_version, &manifest.version) && !opts.allow_downgrade {
        return Err(format!(
            "This package is older ({}) than the installed version ({}). Downgrades are blocked.",
            manifest.version, old_version
        ));
    }
    if let Some(expected) = &opts.expected_version {
        if expected != &manifest.version {
            return Err(format!(
                "The downloaded package is version {}, not {}.",
                manifest.version, expected
            ));
        }
    }
    let total_bytes: u64 = manifest.files.iter().map(|f| f.size).sum();
    let setup_size = fs::metadata(setup_source).map(|m| m.len()).unwrap_or(0);
    let old_setup = if setup_path(target).exists() { setup_size } else { 0 };
    let required = total_bytes
        .saturating_add(setup_size)
        .saturating_add(old_setup)
        .saturating_add(MIN_FREE_MARGIN);
    if let Some(free) = free_space(target) {
        if free < required {
            return Err(format!(
                "Not enough free space in the destination (need about {} MB).",
                required / (1024 * 1024)
            ));
        }
    }
    progress(Phase::Extracting, 0.10, "Unpacking the verified package");
    extract_payload(manifest, zip_path, staging, progress)?;

    let backup = target
        .parent()
        .unwrap_or_else(|| Path::new("C:\\"))
        .join(format!(".veyla-backup-{}", std::process::id()));
    if backup.exists() {
        let _ = fs::remove_dir_all(&backup);
    }
    fs::create_dir_all(&backup).map_err(|e| format!("Cannot create rollback folder: {e}"))?;

    let new_paths: BTreeSet<String> = manifest.files.iter().map(|f| f.path.clone()).collect();
    let old_paths: BTreeSet<String> = old_manifest
        .as_ref()
        .map(|m| m.files.iter().map(|f| f.path.clone()).collect())
        .unwrap_or_default();
    let mut changed = Vec::new();
    for file in &manifest.files {
        let target_file = target.join(safe_relative(&file.path).ok_or("Unsafe path")?);
        let same = target_file.exists()
            && fs::metadata(&target_file)
                .map(|m| m.len() == file.size)
                .unwrap_or(false)
            && hash_file(&target_file).ok() == Some(file.hash);
        if !same {
            changed.push(file);
        }
    }
    let obsolete: Vec<String> = old_paths.difference(&new_paths).cloned().collect();
    if !changed.is_empty() || !obsolete.is_empty() {
        progress(Phase::BackingUp, 0.76, "Protecting the existing files");
        for file in &changed {
            backup_file(&backup, target, &safe_relative(&file.path).ok_or("Unsafe path")?)?;
        }
        for relative in &obsolete {
            backup_file(&backup, target, &safe_relative(relative).ok_or("Unsafe path")?)?;
        }
    }
    // Manifest and state are small; always keep them recoverable, even when
    // the file list itself did not change.
    for name in [MANIFEST_FILE, SIGNATURE_FILE, STATE_FILE] {
        backup_file(&backup, target, Path::new(name))?;
    }
    if setup_path(target).exists() {
        backup_file(&backup, target, Path::new(SETUP_EXE))?;
    }

    let mut created: Vec<PathBuf> = Vec::new();
    let result = (|| -> Result<(), String> {
        progress(Phase::Installing, 0.80, "Installing verified files");
        let mut written = 0usize;
        for file in &manifest.files {
            let relative = safe_relative(&file.path).ok_or("Unsafe path")?;
            let source = staging.join(&relative);
            let dest = target.join(&relative);
            let same = dest.exists()
                && fs::metadata(&dest)
                    .map(|m| m.len() == file.size)
                    .unwrap_or(false)
                && hash_file(&dest).ok() == Some(file.hash);
            if same {
                continue;
            }
            if !dest.exists() {
                created.push(dest.clone());
            }
            atomic_move(&source, &dest)?;
            written += 1;
        }
        let setup_target = setup_path(target);
        if !same_path(setup_source, &setup_target) {
            if !setup_target.exists() {
                created.push(setup_target.clone());
            }
            copy_atomic(setup_source, &setup_target)?;
        }
        let manifest_target = manifest_path(target);
        if !manifest_target.exists() {
            created.push(manifest_target.clone());
        }
        write_atomic_bytes(&manifest_target, &manifest.raw)?;
        let signature_target = signature_path(target);
        if !signature_target.exists() {
            created.push(signature_target.clone());
        }
        write_atomic_bytes(&signature_target, encode_base64(&manifest.signature).as_bytes())?;
        let state_target = state_path(target);
        if !state_target.exists() {
            created.push(state_target.clone());
        }
        state.version = manifest.version.clone();
        state.install_dir = target.to_path_buf();
        state.setup_sha256 = sha256_text(&setup_path(target)).unwrap_or_default();
        state.installed_at = now_stamp();
        write_state(target, state)?;
        progress(Phase::Verifying, 0.93, "Checking every installed file");
        for file in &manifest.files {
            let relative = safe_relative(&file.path).ok_or("Unsafe path")?;
            let dest = target.join(&relative);
            let actual = hash_file(&dest)
                .map_err(|e| format!("Verification failed for {}: {e}", file.path))?;
            if actual != file.hash {
                return Err(format!("Verification failed for {}.", file.path));
            }
        }
        for relative in &obsolete {
            let path = target.join(safe_relative(relative).ok_or("Unsafe path")?);
            let _ = fs::remove_file(path);
        }
        Ok(())
    })();

    if let Err(error) = result {
        progress(Phase::Finalizing, 0.95, "Restoring the previous installation");
        for path in created.iter().rev() {
            let _ = fs::remove_file(path);
        }
        let restore = restore_backup(&backup, target);
        let _ = fs::remove_dir_all(staging);
        let failure = target.join("update-failed.txt");
        let restore_text = restore.err().unwrap_or_else(|| "ok".into());
        let _ = fs::write(
            &failure,
            format!("Veyla could not be updated: {error}\nRollback: {restore_text}\n"),
        );
        log(&format!("FAILED: {error}; rollback: {restore_text}"));
        return Err(format!("{error} The previous installation was restored."));
    }

    let _ = fs::remove_dir_all(&backup);
    let _ = remove_empty_dirs(staging);
    log(&format!("success mode={:?} version={} target={}", opts.mode, manifest.version, target.display()));
    Ok(Outcome {
        mode: opts.mode,
        version: manifest.version.clone(),
        install_dir: target.to_path_buf(),
        files_written: changed.len(),
        files_removed: obsolete.len(),
        warning: None,
    })
}

pub fn install_or_update(
    opts: &Options,
    target: &Path,
    start_menu: bool,
    desktop: bool,
    launch: bool,
    progress: &ProgressFn<'_>,
) -> Result<Outcome, String> {
    progress(Phase::Preparing, 0.01, "Reading the signed package");
    let (manifest, zip_path, payload_root) = load_payload()?;
    let staging = target
        .parent()
        .unwrap_or_else(|| Path::new("C:\\"))
        .join(format!(".veyla-stage-{}", std::process::id()));
    let _ = fs::remove_dir_all(&staging);
    let mut state = read_state(target).unwrap_or_default();
    state.start_menu = start_menu;
    state.desktop = desktop;
    let result = apply_install(
        target,
        &manifest,
        &zip_path,
        &staging,
        &current_exe().map_err(|e| format!("Cannot locate the installer: {e}"))?,
        opts,
        &mut state,
        progress,
    );
    let _ = fs::remove_dir_all(&payload_root);
    let _ = fs::remove_dir_all(&staging);
    let outcome = result?;
    progress(Phase::Finalizing, 0.97, "Creating shortcuts");
    let app = app_path(target);
    let icon = target.join("app.ico");
    let mut warnings = Vec::new();
    if state.start_menu {
        if let Some(link) = start_menu_shortcut() {
            if let Err(error) = make_shortcut(&link, &app, target, &icon) {
                warnings.push(error);
            }
        }
    } else if let Some(link) = start_menu_shortcut() {
        delete_shortcut(&link, target);
    }
    if state.desktop {
        if let Some(link) = desktop_shortcut() {
            if let Err(error) = make_shortcut(&link, &app, target, &icon) {
                warnings.push(error);
            }
        }
    } else if let Some(link) = desktop_shortcut() {
        delete_shortcut(&link, target);
    }
    if let Err(error) = write_registry(target, &outcome.version, &state) {
        warnings.push(error);
    }
    if opts.components_manifest.is_some()
        || opts.components_url.is_some()
        || opts.install_ai_runtime
    {
        let explicit = opts.components_manifest.is_some() || opts.components_url.is_some();
        match crate::dependencies::ensure_from_options(opts, target, progress) {
            Ok(Some(report)) => warnings.push(report),
            Ok(None) => {}
            Err(error) if !explicit => {
                crate::core::log(&format!(
                    "optional dependency provisioning skipped: {error}"
                ));
                warnings.push(format!("AI runtime provisioning skipped: {error}"));
            }
            Err(error) => return Err(error),
        }
    }
    progress(Phase::Done, 1.0, "Veyla is ready");
    if launch && !opts.no_launch {
        let _ = launch_app(target);
    }
    Ok(Outcome {
        warning: (!warnings.is_empty()).then(|| warnings.join(" ")),
        ..outcome
    })
}

pub fn repair(
    opts: &Options,
    target: &Path,
    progress: &ProgressFn<'_>,
) -> Result<Outcome, String> {
    let state = read_state(target).unwrap_or_default();
    if !app_path(target).exists() && !manifest_path(target).exists() {
        return Err("No Veyla installation was found in that folder.".into());
    }
    install_or_update(
        &Options {
            mode: Mode::Repair,
            ..opts.clone()
        },
        target,
        state.start_menu,
        state.desktop,
        false,
        progress,
    )
}

pub fn uninstall(
    opts: &Options,
    target: &Path,
    remove_user_data: bool,
    progress: &ProgressFn<'_>,
) -> Result<Outcome, String> {
    log(&format!("uninstall target={}", target.display()));
    let _lock = match acquire_install_lock(target) {
        Ok(lock) => lock,
        Err(error) => {
            log(&format!("uninstall lock failed: {error}"));
            return Err(error);
        }
    };
    log("uninstall lock acquired");
    if let Err(error) = wait_for_veyla_exit(Duration::from_secs(20)) {
        log(&format!("uninstall wait failed: {error}"));
        return Err(error);
    }
    log("uninstall processes stopped; reading manifest");
    let manifest = match read_manifest_from_dir(target) {
        Ok(manifest) => manifest,
        Err(error) => {
            let message = format!("{error} Run Repair before uninstalling.");
            log(&format!("uninstall manifest failed: {message}"));
            return Err(message);
        }
    };
    let state = read_state(target).unwrap_or_default();
    let mut removed = 0usize;
    progress(Phase::Removing, 0.1, "Removing installed files");
    for file in &manifest.files {
        let relative = safe_relative(&file.path).ok_or("Unsafe path in manifest")?;
        let path = target.join(relative);
        if path.exists() {
            if let Ok(metadata) = fs::metadata(&path) {
                let mut permissions = metadata.permissions();
                permissions.set_readonly(false);
                let _ = fs::set_permissions(&path, permissions);
            }
            if let Err(error) = fs::remove_file(&path) {
                log(&format!("uninstall remove failed for {}: {error}", path.display()));
                return Err(format!("Cannot remove {}: {error}", path.display()));
            }
            removed += 1;
        }
    }
    for name in [SETUP_EXE, MANIFEST_FILE, SIGNATURE_FILE, STATE_FILE, "update-failed.txt"] {
        let path = target.join(name);
        if path.exists() {
            if let Ok(metadata) = fs::metadata(&path) {
                let mut permissions = metadata.permissions();
                permissions.set_readonly(false);
                let _ = fs::set_permissions(&path, permissions);
            }
            let _ = fs::remove_file(path);
            removed += 1;
        }
    }
    if let Some(link) = start_menu_shortcut() {
        delete_shortcut(&link, target);
    }
    if let Some(link) = desktop_shortcut() {
        delete_shortcut(&link, target);
    }
    remove_registry();
    remove_empty_dirs(target);
    log("uninstall files removed; cleaning shortcuts and registry");
    if remove_user_data {
        if let Ok(appdata) = std::env::var("APPDATA") {
            let data = PathBuf::from(appdata).join("BetterRemotePlayNext");
            if data.exists() {
                fs::remove_dir_all(&data)
                    .map_err(|e| format!("Veyla was removed, but settings could not be deleted: {e}"))?;
            }
        }
    }
    progress(Phase::Done, 1.0, "Veyla has been removed");
    Ok(Outcome {
        mode: Mode::Uninstall,
        version: state.version,
        install_dir: target.to_path_buf(),
        files_written: 0,
        files_removed: removed,
        warning: None,
    })
}

pub fn run_headless(opts: &Options, target: &Path, start_menu: bool, desktop: bool) -> Result<Outcome, String> {
    if !opts.yes {
        return Err("Headless install requires --yes.".into());
    }
    let progress = |_: Phase, _: f32, _: &str| {};
    match opts.mode {
        Mode::Install | Mode::Update => install_or_update(opts, target, start_menu, desktop, !opts.no_launch, &progress),
        Mode::Repair => repair(opts, target, &progress),
        Mode::Uninstall => uninstall(opts, target, false, &progress),
        Mode::Maintenance => Err("Maintenance mode has no headless action.".into()),
        Mode::Dependencies => {
            let report = crate::dependencies::ensure_from_options(opts, target, &progress)?
                .ok_or("No dependency manifest was supplied.")?;
            let version = fs::read_to_string(target.join("version.txt"))
                .unwrap_or_default()
                .trim()
                .to_string();
            Ok(Outcome {
                mode: Mode::Dependencies,
                version,
                install_dir: target.to_path_buf(),
                files_written: 0,
                files_removed: 0,
                warning: (!report.is_empty()).then_some(report),
            })
        }
    }
}

pub fn schedule_self_delete() {
    let Ok(exe) = current_exe() else {
        return;
    };
    let cmd = format!(
        "ping -n 2 127.0.0.1 >nul & del /f /q \"{}\"",
        exe.display()
    );
    let _ = Command::new("cmd.exe")
        .args(["/C", &cmd])
        .creation_flags(CREATE_NO_WINDOW)
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn();
}

