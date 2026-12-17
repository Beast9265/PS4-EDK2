//! The driver package the dashboard installs from: PS4-Windows-Drivers(-CKS).zip, or that folder (a USB stick),
//! or the zip downloaded from this project's latest release.
//!
//! Opening a package only reads it, without administrator rights: its kind (CKS or test-signing), the
//! version of each driver in it (DriverVer in its INF), and its SHA-256 (a zip) or each file's SHA-256 (a
//! folder).  The elevated install copies the package to a folder only administrators can write and checks
//! those hashes again there, so a package changed after it was chosen is not installed.

use crate::update::REPO;
use serde::Deserialize;
use sha2::{Digest, Sha256};
use std::collections::BTreeMap;
use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::time::Duration;

/// The INFs that carry each service's version, relative to the package root.
pub const INFS: &[(&str, &str)] = &[
    ("ps4gpu", "ps4gpu/ps4gpu.inf"),
    ("ps4gbe", "ps4gbe/ps4gbe.inf"),
    ("ps4sdio", "ps4sdio/ps4sdio.inf"),
    ("ps4wlan", "ps4wlan/ps4wlan.inf"),
    ("ps4wdi", "ps4wdi/ps4wdi.inf"),
    ("ps4cks", "ps4cks/ps4cks.inf"),
];

#[derive(Clone, Debug)]
pub enum Content {
    /// A zip and its SHA-256 (upper-case hex)
    Zip { sha256: String },
    /// A folder: every file under it (path relative to it, '\' separated) and its SHA-256
    Folder { files: Vec<(String, String)> },
}

#[derive(Clone, Debug)]
pub struct Package {
    pub path: PathBuf,
    pub content: Content,
    /// Where the package root is inside the zip or folder ("" or "PS4-Windows-Drivers-CKS\"), '\' separated
    pub root: String,
    /// Signed for custom kernel signers (it has cks\SiPolicy.p7b), else the test-signing package
    pub cks: bool,
    /// service -> DriverVer version
    pub versions: BTreeMap<String, String>,
    /// For people: "v1.3.0 (downloaded)", "D:\PS4-Windows-Drivers-CKS.zip"
    pub label: String,
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02X}")).collect()
}

fn sha256_file(p: &Path) -> Result<String, String> {
    let mut f = fs::File::open(p).map_err(|e| format!("{}: {e}", p.display()))?;
    let mut h = Sha256::new();
    let mut buf = vec![0u8; 1 << 16];
    loop {
        let n = f.read(&mut buf).map_err(|e| e.to_string())?;
        if n == 0 {
            break;
        }
        h.update(&buf[..n]);
    }
    Ok(hex(&h.finalize()))
}

/// INF text: UTF-16 LE with a BOM, or 8-bit.
fn inf_text(b: &[u8]) -> String {
    if b.len() >= 2 && b[0] == 0xFF && b[1] == 0xFE {
        let w: Vec<u16> = b[2..].chunks_exact(2).map(|c| u16::from_le_bytes([c[0], c[1]])).collect();
        String::from_utf16_lossy(&w)
    } else {
        String::from_utf8_lossy(b).into_owned()
    }
}

/// "DriverVer = 11/30/2026,1.0.0.10" -> "1.0.0.10"
pub fn driver_ver(inf: &str) -> Option<String> {
    inf.lines().find_map(|l| {
        let l = l.split(';').next()?.trim();
        let (k, v) = l.split_once('=')?;
        if !k.trim().eq_ignore_ascii_case("DriverVer") {
            return None;
        }
        let ver = v.split(',').nth(1)?.trim();
        (!ver.is_empty()).then(|| ver.to_string())
    })
}

/// Compares dotted versions number by number ("1.0.0.10" > "1.0.0.9").
pub fn newer(a: &str, b: &str) -> bool {
    let p = |s: &str| s.split('.').map(|n| n.trim().parse::<u64>().unwrap_or(0)).collect::<Vec<_>>();
    let (a, b) = (p(a), p(b));
    for i in 0..a.len().max(b.len()) {
        let (x, y) = (a.get(i).copied().unwrap_or(0), b.get(i).copied().unwrap_or(0));
        if x != y {
            return x > y;
        }
    }
    false
}

