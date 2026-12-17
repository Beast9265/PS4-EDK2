//! The latest release on GitHub.  Asked only when the user presses "Check for updates": the dashboard
//! sends nothing about the machine, only a GET of the public release list.

use serde::Deserialize;
use std::time::Duration;

pub const REPO: &str = "NarYuki/PS4-EDK2";

#[derive(Clone, Debug)]
pub struct Release {
    pub tag: String,
    pub name: String,
    pub url: String,
    pub published: String,
}

#[derive(Deserialize)]
struct Api {
    tag_name: String,
    name: Option<String>,
    html_url: String,
    published_at: Option<String>,
}

pub fn latest() -> Result<Release, String> {
    let agent: ureq::Agent = ureq::Agent::config_builder()
        .timeout_global(Some(Duration::from_secs(15)))
        .user_agent(concat!("ps4-dashboard/", env!("CARGO_PKG_VERSION")))
        // the system TLS stack (SChannel on Windows): certificate checks and updates come with Windows
        .tls_config(ureq::tls::TlsConfig::builder().provider(ureq::tls::TlsProvider::NativeTls).build())
        .build()
        .into();
    let api: Api = agent
        .get(&format!("https://api.github.com/repos/{REPO}/releases/latest"))
        .header("Accept", "application/vnd.github+json")
        .call()
        .map_err(|e| e.to_string())?
        .body_mut()
        .read_json()
        .map_err(|e| e.to_string())?;
    // the page link opened from the UI must stay on this project's releases
    let prefix = format!("https://github.com/{REPO}/releases/");
    let url = if api.html_url.starts_with(&prefix) { api.html_url } else { format!("{prefix}latest") };
    Ok(Release {
        name: api.name.filter(|n| !n.is_empty()).unwrap_or_else(|| api.tag_name.clone()),
        tag: api.tag_name,
        url,
        published: api.published_at.map(|d| d.chars().take(10).collect()).unwrap_or_default(),
    })
}

/// Whether the firmware version string already names this release tag ("v1.2.0" in "42EDK II v1.2.0 ...").
pub fn firmware_has(firmware: &str, tag: &str) -> bool {
    let t = tag.trim_start_matches('v');
    !t.is_empty() && firmware.split(|c: char| c.is_whitespace() || c == '(' || c == ')').any(|w| w.trim_start_matches('v') == t)
}
