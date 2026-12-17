//! The real readings on Windows, which work without administrator rights, and the few things that change the
//! system: run_elevated (Windows asks for administrator rights first) and restart.

use super::*;
use ::windows::Win32::Foundation::{CloseHandle, ERROR_CANCELLED, ERROR_SUCCESS, HWND};
use ::windows::Win32::Graphics::Dwm::{DWMWA_USE_IMMERSIVE_DARK_MODE, DwmSetWindowAttribute};
use ::windows::Win32::System::Com::{CLSCTX_INPROC_SERVER, COINIT_APARTMENTTHREADED, CoCreateInstance, CoInitializeEx, CoTaskMemFree};
use ::windows::Win32::System::Threading::{GetExitCodeProcess, INFINITE, WaitForSingleObject};
use ::windows::Win32::UI::Shell::Common::COMDLG_FILTERSPEC;
use ::windows::Win32::UI::Shell::{
    FOS_FILEMUSTEXIST, FOS_FORCEFILESYSTEM, FOS_PICKFOLDERS, FileOpenDialog, IFileOpenDialog, SEE_MASK_NOASYNC,
    SEE_MASK_NOCLOSEPROCESS, SHELLEXECUTEINFOW, SIGDN_FILESYSPATH, ShellExecuteExW,
};
use ::windows::Win32::System::Registry::{HKEY, HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE, RRF_RT_REG_DWORD, RRF_RT_REG_SZ, RegGetValueW};
use ::windows::Win32::System::Services::{
    CloseServiceHandle, OpenSCManagerW, OpenServiceW, QueryServiceStatus, SC_MANAGER_CONNECT, SERVICE_QUERY_STATUS,
    SERVICE_RUNNING, SERVICE_STATUS,
};
use ::windows::Win32::UI::Shell::ShellExecuteW;
use ::windows::Win32::UI::WindowsAndMessaging::{SW_HIDE, SW_SHOWNORMAL};
use ::windows::core::{HSTRING, PCWSTR, w};
use std::ffi::c_void;
use std::os::windows::process::CommandExt;
use std::path::PathBuf;

// ---- registry -------------------------------------------------------------------------------------------------

fn reg_sz(root: HKEY, key: &str, value: &str) -> Option<String> {
    let (key, value) = (HSTRING::from(key), HSTRING::from(value));
    let mut buf = [0u16; 512];
    let mut size = (buf.len() * 2) as u32;
    let r = unsafe {
        RegGetValueW(root, &key, &value, RRF_RT_REG_SZ, None, Some(buf.as_mut_ptr().cast()), Some(&mut size))
    };
    if r != ERROR_SUCCESS {
        return None;
    }
    let n = (size as usize / 2).saturating_sub(1).min(buf.len());
    let s = String::from_utf16_lossy(&buf[..n]).trim_end_matches('\0').trim().to_string();
    (!s.is_empty()).then_some(s)
}

fn reg_dword(root: HKEY, key: &str, value: &str) -> Option<u32> {
    let (key, value) = (HSTRING::from(key), HSTRING::from(value));
    let mut v = 0u32;
    let mut size = 4u32;
    let r = unsafe {
        RegGetValueW(root, &key, &value, RRF_RT_REG_DWORD, None, Some((&mut v as *mut u32).cast()), Some(&mut size))
    };
    (r == ERROR_SUCCESS).then_some(v)
}

fn hklm(key: &str, value: &str) -> Option<String> {
    reg_sz(HKEY_LOCAL_MACHINE, key, value)
}

// ---- system ---------------------------------------------------------------------------------------------------

