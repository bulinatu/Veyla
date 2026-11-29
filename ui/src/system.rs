//! System-level streaming optimizations.
//!
//! Veyla's own settings cannot fix a machine that parks cores, puts the PCIe
//! link or the Wi-Fi radio into a power-saving state, or lets a background
//! process be throttled. Those are Windows power-policy values, and on a
//! default Balanced plan they are exactly what turns a clean 400 Mbps Wi-Fi
//! link into 50-300 ms stalls.
//!
//! This module changes only three AC power settings:
//!   * minimum processor state -> 100 %
//!   * PCI Express link state power management -> off
//!   * wireless adapter power saving -> maximum performance
//!
//! It never touches display timeout, sleep, battery, or DC values. The previous
//! values are written to `%APPDATA%\BetterRemotePlayNext\system-optimizer.json`
//! before anything changes. A clean disconnect or app exit restores them; after
//! a crash, BSOD, power loss or Task Manager kill the next launch restores them
//! automatically, and Settings > Revert can always do it by hand.

use std::ffi::c_void;
use std::fs;
use std::path::PathBuf;

use serde::{Deserialize, Serialize};

use crate::model::config_dir;

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Guid {
    data1: u32,
    data2: u16,
    data3: u16,
    data4: [u8; 8],
}

const SUB_PROCESSOR: Guid = Guid {
    data1: 0x5453_3251,
    data2: 0x82be,
    data3: 0x4824,
    data4: [0x96, 0xc1, 0x47, 0xb6, 0x0b, 0x74, 0x0d, 0x00],
};
const PROCTHROTTLEMIN: Guid = Guid {
    data1: 0x893d_ee8e,
    data2: 0x2bef,
    data3: 0x41e0,
    data4: [0x89, 0xc6, 0xb5, 0x5d, 0x09, 0x29, 0x96, 0x4c],
};
const SUB_PCIEXPRESS: Guid = Guid {
    data1: 0x501a_4d13,
    data2: 0x42af,
    data3: 0x4429,
    data4: [0x9f, 0xd1, 0xa8, 0x21, 0x8c, 0x26, 0x8e, 0x20],
};
const ASPM: Guid = Guid {
    data1: 0xee12_f906,
    data2: 0xd277,
    data3: 0x404b,
    data4: [0xb6, 0xda, 0xe5, 0xfa, 0x1a, 0x57, 0x6d, 0xf5],
};
const SUB_WIFI: Guid = Guid {
    data1: 0x19cb_b8fa,
    data2: 0x5279,
    data3: 0x450e,
    data4: [0x9f, 0xac, 0x8a, 0x3d, 0x5f, 0xed, 0xd0, 0xc1],
};
const WIFI_POWER: Guid = Guid {
    data1: 0x12bb_ebe6,
    data2: 0x58d6,
    data3: 0x4636,
    data4: [0x95, 0xbb, 0x32, 0x17, 0xef, 0x86, 0x7c, 0x1a],
};

#[link(name = "powrprof")]
extern "system" {
    fn PowerGetActiveScheme(user_root: *mut c_void, active: *mut *mut Guid) -> u32;
    fn PowerReadACValueIndex(
        user_root: *mut c_void,
        scheme: *const Guid,
        subgroup: *const Guid,
        setting: *const Guid,
        value: *mut u32,
    ) -> u32;
    fn PowerWriteACValueIndex(
        user_root: *mut c_void,
        scheme: *const Guid,
        subgroup: *const Guid,
        setting: *const Guid,
        value: u32,
    ) -> u32;
    fn PowerSetActiveScheme(user_root: *mut c_void, scheme: *const Guid) -> u32;
}

#[link(name = "kernel32")]
extern "system" {
    fn LocalFree(mem: *mut c_void) -> *mut c_void;
}

#[link(name = "advapi32")]
extern "system" {
    fn RegGetValueW(
        hkey: isize,
        subkey: *const u16,
        value: *const u16,
        flags: u32,
        kind: *mut u32,
        data: *mut c_void,
        size: *mut u32,
    ) -> i32;
}

const HKEY_CURRENT_USER: isize = 0x8000_0001u32 as isize;
const HKEY_LOCAL_MACHINE: isize = 0x8000_0002u32 as isize;
const RRF_RT_REG_DWORD: u32 = 0x10;

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