/// The package root: the folder that has ps4gbe\ps4gbe.inf, given every path in the zip or folder.
fn find_root<'a>(names: impl Iterator<Item = &'a str>) -> Option<String> {
    let mut best: Option<String> = None;
    for n in names {
        let n = n.replace('/', "\\");
        if let Some(prefix) = n.strip_suffix("ps4gbe\\ps4gbe.inf") {
            if prefix.is_empty() || prefix.ends_with('\\') {
                // the shallowest one
                if best.as_ref().is_none_or(|b| prefix.len() < b.len()) {
                    best = Some(prefix.to_string());
                }
            }
        }
    }
    best
}

pub fn open(path: &Path, label: String) -> Result<Package, String> {
    if path.is_dir() { open_folder(path, label) } else { open_zip(path, label) }
}

fn open_zip(path: &Path, label: String) -> Result<Package, String> {
    let sha256 = sha256_file(path)?;
    let f = fs::File::open(path).map_err(|e| e.to_string())?;
    let mut z = zip::ZipArchive::new(f).map_err(|e| format!("not a zip: {e}"))?;
    let names: Vec<String> = z.file_names().map(str::to_string).collect();
    let root = find_root(names.iter().map(String::as_str)).ok_or("no PS4 driver package in this zip (ps4gbe\\ps4gbe.inf is missing)")?;
    let has = |rel: &str| {
        let want = format!("{root}{rel}").to_ascii_lowercase();
        names.iter().find(|n| n.replace('/', "\\").to_ascii_lowercase() == want).cloned()
    };
    let mut versions = BTreeMap::new();
    for &(svc, inf) in INFS {
        if let Some(name) = has(&inf.replace('/', "\\")) {
            let mut b = Vec::new();
            if z.by_name(&name).map_err(|e| e.to_string())?.read_to_end(&mut b).is_ok() {
                if let Some(v) = driver_ver(&inf_text(&b)) {
                    versions.insert(svc.to_string(), v);
                }
            }
        }
    }
    let cks = has("cks\\SiPolicy.p7b").is_some();
    Ok(Package { path: path.to_path_buf(), content: Content::Zip { sha256 }, root, cks, versions, label })
}

fn open_folder(path: &Path, label: String) -> Result<Package, String> {
    let mut files = Vec::new();
    let mut stack = vec![path.to_path_buf()];
    while let Some(dir) = stack.pop() {
        for e in fs::read_dir(&dir).map_err(|e| format!("{}: {e}", dir.display()))? {
            let e = e.map_err(|e| e.to_string())?;
            let ty = e.file_type().map_err(|e| e.to_string())?;
            if ty.is_symlink() {
                return Err(format!("{} is a link: copy the package itself", e.path().display()));
            }
            if ty.is_dir() {
                stack.push(e.path());
            } else {
                let rel = e.path().strip_prefix(path).map_err(|e| e.to_string())?.to_string_lossy().replace('/', "\\");
                files.push((rel, sha256_file(&e.path())?));
            }
            if files.len() > 2000 {
                return Err("too many files for a driver package: choose the PS4-Windows-Drivers folder itself".into());
            }
        }
    }
    files.sort();
    let root = find_root(files.iter().map(|(n, _)| n.as_str())).ok_or("no PS4 driver package in this folder (ps4gbe\\ps4gbe.inf is missing)")?;
    let mut versions = BTreeMap::new();
    for &(svc, inf) in INFS {
        let p = path.join(format!("{root}{}", inf.replace('/', "\\")).replace('\\', std::path::MAIN_SEPARATOR_STR));
        if let Ok(b) = fs::read(&p) {
            if let Some(v) = driver_ver(&inf_text(&b)) {
                versions.insert(svc.to_string(), v);
            }
        }
    }
    let lower = format!("{root}cks\\SiPolicy.p7b").to_ascii_lowercase();
    let cks = files.iter().any(|(n, _)| n.to_ascii_lowercase() == lower);
    Ok(Package { path: path.to_path_buf(), content: Content::Folder { files }, root, cks, versions, label })
}

// ---- the latest release ---------------------------------------------------------------------------------------

#[derive(Deserialize)]
struct Asset {
    name: String,
    browser_download_url: String,
    size: u64,
}

#[derive(Deserialize)]
struct ReleaseApi {
    tag_name: String,
    assets: Vec<Asset>,
}