pub fn system_info() -> SystemInfo {
    const BIOS: &str = r"HARDWARE\DESCRIPTION\System\BIOS";
    const NT: &str = r"SOFTWARE\Microsoft\Windows NT\CurrentVersion";
    let build = match (hklm(NT, "CurrentBuild"), reg_dword(HKEY_LOCAL_MACHINE, NT, "UBR")) {
        (Some(b), Some(u)) => format!("{b}.{u}"),
        (Some(b), None) => b,
        _ => String::new(),
    };
    let mut name = hklm(NT, "ProductName").unwrap_or_else(|| "Windows".into());
    // ProductName still says "Windows 10" on Windows 11: the build number decides
    if build.split('.').next().and_then(|b| b.parse::<u32>().ok()).is_some_and(|b| b >= 22000) {
        name = name.replacen("Windows 10", "Windows 11", 1);
    }
    let display = hklm(NT, "DisplayVersion").map(|d| format!(" {d}")).unwrap_or_default();
    SystemInfo {
        firmware: hklm(BIOS, "BIOSVersion").unwrap_or_default(),
        product: hklm(BIOS, "SystemProductName").unwrap_or_default(),
        board: hklm(BIOS, "BaseBoardProduct").unwrap_or_default(),
        windows: format!("{name}{display} ({build})"),
        edition: hklm(NT, "EditionID").unwrap_or_default(),
        build: build.split('.').next().and_then(|b| b.parse().ok()).unwrap_or(0),
    }
}

// ---- security -------------------------------------------------------------------------------------------------

#[repr(C)]
struct CodeIntegrityInformation {
    length: u32,
    options: u32,
}

#[repr(C)]
struct UnicodeString {
    length: u16,
    maximum_length: u16,
    buffer: *const u16,
}

#[repr(C)]
#[derive(Default)]
struct TpmDeviceInfo {
    struct_version: u32,
    tpm_version: u32,
    tpm_interface_type: u32,
    tpm_imp_revision: u32,
}

#[link(name = "ntdll")]
unsafe extern "system" {
    fn NtQuerySystemInformation(class: u32, info: *mut c_void, length: u32, returned: *mut u32) -> i32;
    fn NtQueryLicenseValue(
        name: *const UnicodeString,
        ty: *mut u32,
        data: *mut c_void,
        size: u32,
        result_size: *mut u32,
    ) -> i32;
}

#[link(name = "tbs")]
unsafe extern "system" {
    fn Tbsi_GetDeviceInfo(size: u32, info: *mut c_void) -> u32;
}

const SYSTEM_CODE_INTEGRITY_INFORMATION: u32 = 103;
const CODEINTEGRITY_OPTION_TESTSIGN: u32 = 0x02;
const CODEINTEGRITY_OPTION_HVCI_KMCI_ENABLED: u32 = 0x400;

fn code_integrity() -> Option<u32> {
    let mut ci = CodeIntegrityInformation { length: 8, options: 0 };
    let st = unsafe {
        NtQuerySystemInformation(SYSTEM_CODE_INTEGRITY_INFORMATION, (&mut ci as *mut CodeIntegrityInformation).cast(), 8, std::ptr::null_mut())
    };
    (st >= 0).then_some(ci.options)
}

fn license_dword(name: &str) -> Option<u32> {
    let wide: Vec<u16> = name.encode_utf16().collect();
    let us = UnicodeString {
        length: (wide.len() * 2) as u16,
        maximum_length: (wide.len() * 2) as u16,
        buffer: wide.as_ptr(),
    };
    let (mut ty, mut v, mut got) = (0u32, 0u32, 0u32);
    let st = unsafe { NtQueryLicenseValue(&us, &mut ty, (&mut v as *mut u32).cast(), 4, &mut got) };
    (st >= 0 && got == 4).then_some(v)
}

fn tri(v: Option<bool>) -> Tri {
    match v {
        Some(true) => Tri::On,
        Some(false) => Tri::Off,
        None => Tri::Unknown,
    }
}

