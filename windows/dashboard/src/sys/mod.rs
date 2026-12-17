//! What the dashboard reads from the system.  Windows reads the real values (windows.rs);
//! elsewhere fixed sample values stand in, so the UI can be worked on from any machine (demo.rs).

#[cfg(windows)]
mod windows;
#[cfg(windows)]
pub use self::windows::*;

#[cfg(not(windows))]
mod demo;
#[cfg(not(windows))]
pub use self::demo::*;

/// Firmware and Windows, read once at start.
#[derive(Clone, Debug, Default)]
pub struct SystemInfo {
    /// SMBIOS BIOS version: the 42EDK II firmware version string
    pub firmware: String,
    /// SMBIOS system product and board, e.g. "PlayStation 4 Slim" / "SAE (Belize)"
    pub product: String,
    pub board: String,
    /// "Windows 11 Pro 24H2 (26100.1234)"
    pub windows: String,
    /// EditionID, e.g. "Professional", "Enterprise"
    pub edition: String,
    /// CurrentBuild: 19045 (Windows 10 22H2), 22000 and up (Windows 11), 26100 (24H2)
    pub build: u32,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[cfg_attr(not(windows), allow(dead_code))]
pub enum Tri {
    On,
    Off,
    Unknown,
}

/// Code integrity and platform security.
#[derive(Clone, Debug)]
pub struct Security {
    pub secure_boot: Tri,
    pub test_signing: Tri,
    /// Custom kernel signers product policy (the CKS release needs it)
    pub cks: Tri,
    /// Memory integrity (HVCI)
    pub hvci: Tri,
    /// "TPM 2.0" or empty when there is none
    pub tpm: String,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DriverState {
    Running,
    Stopped,
    NotInstalled,
}

#[derive(Clone, Debug)]
pub struct Driver {
    /// Service name: ps4gbe, ps4sdio, ...
    pub service: &'static str,
    /// What it drives, for people
    pub label: &'static str,
    pub state: DriverState,
    /// From the driver package (DriverVersion in its class key); empty when unknown
    pub version: String,
    pub date: String,
}

/// The PS4 drivers, in the order the dashboard lists them.
pub const DRIVERS: &[(&str, &str)] = &[
    ("ps4gpu", "Graphics"),
    ("ps4gbe", "Wired Ethernet"),
    ("ps4sdio", "SD host and Bluetooth"),
    ("ps4wlan", "Wi-Fi (Windows 11)"),
    ("ps4wdi", "Wi-Fi (Windows 10)"),
];

/// Whether a driver is for this Windows: the Wi-Fi driver differs between Windows 10 and 11.
pub fn applies(service: &str, build: u32) -> bool {
    match service {
        "ps4wlan" => build >= 22000,
        "ps4wdi" => build < 22000,
        _ => true,
    }
}

/// Where the dashboard keeps its own files (downloads, the elevated script): %LOCALAPPDATA%\42EDK2.
pub fn local_dir() -> std::path::PathBuf {
    let base = std::env::var_os("LOCALAPPDATA").map(std::path::PathBuf::from).unwrap_or_else(std::env::temp_dir);
    base.join("42EDK2")
}

/// Where the elevated side keeps the results and logs: %ProgramData%\42EDK2.
pub fn program_data() -> std::path::PathBuf {
    std::env::var_os("ProgramData").map(std::path::PathBuf::from).unwrap_or_else(|| r"C:\ProgramData".into()).join("42EDK2")
}

/// Readings that change: polled every couple of seconds.
#[derive(Clone, Copy, Debug, Default)]
pub struct Sensors {
    /// APU temperature in °C, from the GPU driver's performance data (the firmware's fan loop
    /// reads it); None without ps4gpu or before the first reading
    pub temperature: Option<f32>,
    pub fan_rpm: Option<u32>,
}

/// The elevated side writes these into program_data(): `restart-pending` (seconds since 1970 when a change that
/// needs a restart was made) and `policy-installed` (the signing policy was put on the EFI system partition).
pub fn restart_pending() -> bool {
    std::fs::read_to_string(program_data().join("restart-pending"))
        .ok()
        .and_then(|t| t.trim().trim_start_matches('\u{feff}').parse::<u64>().ok())
        .is_some_and(|t| t > boot_time())
}

pub fn policy_installed() -> bool {
    program_data().join("policy-installed").is_file()
}