fn agent(timeout: u64) -> ureq::Agent {
    ureq::Agent::config_builder()
        .timeout_global(Some(Duration::from_secs(timeout)))
        .user_agent(concat!("ps4-dashboard/", env!("CARGO_PKG_VERSION")))
        .tls_config(ureq::tls::TlsConfig::builder().provider(ureq::tls::TlsProvider::NativeTls).build())
        .build()
        .into()
}

/// Downloads the latest release's driver package into `dir` and checks it against the release's
/// SHA256SUMS-windows.  Returns the zip and the release tag.
pub fn download_latest(cks: bool, dir: &Path) -> Result<(PathBuf, String), String> {
    let api: ReleaseApi = agent(20)
        .get(&format!("https://api.github.com/repos/{REPO}/releases/latest"))
        .header("Accept", "application/vnd.github+json")
        .call()
        .map_err(|e| e.to_string())?
        .body_mut()
        .read_json()
        .map_err(|e| e.to_string())?;
    let want = if cks { "PS4-Windows-Drivers-CKS.zip" } else { "PS4-Windows-Drivers.zip" };
    // only this project's release downloads
    let prefix = format!("https://github.com/{REPO}/releases/download/");
    let find = |n: &str| api.assets.iter().find(|a| a.name == n && a.browser_download_url.starts_with(&prefix));
    let zip = find(want).ok_or_else(|| format!("{} has no {want}", api.tag_name))?;
    let sums = find("SHA256SUMS-windows").ok_or_else(|| format!("{} has no SHA256SUMS-windows", api.tag_name))?;
    if zip.size > 1 << 30 {
        return Err("the package is unexpectedly large".into());
    }

    let a = agent(600);
    let sums_text = a.get(&sums.browser_download_url).call().map_err(|e| e.to_string())?.body_mut().read_to_string().map_err(|e| e.to_string())?;
    let expected = sums_text
        .lines()
        .find_map(|l| {
            let (h, n) = l.split_once(char::is_whitespace)?;
            (n.trim().trim_start_matches('*') == want).then(|| h.trim().to_ascii_uppercase())
        })
        .ok_or_else(|| format!("SHA256SUMS-windows does not list {want}"))?;

    let dir = dir.join(sanitize(&api.tag_name));
    fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    let out = dir.join(want);
    let part = dir.join(format!("{want}.part"));
    {
        let mut body = a.get(&zip.browser_download_url).call().map_err(|e| e.to_string())?;
        let mut r = body.body_mut().with_config().limit(1 << 30).reader();
        let mut f = fs::File::create(&part).map_err(|e| e.to_string())?;
        std::io::copy(&mut r, &mut f).map_err(|e| e.to_string())?;
    }
    let got = sha256_file(&part)?;
    if got != expected {
        let _ = fs::remove_file(&part);
        return Err(format!("{want} does not match SHA256SUMS-windows"));
    }
    let _ = fs::remove_file(&out);
    fs::rename(&part, &out).map_err(|e| e.to_string())?;
    Ok((out, api.tag_name))
}

/// A tag as a folder name.
fn sanitize(s: &str) -> String {
    let s: String = s.chars().map(|c| if c.is_ascii_alphanumeric() || matches!(c, '.' | '-' | '_') { c } else { '_' }).collect();
    if s.is_empty() { "latest".into() } else { s }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn versions() {
        assert_eq!(driver_ver("[Version]\nDriverVer   = 11/30/2026,1.0.0.10 ; x\n").as_deref(), Some("1.0.0.10"));
        assert!(newer("1.0.0.10", "1.0.0.9"));
        assert!(!newer("1.0.0.9", "1.0.0.9"));
        assert!(newer("0.1.1.0", "0.1.0.99"));
    }

    #[test]
    fn roots() {
        let n = ["PS4-Windows-Drivers-CKS/ps4gbe/ps4gbe.inf", "PS4-Windows-Drivers-CKS/README.md"];
        assert_eq!(find_root(n.into_iter()).as_deref(), Some("PS4-Windows-Drivers-CKS\\"));
        assert_eq!(find_root(["ps4gbe\\ps4gbe.inf"].into_iter()).as_deref(), Some(""));
        assert_eq!(find_root(["xps4gbe\\ps4gbe.inf"].into_iter()), None);
    }
}