pub fn security() -> Security {
    let ci = code_integrity();
    let secure_boot = reg_dword(
        HKEY_LOCAL_MACHINE,
        r"SYSTEM\CurrentControlSet\Control\SecureBoot\State",
        "UEFISecureBootEnabled",
    );
    let cks = license_dword("CodeIntegrity-AllowConfigurablePolicy-CustomKernelSigners");
    let mut dev = TpmDeviceInfo { struct_version: 1, ..Default::default() };
    let tpm = unsafe { Tbsi_GetDeviceInfo(size_of::<TpmDeviceInfo>() as u32, (&mut dev as *mut TpmDeviceInfo).cast()) };
    Security {
        secure_boot: tri(secure_boot.map(|v| v != 0)),
        test_signing: tri(ci.map(|o| o & CODEINTEGRITY_OPTION_TESTSIGN != 0)),
        cks: tri(cks.map(|v| v != 0)),
        hvci: tri(ci.map(|o| o & CODEINTEGRITY_OPTION_HVCI_KMCI_ENABLED != 0)),
        tpm: match (tpm, dev.tpm_version) {
            (0, 2) => "TPM 2.0".into(),
            (0, 1) => "TPM 1.2".into(),
            _ => String::new(),
        },
    }
}

// ---- drivers --------------------------------------------------------------------------------------------------

fn service_state(name: &str) -> DriverState {
    unsafe {
        let Ok(scm) = OpenSCManagerW(PCWSTR::null(), PCWSTR::null(), SC_MANAGER_CONNECT) else {
            return DriverState::NotInstalled;
        };
        let state = match OpenServiceW(scm, &HSTRING::from(name), SERVICE_QUERY_STATUS) {
            Ok(svc) => {
                let mut st = SERVICE_STATUS::default();
                let running = QueryServiceStatus(svc, &mut st).is_ok() && st.dwCurrentState == SERVICE_RUNNING;
                let _ = CloseServiceHandle(svc);
                if running { DriverState::Running } else { DriverState::Stopped }
            }
            Err(_) => DriverState::NotInstalled,
        };
        let _ = CloseServiceHandle(scm);
        state
    }
}

/// The package's DriverVersion and DriverDate: Services\<svc>\Enum\0 names the device, its Enum key names
/// the driver's class key.
fn driver_version(service: &str) -> (String, String) {
    let ccs = r"SYSTEM\CurrentControlSet";
    let version = hklm(&format!(r"{ccs}\Services\{service}\Enum"), "0")
        .and_then(|dev| hklm(&format!(r"{ccs}\Enum\{dev}"), "Driver"))
        .map(|class| {
            let key = format!(r"{ccs}\Control\Class\{class}");
            (hklm(&key, "DriverVersion").unwrap_or_default(), hklm(&key, "DriverDate").unwrap_or_default())
        });
    version.unwrap_or_default()
}

pub fn drivers() -> Vec<Driver> {
    DRIVERS
        .iter()
        .map(|&(service, label)| {
            let state = service_state(service);
            let (version, date) =
                if state == DriverState::NotInstalled { Default::default() } else { driver_version(service) };
            Driver { service, label, state, version, date }
        })
        .collect()
}

// ---- sensors: the GPU driver's performance data (what Task Manager shows) ----------------------------------------

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct D3dkmtAdapterInfo {
    h_adapter: u32,
    luid_low: u32,
    luid_high: i32,
    num_of_sources: u32,
    precise_present_regions_preferred: i32,
}

#[repr(C)]
struct D3dkmtEnumAdapters2 {
    num_adapters: u32,
    adapters: *mut D3dkmtAdapterInfo,
}

#[repr(C)]
struct D3dkmtQueryAdapterInfo {
    h_adapter: u32,
    ty: u32,
    data: *mut c_void,
    size: u32,
}

#[repr(C)]
#[derive(Default)]
struct D3dkmtAdapterPerfData {
    physical_adapter_index: u32,
    memory_frequency: u64,
    max_memory_frequency: u64,
    max_memory_frequency_oc: u64,
    memory_bandwidth: u64,
    pcie_bandwidth: u64,
    fan_rpm: u32,
    power: u32,
    /// tenths of a degree C
    temperature: u32,
    power_state_override: u8,
}

#[repr(C)]
struct D3dkmtCloseAdapter {
    h_adapter: u32,
}