/// Read a REG_DWORD without spawning reg.exe/regedit. These are informational
/// only: they are reported in Settings but never treated as a reason to change
/// the machine by themselves.
fn read_dword(hkey: isize, subkey: &str, value: &str) -> Option<u32> {
    let sub = wide(subkey);
    let name = wide(value);
    let mut data = 0u32;
    let mut size = std::mem::size_of::<u32>() as u32;
    let result = unsafe {
        RegGetValueW(
            hkey,
            sub.as_ptr(),
            name.as_ptr(),
            RRF_RT_REG_DWORD,
            std::ptr::null_mut(),
            &mut data as *mut u32 as *mut c_void,
            &mut size,
        )
    };
    (result == 0).then_some(data)
}

const ERROR_SUCCESS: u32 = 0;

fn active_scheme() -> Result<Guid, String> {
    let mut scheme: *mut Guid = std::ptr::null_mut();
    let result = unsafe { PowerGetActiveScheme(std::ptr::null_mut(), &mut scheme) };
    if result != ERROR_SUCCESS || scheme.is_null() {
        return Err(format!("PowerGetActiveScheme failed ({result})"));
    }
    let copy = unsafe { *scheme };
    unsafe {
        LocalFree(scheme.cast());
    }
    Ok(copy)
}

fn read_ac(scheme: &Guid, subgroup: &Guid, setting: &Guid) -> Result<u32, String> {
    let mut value = 0u32;
    let result = unsafe {
        PowerReadACValueIndex(
            std::ptr::null_mut(),
            scheme,
            subgroup,
            setting,
            &mut value,
        )
    };
    if result != ERROR_SUCCESS {
        return Err(format!("PowerReadACValueIndex failed ({result})"));
    }
    Ok(value)
}

fn write_ac(
    scheme: &Guid,
    subgroup: &Guid,
    setting: &Guid,
    value: u32,
) -> Result<(), String> {
    let result = unsafe {
        PowerWriteACValueIndex(
            std::ptr::null_mut(),
            scheme,
            subgroup,
            setting,
            value,
        )
    };
    if result != ERROR_SUCCESS {
        return Err(format!("PowerWriteACValueIndex failed ({result})"));
    }
    Ok(())
}

fn apply(scheme: &Guid) -> Result<(), String> {
    let result = unsafe { PowerSetActiveScheme(std::ptr::null_mut(), scheme) };
    if result != ERROR_SUCCESS {
        return Err(format!("PowerSetActiveScheme failed ({result})"));
    }
    Ok(())
}

#[derive(Clone, Debug, Default)]
pub struct Health {
    pub accessible: bool,
    pub min_cpu: Option<u32>,
    pub aspm: Option<u32>,
    pub wifi_power: Option<u32>,
    /// Informational only. Game DVR can add capture overhead, but enabling it
    /// is not by itself proof of a bottleneck; do not raise the Home banner for
    /// it.
    pub game_dvr: Option<u32>,
    /// Informational only: Windows hardware-accelerated GPU scheduling.
    pub hags: Option<u32>,
    pub optimized: bool,
    pub issues: Vec<String>,
}

#[derive(Serialize, Deserialize, Clone, Debug, Default)]
struct Backup {
    schema: u32,
    active: bool,
    /// Power scheme that owned these values. If the user switches plans while
    /// optimized, Revert restores the original plan without activating it.
    #[serde(default)]
    scheme: Option<[u64; 3]>,
    /// Values before Optimize. `None` means the setting is not exposed on this
    /// machine and was never touched.
    min_cpu: Option<u32>,
    aspm: Option<u32>,
    wifi_power: Option<u32>,
}

fn guid_key(guid: &Guid) -> [u64; 3] {
    [
        guid.data1 as u64,
        ((guid.data2 as u64) << 16) | guid.data3 as u64,
        u64::from_le_bytes(guid.data4),
    ]
}

fn guid_from_key(key: [u64; 3]) -> Guid {
    Guid {
        data1: key[0] as u32,
        data2: (key[1] >> 16) as u16,
        data3: key[1] as u16,
        data4: key[2].to_le_bytes(),
    }
}

fn backup_path() -> PathBuf {
    config_dir().join("system-optimizer.json")
}

fn parse_backup(text: &str) -> Option<Backup> {
    serde_json::from_str(text).ok()
}

fn load_backup() -> Option<Backup> {
    let text = fs::read_to_string(backup_path()).ok()?;
    parse_backup(&text)
}

fn save_backup(backup: &Backup) -> Result<(), String> {
    let text = serde_json::to_string_pretty(backup).map_err(|e| e.to_string())?;
    fs::write(backup_path(), text).map_err(|e| e.to_string())
}

