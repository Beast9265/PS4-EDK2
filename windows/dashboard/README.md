# 42EDK II Dashboard

A Windows app for the PS4: APU temperature, the PS4 drivers, how Windows trusts them (CKS or test-signing),
updates, a hardware report, and the setup and updating of the drivers. Rust with [Slint](https://slint.dev)'s
Fluent style (navigation pane, cards), drawn by Slint's software renderer, so it needs no graphics driver.

The same on Windows 10 and 11: its icons are vector paths drawn by the app and its text is Segoe UI, with no
dependency on Windows 11's Segoe Fluent Icons or Segoe UI Variable (which Windows 10 does not have).

| Page | What it does |
| --- | --- |
| Overview | SMBIOS (firmware version, board), Windows version, a tile per page |
| Setup | In order: the driver package, driver signing (the signing policy, custom kernel signers on Windows 10, or test-signing), every driver, a restart |
| Drivers | Service state (SCM) and package version (`DriverVersion` in the driver's class key); install, update or reinstall each driver from the chosen package |
| Temperature | The graphics driver's performance data (`D3DKMTQueryAdapterInfo`, what Task Manager shows), from the firmware's fan loop. Needs ps4gpu |
| Security | Secure Boot, test-signing and memory integrity (code integrity options), the CKS product policy, TPM |
| Updates | GitHub releases API, compared with the firmware version string; downloads and installs driver updates |
| Hardware report | Text for the project's hardware report issue; no serial numbers or names |

## The driver package

The install buttons use one package, chosen on the Setup, Drivers or Updates page:

- **Download latest**: `PS4-Windows-Drivers-CKS.zip` (Secure Boot) or `PS4-Windows-Drivers.zip`
  (test-signing) from the latest release, checked against the release's `SHA256SUMS-windows`.
- **Choose zip… / Choose folder…**: the same package from a USB stick. Before the Ethernet driver is in there
  is no network, so the first install comes from here.

Reading a package only reads: the version of each driver in it (`DriverVer` in its INF), and its SHA-256 (a
zip) or each file's SHA-256 (a folder).

## Installing (administrator rights)

The dashboard itself runs without administrator rights. A button that changes the system writes one
PowerShell script to `%LOCALAPPDATA%\42EDK2\run.ps1` and starts Windows PowerShell elevated (Windows asks
first) with a short command that carries the script's SHA-256: it reads the file once, checks the hash and runs
what it read. The script copies the package to `%ProgramData%\42EDK2` (SYSTEM and Administrators can change
it, users can read it), checks the package's hashes there, and only then runs the package's own scripts:

| Button | Runs |
| --- | --- |
| Install / Update / Reinstall, Install all | each driver's `install.ps1` (network and storage first, graphics last) |
| Install the signing policy | `cks\Install-Ps4SiPolicy.ps1` |
| Turn on CKS (Windows 10) | `ps4cks\Enable-Ps4Cks.ps1 -NoPrompt` (two restarts follow) |
| Turn on test-signing | `bcdedit /set testsigning on` |

The results are in `%ProgramData%\42EDK2\last-run.txt`, with each driver's `install.log` next to it.

The only network requests are the "Check for updates" and "Download latest" buttons (GitHub's release API
and this project's release downloads).

## Build

On Windows with the Rust MSVC toolchain:

```
cargo build --release
```

The result is `target\release\ps4-dashboard.exe`, a single file. In the CKS release, sign it with
`PS4DrvSign` like the drivers. CI builds it on Linux for `x86_64-pc-windows-gnu`.

On macOS and Linux it builds and runs with sample values (`src/sys/demo.rs`), for working on the UI:

- `PS4_DASHBOARD_PAGE=n` opens page n (0 Overview … 6 Hardware report)
- `PS4_DASHBOARD_PKG=path` opens a driver package (zip or folder) at start
- `PS4_DEMO_WIN10=1` is a Windows 10 console whose custom kernel signers are not on yet
- `PS4_DASHBOARD_SHOT=out.ppm` renders the window off screen into an image instead of opening it