#[link(name = "gdi32")]
unsafe extern "system" {
    fn D3DKMTEnumAdapters2(args: *mut D3dkmtEnumAdapters2) -> i32;
    fn D3DKMTQueryAdapterInfo(args: *const D3dkmtQueryAdapterInfo) -> i32;
    fn D3DKMTCloseAdapter(args: *const D3dkmtCloseAdapter) -> i32;
}

const KMTQAITYPE_ADAPTERPERFDATA: u32 = 62;

pub fn sensors() -> Sensors {
    let mut list = [D3dkmtAdapterInfo::default(); 16];
    let mut e = D3dkmtEnumAdapters2 { num_adapters: list.len() as u32, adapters: list.as_mut_ptr() };
    if unsafe { D3DKMTEnumAdapters2(&mut e) } < 0 {
        return Sensors::default();
    }
    let mut out = Sensors::default();
    for a in &list[..(e.num_adapters as usize).min(list.len())] {
        let mut perf = D3dkmtAdapterPerfData::default();
        let q = D3dkmtQueryAdapterInfo {
            h_adapter: a.h_adapter,
            ty: KMTQAITYPE_ADAPTERPERFDATA,
            data: (&mut perf as *mut D3dkmtAdapterPerfData).cast(),
            size: size_of::<D3dkmtAdapterPerfData>() as u32,
        };
        // the basic display adapter answers with zeros: the PS4 GPU is the one with a temperature
        if out.temperature.is_none() && unsafe { D3DKMTQueryAdapterInfo(&q) } >= 0 && perf.temperature != 0 {
            out.temperature = Some(perf.temperature as f32 / 10.0);
            out.fan_rpm = (perf.fan_rpm != 0).then_some(perf.fan_rpm);
        }
        unsafe { D3DKMTCloseAdapter(&D3dkmtCloseAdapter { h_adapter: a.h_adapter }) };
    }
    out
}

/// Whether apps use the dark theme (Settings > Personalization > Colors).
pub fn dark_mode() -> bool {
    reg_dword(HKEY_CURRENT_USER, r"Software\Microsoft\Windows\CurrentVersion\Themes\Personalize", "AppsUseLightTheme") == Some(0)
}

// ---- shell and window -----------------------------------------------------------------------------------------

pub fn open_url(url: &str) {
    // only fixed https URLs of this project reach here
    if url.starts_with("https://") {
        unsafe { ShellExecuteW(None, w!("open"), &HSTRING::from(url), PCWSTR::null(), PCWSTR::null(), SW_SHOWNORMAL) };
    }
}

fn hwnd_of(window: &slint::Window) -> Option<HWND> {
    use raw_window_handle::{HasWindowHandle, RawWindowHandle};
    let slint_handle = window.window_handle();
    let handle = slint_handle.window_handle().ok()?;
    let RawWindowHandle::Win32(h) = handle.as_raw() else { return None };
    Some(HWND(h.hwnd.get() as *mut c_void))
}

/// A title bar matching the theme.  (No Mica: the window paints its own background, the same on 10 and 11.)
pub fn apply_title_bar(window: &slint::Window, dark: bool) {
    let Some(hwnd) = hwnd_of(window) else { return };
    let dark = i32::from(dark);
    unsafe {
        let _ = DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, (&dark as *const i32).cast(), 4);
    }
}

fn powershell() -> String {
    let root = std::env::var("SystemRoot").unwrap_or_else(|_| r"C:\Windows".into());
    format!(r"{root}\System32\WindowsPowerShell\v1.0\powershell.exe")
}

/// Runs Windows PowerShell with `params` as Administrator (the UAC question), waits for it and returns its
/// exit code.  Called off the UI thread.
pub fn run_elevated(params: &str) -> Result<u32, String> {
    let exe = HSTRING::from(powershell());
    let params = HSTRING::from(params);
    let mut info = SHELLEXECUTEINFOW {
        cbSize: size_of::<SHELLEXECUTEINFOW>() as u32,
        fMask: SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC,
        lpVerb: w!("runas"),
        lpFile: PCWSTR(exe.as_ptr()),
        lpParameters: PCWSTR(params.as_ptr()),
        nShow: SW_HIDE.0,
        ..Default::default()
    };
    unsafe {
        if let Err(e) = ShellExecuteExW(&mut info) {
            return Err(if e.code() == ERROR_CANCELLED.to_hresult() {
                "Administrator rights were not given".into()
            } else {
                format!("could not start PowerShell: {e}")
            });
        }
        if info.hProcess.is_invalid() {
            return Err("PowerShell did not start".into());
        }
        WaitForSingleObject(info.hProcess, INFINITE);
        let mut code = 0u32;
        let _ = GetExitCodeProcess(info.hProcess, &mut code);
        let _ = CloseHandle(info.hProcess);
        Ok(code)
    }
}