/// Reads the three AC values. Missing values are reported but do not make the
/// whole check fail; some desktops hide PCIe or wireless settings.
pub fn check() -> Health {
    let mut health = Health::default();
    let scheme = match active_scheme() {
        Ok(scheme) => scheme,
        Err(error) => {
            health.issues.push(error);
            return health;
        }
    };
    health.accessible = true;
    health.min_cpu = read_ac(&scheme, &SUB_PROCESSOR, &PROCTHROTTLEMIN).ok();
    health.aspm = read_ac(&scheme, &SUB_PCIEXPRESS, &ASPM).ok();
    health.wifi_power = read_ac(&scheme, &SUB_WIFI, &WIFI_POWER).ok();
    health.game_dvr = read_dword(
        HKEY_CURRENT_USER,
        r"System\GameConfigStore",
        "GameDVR_Enabled",
    );
    health.hags = read_dword(
        HKEY_LOCAL_MACHINE,
        r"SYSTEM\CurrentControlSet\Control\GraphicsDrivers",
        "HwSchMode",
    );

    if let Some(value) = health.min_cpu {
        if value < 100 {
            health
                .issues
                .push(format!("Minimum processor state is {value}% (should be 100%)"));
        }
    }
    if let Some(value) = health.aspm {
        if value != 0 {
            health
                .issues
                .push("PCIe link power management is enabled".to_string());
        }
    }
    if let Some(value) = health.wifi_power {
        if value != 0 {
            health
                .issues
                .push("Wi-Fi power saving is enabled".to_string());
        }
    }
    if health.min_cpu.is_none() && health.aspm.is_none() && health.wifi_power.is_none() {
        health
            .issues
            .push("Windows did not expose the streaming power settings".to_string());
        health.accessible = false;
    }
    health.optimized = health.accessible && health.issues.is_empty();
    health
}

/// Applies the three safe AC settings. If a backup is already active this is a
/// no-op: overwriting it would capture the optimized values and make Revert a
/// lie. Returns the health after the change.
pub fn optimize() -> Result<Health, String> {
    if let Some(existing) = load_backup() {
        if existing.active {
            return Ok(check());
        }
    }
    // Nothing to change on a machine that is already configured correctly.
    // Do not create a backup (and a misleading "active" state) merely because
    // the user clicked Optimize or auto mode started.
    let current = check();
    if current.optimized {
        return Ok(current);
    }
    let scheme = active_scheme()?;
    let backup = Backup {
        schema: 1,
        active: true,
        scheme: Some(guid_key(&scheme)),
        min_cpu: read_ac(&scheme, &SUB_PROCESSOR, &PROCTHROTTLEMIN).ok(),
        aspm: read_ac(&scheme, &SUB_PCIEXPRESS, &ASPM).ok(),
        wifi_power: read_ac(&scheme, &SUB_WIFI, &WIFI_POWER).ok(),
    };
    if backup.min_cpu.is_none() && backup.aspm.is_none() && backup.wifi_power.is_none() {
        return Err("No supported power settings were found".to_string());
    }
    // Persist the originals before the first write so a crash half-way through
    // still leaves a Revert path.
    save_backup(&backup)?;

    let mut failure = None;
    if backup.min_cpu.is_some() {
        if let Err(error) = write_ac(&scheme, &SUB_PROCESSOR, &PROCTHROTTLEMIN, 100) {
            failure = Some(error);
        }
    }
    if failure.is_none() && backup.aspm.is_some() {
        if let Err(error) = write_ac(&scheme, &SUB_PCIEXPRESS, &ASPM, 0) {
            failure = Some(error);
        }
    }
    if failure.is_none() && backup.wifi_power.is_some() {
        if let Err(error) = write_ac(&scheme, &SUB_WIFI, &WIFI_POWER, 0) {
            failure = Some(error);
        }
    }
    if failure.is_none() {
        if let Err(error) = apply(&scheme) {
            failure = Some(error);
        }
    }
    if let Some(error) = failure {
        let _ = revert();
        return Err(error);
    }

    let health = check();
    if !health.optimized {
        let _ = revert();
        return Err(format!(
            "Windows kept the old values: {}",
            health.issues.join("; ")
        ));
    }
    Ok(health)
}

/// Restores the values captured by `optimize`. Safe to call when no backup is
/// active: it simply returns the current health.
pub fn revert() -> Result<Health, String> {
    let Some(mut backup) = load_backup() else {
        return Ok(check());
    };
    if !backup.active {
        return Ok(check());
    }
    let current = active_scheme()?;
    let scheme = backup
        .scheme
        .map(guid_from_key)
        .unwrap_or(current);
    let mut failure = None;
    if let Some(value) = backup.min_cpu {
        if let Err(error) = write_ac(&scheme, &SUB_PROCESSOR, &PROCTHROTTLEMIN, value) {
            failure = Some(error);
        }
    }
    if failure.is_none() {
        if let Some(value) = backup.aspm {
            if let Err(error) = write_ac(&scheme, &SUB_PCIEXPRESS, &ASPM, value) {
                failure = Some(error);
            }
        }
    }
    if failure.is_none() {
        if let Some(value) = backup.wifi_power {
            if let Err(error) = write_ac(&scheme, &SUB_WIFI, &WIFI_POWER, value) {
                failure = Some(error);
            }
        }
    }
    if failure.is_none() && scheme == current {
        if let Err(error) = apply(&scheme) {
            failure = Some(error);
        }
    }
    if let Some(error) = failure {
        return Err(error);
    }
    backup.active = false;
    let _ = save_backup(&backup);
    Ok(check())
}

