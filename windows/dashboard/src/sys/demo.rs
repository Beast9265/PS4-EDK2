//! Sample values for running the UI away from a PS4 (macOS, Linux).

use super::*;
use std::time::{SystemTime, UNIX_EPOCH};

pub fn system_info() -> SystemInfo {
    SystemInfo {
        firmware: "42EDK II (demo)".into(),
        product: "PlayStation 4 Slim".into(),
        board: "SAE (Belize)".into(),
        windows: if win10() { "Windows 10 Pro 22H2 (19045.0)".into() } else { "Windows 11 Pro 24H2 (26100.0)".into() },
        edition: "Professional".into(),
        build: if win10() { 19045 } else { 26100 },
    }
}

/// PS4_DEMO_WIN10=1: a Windows 10 console whose CKS is not on yet
fn win10() -> bool {
    std::env::var_os("PS4_DEMO_WIN10").is_some()
}

pub fn security() -> Security {
    let cks = if win10() { Tri::Off } else { Tri::On };
    Security { secure_boot: Tri::On, test_signing: Tri::Off, cks, hvci: Tri::Off, tpm: "TPM 2.0".into() }
}

pub fn drivers() -> Vec<Driver> {
    DRIVERS
        .iter()
        .enumerate()
        .map(|(i, &(service, label))| Driver {
            service,
            label,
            state: match i {
                3 => DriverState::Stopped,
                4 => DriverState::NotInstalled,
                _ => DriverState::Running,
            },
            version: if i == 4 { String::new() } else { "1.0.0.0".into() },
            date: if i == 4 { String::new() } else { "12/14/2026".into() },
        })
        .collect()
}

pub fn sensors() -> Sensors {
    let t = SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs_f32()).unwrap_or(0.0);
    Sensors { temperature: Some(58.0 + 6.0 * (t / 20.0).sin()), fan_rpm: None }
}

pub fn open_url(url: &str) {
    let opener = if cfg!(target_os = "macos") { "open" } else { "xdg-open" };
    let _ = std::process::Command::new(opener).arg(url).spawn();
}

pub fn apply_title_bar(_window: &slint::Window, _dark: bool) {}

/// No elevation away from Windows.
pub fn run_elevated(_params: &str) -> Result<u32, String> {
    Err("installing needs Windows".into())
}

pub fn pick_package(_window: &slint::Window, _folder: bool) -> Option<std::path::PathBuf> {
    None
}

pub fn restart() {}

pub fn dark_mode() -> bool {
    false
}

pub fn setup_armed() -> bool {
    false
}

pub fn keeper() -> DriverState {
    if win10() { DriverState::NotInstalled } else { DriverState::Running }
}

pub fn boot_time() -> u64 {
    0
}

pub fn reopen_after_restart() {}