/// The Windows file dialog: a .zip, or a folder.
pub fn pick_package(window: &slint::Window, folder: bool) -> Option<PathBuf> {
    unsafe {
        let _ = CoInitializeEx(None, COINIT_APARTMENTTHREADED);
        let d: IFileOpenDialog = CoCreateInstance(&FileOpenDialog, None, CLSCTX_INPROC_SERVER).ok()?;
        let opts = d.GetOptions().ok()?;
        d.SetOptions(opts | FOS_FORCEFILESYSTEM | if folder { FOS_PICKFOLDERS } else { FOS_FILEMUSTEXIST }).ok()?;
        if folder {
            let _ = d.SetTitle(w!("Choose the PS4-Windows-Drivers folder"));
        } else {
            let _ = d.SetTitle(w!("Choose PS4-Windows-Drivers.zip or PS4-Windows-Drivers-CKS.zip"));
            let types = [COMDLG_FILTERSPEC { pszName: w!("Driver package (*.zip)"), pszSpec: w!("*.zip") }];
            d.SetFileTypes(&types).ok()?;
        }
        d.Show(hwnd_of(window)).ok()?;
        let item = d.GetResult().ok()?;
        let name = item.GetDisplayName(SIGDN_FILESYSPATH).ok()?;
        let path = name.to_string().ok();
        CoTaskMemFree(Some(name.0 as *const c_void));
        path.map(PathBuf::from)
    }
}

/// Restarts Windows (shutdown.exe: a user may restart without administrator rights).
pub fn restart() {
    const CREATE_NO_WINDOW: u32 = 0x0800_0000;
    let root = std::env::var("SystemRoot").unwrap_or_else(|_| r"C:\Windows".into());
    let _ = std::process::Command::new(format!(r"{root}\System32\shutdown.exe"))
        .args(["/r", "/t", "0"])
        .creation_flags(CREATE_NO_WINDOW)
        .spawn();
}

// ---- setup state ------------------------------------------------------------------------------------------------

/// Windows is set to start in setup mode (Enable-Ps4Cks armed it and it has not run yet).
pub fn setup_armed() -> bool {
    reg_dword(HKEY_LOCAL_MACHINE, r"SYSTEM\Setup", "SetupType").unwrap_or(0) != 0
}

/// ps4cks, the CKS keeper.
pub fn keeper() -> DriverState {
    service_state("ps4cks")
}

/// When Windows started, in seconds since 1970.
pub fn boot_time() -> u64 {
    let up = unsafe { ::windows::Win32::System::SystemInformation::GetTickCount64() } / 1000;
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0).saturating_sub(up)
}

/// Opens the dashboard on its setup page at the next sign-in (once), so a restart in the middle of the setup
/// comes back to the next step by itself.
pub fn reopen_after_restart() {
    let Ok(exe) = std::env::current_exe() else { return };
    let cmd: Vec<u16> = format!("\"{}\" --setup", exe.display()).encode_utf16().chain([0]).collect();
    unsafe {
        let _ = ::windows::Win32::System::Registry::RegSetKeyValueW(
            HKEY_CURRENT_USER,
            w!(r"Software\Microsoft\Windows\CurrentVersion\RunOnce"),
            w!("42EDK2 Dashboard"),
            ::windows::Win32::System::Registry::REG_SZ.0,
            Some(cmd.as_ptr().cast()),
            (cmd.len() * 2) as u32,
        );
    }
}