pub fn is_active() -> bool {
    load_backup().map(|backup| backup.active).unwrap_or(false)
}

/// Called once at process start. If the previous run was killed while the
/// optimizer was active, restore the machine before the user does anything
/// else. Returns true when a stale backup was reverted.
pub fn recover_previous() -> bool {
    if !is_active() {
        return false;
    }
    match revert() {
        Ok(_) => {
            crate::model::log_line("system optimizer: restored settings from a previous run");
            true
        }
        Err(error) => {
            crate::model::log_line(&format!("system optimizer: recovery failed: {error}"));
            false
        }
    }
}

/// Best-effort revert for process teardown. Errors are logged, not surfaced.
pub fn revert_if_active() {
    if !is_active() {
        return;
    }
    if let Err(error) = revert() {
        crate::model::log_line(&format!("system optimizer: revert failed: {error}"));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Mutex;

    // These tests touch the real power scheme and one shared backup file.
    // Cargo runs tests in parallel, so serialize them.
    static TEST_LOCK: Mutex<()> = Mutex::new(());

    #[test]
    fn power_settings_are_readable() {
        let _guard = TEST_LOCK.lock().unwrap();
        let health = check();
        assert!(health.accessible, "issues: {:?}", health.issues);
        assert!(health.min_cpu.is_some() || health.aspm.is_some() || health.wifi_power.is_some());
    }

    #[test]
    fn optimize_and_revert_preserve_values() {
        let _guard = TEST_LOCK.lock().unwrap();
        let before = check();
        if !before.accessible {
            return;
        }
        // Do not overwrite an existing user backup in a test run.
        if is_active() {
            return;
        }
        if optimize().is_err() {
            return;
        }
        let during = check();
        assert!(during.optimized, "issues: {:?}", during.issues);
        let _ = revert();
        let after = check();
        assert_eq!(before.min_cpu, after.min_cpu);
        assert_eq!(before.aspm, after.aspm);
        assert_eq!(before.wifi_power, after.wifi_power);
        assert!(!is_active());
    }

    #[test]
    fn guid_key_roundtrips() {
        let key = guid_key(&SUB_WIFI);
        assert_eq!(guid_from_key(key), SUB_WIFI);
    }

    #[test]
    fn backup_json_roundtrips() {
        let backup = Backup {
            schema: 1,
            active: true,
            scheme: Some(guid_key(&SUB_PROCESSOR)),
            min_cpu: Some(5),
            aspm: Some(2),
            wifi_power: Some(3),
        };
        let text = serde_json::to_string(&backup).unwrap();
        let parsed = parse_backup(&text).expect("valid backup");
        assert!(parsed.active);
        assert_eq!(parsed.min_cpu, Some(5));
        assert_eq!(parsed.scheme, backup.scheme);
    }

    #[test]
    fn corrupt_backup_is_ignored() {
        assert!(parse_backup("{not json").is_none());
        assert!(parse_backup("").is_none());
    }

    #[test]
    fn recover_without_active_backup_is_noop() {
        let _guard = TEST_LOCK.lock().unwrap();
        if is_active() {
            return;
        }
        assert!(!recover_previous());
        assert!(revert().is_ok());
    }

    #[test]
    fn forced_termination_recovery_path() {
        let _guard = TEST_LOCK.lock().unwrap();
        if !check().accessible || is_active() {
            return;
        }
        let scheme = active_scheme().expect("active scheme");
        let synthetic = Backup {
            schema: 1,
            active: true,
            scheme: Some(guid_key(&scheme)),
            min_cpu: read_ac(&scheme, &SUB_PROCESSOR, &PROCTHROTTLEMIN).ok(),
            aspm: read_ac(&scheme, &SUB_PCIEXPRESS, &ASPM).ok(),
            wifi_power: read_ac(&scheme, &SUB_WIFI, &WIFI_POWER).ok(),
        };
        save_backup(&synthetic).expect("write synthetic backup");
        assert!(recover_previous());
        assert!(!is_active());
    }
}
