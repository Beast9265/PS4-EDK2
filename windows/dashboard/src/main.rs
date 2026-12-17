// No console window behind the app in release builds
#![cfg_attr(all(windows, not(debug_assertions)), windows_subsystem = "windows")]

mod ops;
mod pkg;
mod setup;
mod sys;
mod update;

use slint::{ComponentHandle, ModelRc, SharedString, Timer, TimerMode, VecModel};
use std::cell::RefCell;
use std::collections::VecDeque;
use std::rc::Rc;
use std::sync::{Arc, Mutex};
use std::time::Duration;
use sys::{DriverState, Security, SystemInfo, Tri};

slint::include_modules!();

const POLL: Duration = Duration::from_secs(2);
/// 5 minutes of readings at POLL
const HISTORY: usize = 150;
const ISSUE_URL: &str = "https://github.com/NarYuki/PS4-EDK2/issues/new?template=hardware-report.yml";

/// What the report and the overview are built from.
struct State {
    system: SystemInfo,
    security: Security,
    drivers: Vec<sys::Driver>,
    history: VecDeque<f32>,
    /// The package the install buttons use
    package: Option<pkg::Package>,
}

/// Away from Windows only: PS4_DASHBOARD_SHOT=file.ppm renders the window off screen into an image, for
/// looking at the UI where no window can be captured.
#[cfg(not(windows))]
mod shot {
    use slint::platform::software_renderer::{MinimalSoftwareWindow, RepaintBufferType};
    use slint::platform::{Platform, WindowAdapter};
    use std::rc::Rc;

    struct Offscreen(Rc<MinimalSoftwareWindow>);
    impl Platform for Offscreen {
        fn create_window_adapter(&self) -> Result<Rc<dyn WindowAdapter>, slint::PlatformError> {
            Ok(self.0.clone())
        }
    }

    pub fn install() -> Rc<MinimalSoftwareWindow> {
        let w = MinimalSoftwareWindow::new(RepaintBufferType::NewBuffer);
        slint::platform::set_platform(Box::new(Offscreen(w.clone()))).expect("platform");
        w
    }

    pub fn save(w: &MinimalSoftwareWindow, path: &str) {
        let (width, height) = (1080u32, 860u32);
        w.set_size(slint::PhysicalSize::new(width, height));
        let mut buf = vec![slint::Rgb8Pixel::default(); (width * height) as usize];
        for _ in 0..3 {
            slint::platform::update_timers_and_animations();
            w.request_redraw();
            w.draw_if_needed(|r| {
                r.render(&mut buf, width as usize);
            });
        }
        let mut out = format!("P6 {width} {height} 255\n").into_bytes();
        for p in &buf {
            out.extend_from_slice(&[p.r, p.g, p.b]);
        }
        std::fs::write(path, out).expect("write");
    }
}

fn main() -> Result<(), slint::PlatformError> {
    #[cfg(not(windows))]
    let offscreen = std::env::var("PS4_DASHBOARD_SHOT").ok().map(|p| (shot::install(), p));
    let app = AppWindow::new()?;
    let state = Rc::new(RefCell::new(State {
        system: sys::system_info(),
        security: sys::security(),
        drivers: sys::drivers(),
        history: VecDeque::with_capacity(HISTORY),
        package: None,
    }));
    // the release page found by the last check (set from the event loop, read by the button)
    let release_url: Arc<Mutex<Option<String>>> = Arc::default();

    {
        let s = state.borrow();
        app.set_firmware(s.system.firmware.as_str().into());
        app.set_product(if s.system.product.is_empty() { "PlayStation 4".into() } else { s.system.product.as_str().into() });
        app.set_board(s.system.board.as_str().into());
        app.set_windows_version(s.system.windows.as_str().into());
        app.set_edition(s.system.edition.as_str().into());
        show_security(&app, &s.security);
        show_drivers(&app, &s);
        // the package to download by default: test-signing only where test-signing is on now
        app.global::<Ops>().set_pkg_kind(if s.security.test_signing == Tri::On { 1 } else { 0 });
        show_signing(&app, &s);
    }
    poll(&app, &state);
    refresh_report(&app, &state.borrow());

    // sensors every 2 s; drivers and security every 10 s (an install or a reboot changes them)
    let timer = Timer::default();
    {
        let (weak, state) = (app.as_weak(), state.clone());
        let mut tick = 0u32;
        timer.start(TimerMode::Repeated, POLL, move || {
            let Some(app) = weak.upgrade() else { return };
            tick = tick.wrapping_add(1);
            if tick % 5 == 0 {
                let mut s = state.borrow_mut();
                s.security = sys::security();
                s.drivers = sys::drivers();
                show_security(&app, &s.security);
                show_drivers(&app, &s);
                show_signing(&app, &s);
            }
            poll(&app, &state);
        });
    }

    app.on_check_updates({
        let (weak, state, release_url) = (app.as_weak(), state.clone(), release_url.clone());
        move || {
            let Some(app) = weak.upgrade() else { return };
            app.set_update_busy(true);
            let firmware = state.borrow().system.firmware.clone();
            let (weak, release_url) = (app.as_weak(), release_url.clone());
            // the request off the UI thread; the answer comes back through the event loop
            std::thread::spawn(move || {
                let result = update::latest();
                let _ = slint::invoke_from_event_loop(move || {
                    let Some(app) = weak.upgrade() else { return };
                    app.set_update_busy(false);
                    match result {
                        Ok(r) => {
                            let current = update::firmware_has(&firmware, &r.tag);
                            app.set_update_status(if current { "Up to date".into() } else { format!("{} is available", r.tag).into() });
                            app.set_update_level(if current { 0 } else { 1 });
                            app.set_update_detail(format!("Latest release: {} ({})", r.name, r.published).into());
                            app.set_update_has_page(true);
                            *release_url.lock().unwrap() = Some(r.url);
                        }
                        Err(e) => {
                            app.set_update_status("Could not check".into());
                            app.set_update_level(2);
                            app.set_update_detail(format!("GitHub did not answer: {e}").into());
                        }
                    }
                });
            });
        }
    });
    app.on_open_release({
        let release_url = release_url.clone();
        move || {
            if let Some(url) = release_url.lock().unwrap().clone() {
                sys::open_url(&url);
            }
        }
    });

    connect_ops(&app, &state);

    app.on_report_changed({
        let (weak, state) = (app.as_weak(), state.clone());
        move || {
            if let Some(app) = weak.upgrade() {
                refresh_report(&app, &state.borrow());
            }
        }
    });
    app.on_copy_report({
        let weak = app.as_weak();
        move || {
            let Some(app) = weak.upgrade() else { return };
            let text = app.get_report_preview().to_string();
            let ok = arboard::Clipboard::new().and_then(|mut c| c.set_text(text)).is_ok();
            app.set_report_note(if ok { "Copied".into() } else { "Could not use the clipboard".into() });
        }
    });
    app.on_open_issue(|| sys::open_url(ISSUE_URL));

    // after a restart in the middle of the setup: the same package, and the setup page (--setup, from RunOnce)
    if let Ok(path) = std::fs::read_to_string(remembered_package()) {
        let path = std::path::PathBuf::from(path.trim());
        if path.exists() {
            let label = path.to_string_lossy().into_owned();
            open_package(&app, path, label);
        }
    }
    if std::env::args().any(|a| a == "--setup") {
        app.set_page(1);
    }

    // away from Windows (the demo): PS4_DASHBOARD_PAGE=n opens page n, for looking at the UI
    #[cfg(not(windows))]
    if let Some(p) = std::env::var_os("PS4_DASHBOARD_PKG") {
        match pkg::open(std::path::Path::new(&p), "demo package".into()) {
            Ok(p) => set_package(&app, &state, p),
            Err(e) => package_error(&app, &e),
        }
    }
    #[cfg(not(windows))]
    if let Some(n) = std::env::var("PS4_DASHBOARD_PAGE").ok().and_then(|v| v.parse().ok()) {
        app.set_page(n);
    }
    #[cfg(not(windows))]
    if let Some((w, path)) = offscreen {
        app.show()?;
        shot::save(&w, &path);
        return Ok(());
    }
    app.show()?;
    sys::apply_title_bar(app.window(), sys::dark_mode());
    slint::run_event_loop()?;
    drop(timer);
    Ok(())
}

fn poll(app: &AppWindow, state: &Rc<RefCell<State>>) {
    let reading = sys::sensors();
    let mut s = state.borrow_mut();
    match reading.temperature {
        Some(t) => {
            if s.history.len() == HISTORY {
                s.history.pop_front();
            }
            s.history.push_back(t);
            app.set_temperature(format!("{t:.0} °C").into());
            app.set_temperature_level(if t >= 85.0 { 3 } else if t >= 75.0 { 1 } else { 0 });
            let (lo, hi) = s.history.iter().fold((f32::MAX, f32::MIN), |(a, b), &v| (a.min(v), b.max(v)));
            app.set_temperature_range(format!("{lo:.0}–{hi:.0} °C in the last 5 minutes").into());
        }
        None => {
            app.set_temperature("—".into());
            app.set_temperature_level(2);
            app.set_temperature_range("No reading".into());
        }
    }
    app.set_fan(reading.fan_rpm.map(|r| format!("Fan {r} rpm")).unwrap_or_default().into());
    let (line, area) = history_paths(&s.history);
    app.set_history_line(line.into());
    app.set_history_area(area.into());
}

/// The readings as SVG path commands in a 1000 × 100 box, 30 °C at the bottom and 90 °C at the top.
/// The newest reading is at the right edge.
fn history_paths(h: &VecDeque<f32>) -> (String, String) {
    if h.len() < 2 {
        return (String::new(), String::new());
    }
    let step = 1000.0 / (HISTORY - 1) as f32;
    let x0 = 1000.0 - step * (h.len() - 1) as f32;
    let y = |t: f32| 100.0 - ((t - 30.0) / 60.0 * 100.0).clamp(0.0, 100.0);
    let mut line = String::new();
    for (i, &t) in h.iter().enumerate() {
        let cmd = if i == 0 { 'M' } else { 'L' };
        line.push_str(&format!("{cmd} {:.1} {:.1} ", x0 + step * i as f32, y(t)));
    }
    let area = format!("{line}L 1000 100 L {x0:.1} 100 Z");
    (line.trim_end().to_string(), area)
}

/// What the package would do for a driver: 0 nothing, 1 install, 2 update, 3 reinstall.
fn driver_action(d: &sys::Driver, available: Option<&String>, build: u32) -> i32 {
    match available {
        None => 0,
        Some(_) if !sys::applies(d.service, build) => 0,
        Some(_) if d.state == DriverState::NotInstalled || d.version.is_empty() => 1,
        Some(v) if pkg::newer(v, &d.version) => 2,
        Some(_) => 3,
    }
}

fn show_drivers(app: &AppWindow, s: &State) {
    let build = s.system.build;
    let mut pending = 0;
    let rows: Vec<DriverRow> = s
        .drivers
        .iter()
        .map(|d| {
            let available = s.package.as_ref().and_then(|p| p.versions.get(d.service));
            let action = driver_action(d, available, build);
            if action == 1 || action == 2 {
                pending += 1;
            }
            DriverRow {
                label: d.label.into(),
                service: d.service.into(),
                version: d.version.as_str().into(),
                date: d.date.as_str().into(),
                state: match d.state {
                    DriverState::Running => 0,
                    DriverState::Stopped => 1,
                    DriverState::NotInstalled => 2,
                },
                available: available.map(String::as_str).unwrap_or_default().into(),
                action,
                applies: sys::applies(d.service, build),
            }
        })
        .collect();
    let running = s.drivers.iter().filter(|d| d.state == DriverState::Running).count();
    let wanted = s.drivers.iter().filter(|d| sys::applies(d.service, build)).count();
    app.set_drivers(ModelRc::new(VecModel::from(rows)));
    app.set_drivers_summary(format!("{running} of {wanted}").into());
    app.global::<Ops>().set_pending(pending);
}

/// The setup page's signing step, for the package's kind (or the kind chosen to download).
/// Restarts Windows; the dashboard comes back on the setup page after the sign-in.
fn restart() {
    sys::reopen_after_restart();
    sys::restart();
}

/// The package chosen last, kept across restarts (the setup goes on after them).
fn remembered_package() -> std::path::PathBuf {
    sys::local_dir().join("package.txt")
}

/// The facts the setup guide decides from.
fn setup_facts(app: &AppWindow, s: &State) -> setup::Facts {
    let ops = app.global::<Ops>();
    let kind = |cks: bool| if cks { setup::Kind::Cks } else { setup::Kind::TestSigning };
    setup::Facts {
        package: s.package.as_ref().map(|p| kind(p.cks)),
        build: s.system.build,
        secure_boot: s.security.secure_boot,
        test_signing: s.security.test_signing,
        cks: s.security.cks,
        keeper: sys::keeper(),
        setup_armed: sys::setup_armed(),
        restart_pending: sys::restart_pending(),
        policy_installed: sys::policy_installed(),
        drivers_pending: ops.get_pending().max(0) as usize,
    }
}

fn show_signing(app: &AppWindow, s: &State) {
    let ops = app.global::<Ops>();
    let plan = setup::plan(&setup_facts(app, s));
    ops.set_next_title(plan.title.as_str().into());
    ops.set_next_detail(plan.detail.as_str().into());
    ops.set_next_button(plan.button.into());
    ops.set_next_level(plan.level);
    let rows: Vec<SetupRow> = plan
        .items
        .iter()
        .map(|i| SetupRow {
            title: i.title.into(),
            detail: i.detail.as_str().into(),
            state: match i.state {
                setup::State::Done => 0,
                setup::State::Now => 1,
                setup::State::Later => 2,
                setup::State::Blocked => 3,
            },
        })
        .collect();
    ops.set_setup_steps(ModelRc::new(VecModel::from(rows)));
}

/// The setup page's one button: decided again at the click, from what the system says then.
fn do_next(app: &AppWindow) {
    let plan = setup::plan(&setup_facts(app, &crate::state().borrow()));
    let ask = "(answer the administrator question)";
    match plan.action {
        setup::Action::None => {}
        setup::Action::ChoosePackage => app.global::<Ops>().invoke_choose_zip(),
        setup::Action::Restart => restart(),
        setup::Action::Policy => run_op(app, ops::Action::Policy, &format!("Installing the signing policy… {ask}")),
        setup::Action::Cks10 => run_op(app, ops::Action::Cks10, &format!("Preparing to turn on custom kernel signers… {ask}")),
        setup::Action::Keeper => run_op(app, ops::Action::Keeper, &format!("Installing ps4cks… {ask}")),
        setup::Action::TestSigning => run_op(app, ops::Action::TestSigning, &format!("Turning on test-signing… {ask}")),
        setup::Action::InstallDrivers => app.global::<Ops>().invoke_install_all(),
    }
}

fn set_package(app: &AppWindow, state: &Rc<RefCell<State>>, p: pkg::Package) {
    let ops = app.global::<Ops>();
    let versions: Vec<String> = p.versions.iter().map(|(k, v)| format!("{k} {v}")).collect();
    ops.set_pkg_ready(true);
    ops.set_pkg_label(p.label.as_str().into());
    ops.set_pkg_detail(
        format!(
            "{}  ·  {}",
            if p.cks { "CKS package: signed drivers for Secure Boot" } else { "Test-signing package" },
            if versions.is_empty() { "no drivers found".to_string() } else { versions.join(", ") }
        )
        .into(),
    );
    ops.set_pkg_kind(if p.cks { 0 } else { 1 });
    let _ = std::fs::create_dir_all(sys::local_dir());
    let _ = std::fs::write(remembered_package(), p.path.to_string_lossy().as_bytes());
    let mut s = state.borrow_mut();
    s.package = Some(p);
    show_drivers(app, &s);
    show_signing(app, &s);
}

fn package_error(app: &AppWindow, e: &str) {
    let ops = app.global::<Ops>();
    ops.set_busy(false);
    ops.set_result_text(format!("Package: {e}").into());
    ops.set_result_level(3);
    ops.set_result_rows(ModelRc::default());
    ops.set_needs_restart(false);
}

thread_local! {
    /// The state, for answers that come back to the event loop from other threads
    static STATE: std::cell::OnceCell<Rc<RefCell<State>>> = const { std::cell::OnceCell::new() };
}

fn state() -> Rc<RefCell<State>> {
    STATE.with(|s| s.get().expect("state").clone())
}

fn set_busy(app: &AppWindow, text: &str) {
    let ops = app.global::<Ops>();
    ops.set_busy(true);
    ops.set_busy_text(text.into());
}

/// Opens a chosen or downloaded package off the UI thread (hashing a large zip takes a moment).
fn open_package(app: &AppWindow, path: std::path::PathBuf, label: String) {
    set_busy(app, "Reading the package…");
    let weak = app.as_weak();
    std::thread::spawn(move || {
        let r = pkg::open(&path, label);
        let _ = slint::invoke_from_event_loop(move || {
            let Some(app) = weak.upgrade() else { return };
            app.global::<Ops>().set_busy(false);
            match r {
                Ok(p) => {
                    app.global::<Ops>().set_result_text(SharedString::default());
                    set_package(&app, &state(), p);
                }
                Err(e) => package_error(&app, &e),
            }
        });
    });
}

/// Runs `action` elevated off the UI thread, then shows what each step did.
fn run_op(app: &AppWindow, action: ops::Action, busy: &str) {
    let s = state();
    let package = s.borrow().package.clone();
    let needs_package = !matches!(action, ops::Action::TestSigning);
    if needs_package && package.is_none() {
        package_error(app, "choose a driver package first");
        return;
    }
    let nonce = format!("{:x}", std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_nanos()).unwrap_or(0));
    let script = ops::script(package.as_ref().filter(|_| needs_package), &action, &nonce);
    let dir = sys::local_dir();
    let path = dir.join("run.ps1");
    if let Err(e) = std::fs::create_dir_all(&dir).and_then(|_| std::fs::write(&path, script.as_bytes())) {
        package_error(app, &format!("could not write {}: {e}", path.display()));
        return;
    }
    let params = ops::bootstrap(&path.to_string_lossy(), &ops::sha256_hex(script.as_bytes()));
    set_busy(app, busy);
    app.global::<Ops>().set_result_text(SharedString::default());
    let weak = app.as_weak();
    std::thread::spawn(move || {
        let run = sys::run_elevated(&params);
        let results = std::fs::read(sys::program_data().join("last-run.txt")).map(|b| String::from_utf8_lossy(&b).into_owned()).unwrap_or_default();
        let _ = std::fs::remove_file(&path);
        let _ = slint::invoke_from_event_loop(move || {
            let Some(app) = weak.upgrade() else { return };
            show_outcome(&app, run, &results, &nonce);
            let s = state();
            let mut s = s.borrow_mut();
            s.security = sys::security();
            s.drivers = sys::drivers();
            show_security(&app, &s.security);
            show_drivers(&app, &s);
            show_signing(&app, &s);
        });
    });
}

fn step_title(name: &str) -> String {
    match name {
        "policy" => "Signing policy (SiPolicy.p7b)".into(),
        "cks10" => "Custom kernel signers (Windows 10)".into(),
        "testsign" => "Test-signing".into(),
        _ => sys::DRIVERS.iter().find(|d| d.0 == name).map(|d| format!("{} ({name})", d.1)).unwrap_or_else(|| name.into()),
    }
}

fn show_outcome(app: &AppWindow, run: Result<u32, String>, results: &str, nonce: &str) {
    let ops = app.global::<Ops>();
    ops.set_busy(false);
    ops.set_result_rows(ModelRc::default());
    ops.set_needs_restart(false);
    let code = match run {
        Ok(c) => c,
        Err(e) => {
            ops.set_result_text(e.into());
            ops.set_result_level(1);
            return;
        }
    };
    let Some(o) = ops::outcome(results, nonce) else {
        ops.set_result_text(
            match code {
                87 => "The script changed before it ran: nothing was done. Try again.".to_string(),
                c => format!("Nothing ran (PowerShell exit code {c})."),
            }
            .into(),
        );
        ops.set_result_level(3);
        return;
    };
    let rows: Vec<StatusRow> = o
        .steps
        .iter()
        .map(|(name, st, detail)| {
            let (value, level) = match st.as_str() {
                "ok" => ("Done", 0),
                "reboot" => ("Restart needed", 1),
                "nodevice" => ("No device", 2),
                _ => ("Failed", 3),
            };
            let detail = if detail.is_empty() && st == "fail" { format!("Log: C:\\ProgramData\\42EDK2\\{name}-install.log") } else { detail.clone() };
            StatusRow { title: step_title(name).into(), detail: detail.into(), value: value.into(), level }
        })
        .collect();
    let failed = o.steps.iter().any(|s| s.1 == "fail");
    let (text, level) = match (&o.error, failed, o.done) {
        (Some(e), _, _) => (format!("Stopped: {e}"), 3),
        (None, true, _) => ("Some steps failed".to_string(), 3),
        (None, false, true) if o.restart => ("Done: restart Windows to finish".to_string(), 1),
        (None, false, true) => ("Done".to_string(), 0),
        _ => ("It stopped before the end".to_string(), 3),
    };
    ops.set_result_text(text.into());
    ops.set_result_level(level);
    ops.set_needs_restart(o.restart);
    if o.restart {
        // also when Windows is restarted from the Start menu
        sys::reopen_after_restart();
    }
    ops.set_result_rows(ModelRc::new(VecModel::from(rows)));
}

/// The drivers "install all" installs: the ones to install or update, or else every one the package has for
/// this Windows.  The network and storage drivers first, the graphics driver (the screen may blink) last.
fn install_list(s: &State) -> Vec<&'static str> {
    const ORDER: &[&str] = &["ps4gbe", "ps4sdio", "ps4wlan", "ps4wdi", "ps4gpu"];
    let Some(p) = &s.package else { return Vec::new() };
    let candidates: Vec<&sys::Driver> = ORDER
        .iter()
        .filter_map(|o| s.drivers.iter().find(|d| d.service == *o))
        .filter(|d| sys::applies(d.service, s.system.build) && p.versions.contains_key(d.service))
        .collect();
    let pending: Vec<&'static str> = candidates
        .iter()
        .filter(|d| matches!(driver_action(d, p.versions.get(d.service), s.system.build), 1 | 2))
        .map(|d| d.service)
        .collect();
    if pending.is_empty() { candidates.iter().map(|d| d.service).collect() } else { pending }
}

fn connect_ops(app: &AppWindow, state: &Rc<RefCell<State>>) {
    STATE.with(|s| {
        let _ = s.set(state.clone());
    });
    let ops = app.global::<Ops>();

    ops.on_download_package({
        let weak = app.as_weak();
        move || {
            let Some(app) = weak.upgrade() else { return };
            let cks = app.global::<Ops>().get_pkg_kind() == 0;
            set_busy(&app, "Downloading the latest driver package from GitHub…");
            let weak = app.as_weak();
            std::thread::spawn(move || {
                let r = pkg::download_latest(cks, &sys::local_dir().join("downloads"));
                let _ = slint::invoke_from_event_loop(move || {
                    let Some(app) = weak.upgrade() else { return };
                    match r {
                        Ok((path, tag)) => {
                            let name = path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
                            open_package(&app, path, format!("{name}  ·  {tag} (downloaded)"));
                        }
                        Err(e) => package_error(&app, &format!("download failed: {e}")),
                    }
                });
            });
        }
    });
    for folder in [false, true] {
        let weak = app.as_weak();
        let pick = move || {
            let Some(app) = weak.upgrade() else { return };
            if let Some(path) = sys::pick_package(app.window(), folder) {
                let label = path.to_string_lossy().into_owned();
                open_package(&app, path, label);
            }
        };
        if folder { ops.on_choose_folder(pick) } else { ops.on_choose_zip(pick) }
    }
    // the package kind decides the signing step until a package is chosen
    ops.on_kind_changed({
        let weak = app.as_weak();
        move || {
            if let Some(app) = weak.upgrade() {
                show_signing(&app, &crate::state().borrow());
            }
        }
    });
    ops.on_install_driver({
        let weak = app.as_weak();
        move |service| {
            let Some(app) = weak.upgrade() else { return };
            if let Some(&(svc, label)) = sys::DRIVERS.iter().find(|d| d.0 == service.as_str()) {
                run_op(&app, ops::Action::Install(vec![svc]), &format!("Installing {label}… (answer the administrator question)"));
            }
        }
    });
    ops.on_install_all({
        let weak = app.as_weak();
        move || {
            let Some(app) = weak.upgrade() else { return };
            let list = install_list(&crate::state().borrow());
            if list.is_empty() {
                package_error(&app, "the package has no driver for this Windows");
                return;
            }
            let n = list.len();
            run_op(&app, ops::Action::Install(list), &format!("Installing {n} drivers… (answer the administrator question; the screen may blink)"));
        }
    });
    ops.on_do_next({
        let weak = app.as_weak();
        move || {
            if let Some(app) = weak.upgrade() {
                do_next(&app);
            }
        }
    });
    ops.on_restart(restart);
}

/// The release the console runs, as the user sees it: CKS, test-signing, or neither.
fn signing_mode(s: &Security) -> (&'static str, i32, &'static str) {
    match (s.test_signing, s.secure_boot, s.cks) {
        (Tri::On, _, _) => (
            "Test-signing",
            1,
            "Windows loads any test-signed kernel driver. Needed by the test-signing release; the CKS release runs without it.",
        ),
        (_, Tri::On, Tri::On) => (
            "Custom kernel signers",
            0,
            "Secure Boot is on, and the firmware's signed policy makes Windows trust only the project's driver signer.",
        ),
        (_, Tri::Off, _) => ("Secure Boot off", 1, "Turn sec.secureboot on in UEFI Setup to use the CKS release."),
        _ => ("Standard", 2, "The PS4 drivers need either the CKS policy or test-signing to load."),
    }
}

fn row(title: &str, detail: &str, value: &str, level: i32) -> StatusRow {
    StatusRow { title: title.into(), detail: detail.into(), value: value.into(), level }
}

fn show_security(app: &AppWindow, s: &Security) {
    let (mode, level, detail) = signing_mode(s);
    app.set_mode(mode.into());
    app.set_mode_level(level);
    app.set_mode_detail(detail.into());

    let onoff = |t: Tri| match t {
        Tri::On => "On",
        Tri::Off => "Off",
        Tri::Unknown => "Unknown",
    };
    let rows = vec![
        row(
            "Secure Boot",
            "Only signed boot loaders and firmware drivers start.",
            onoff(s.secure_boot),
            if s.secure_boot == Tri::On { 0 } else { 1 },
        ),
        row(
            "Test-signing",
            "Lets any test-signed kernel driver load. Off in the CKS release.",
            onoff(s.test_signing),
            match s.test_signing {
                Tri::On => 1,
                Tri::Off => 0,
                Tri::Unknown => 2,
            },
        ),
        row(
            "Custom kernel signers",
            "The Windows product policy the CKS release relies on.",
            onoff(s.cks),
            if s.cks == Tri::On { 0 } else { 2 },
        ),
        row(
            "Memory integrity",
            "Hypervisor-protected code integrity (Core isolation).",
            onoff(s.hvci),
            if s.hvci == Tri::On { 0 } else { 2 },
        ),
        row(
            "Trusted Platform Module",
            "The firmware TPM, used by BitLocker and Windows Hello.",
            if s.tpm.is_empty() { "None" } else { s.tpm.as_str() },
            if s.tpm.is_empty() { 1 } else { 0 },
        ),
    ];
    app.set_security(ModelRc::new(VecModel::from(rows)));
}

fn refresh_report(app: &AppWindow, s: &State) {
    let stages = [
        "42EDK II does not start",
        "Boot sent, black screen / back to Orbis",
        "UEFI logo shown",
        "Setup / UEFI Shell works",
        "Windows setup starts",
        "Windows installed and boots",
    ];
    let or = |v: SharedString, none: &str| if v.trim().is_empty() { none.to_string() } else { v.trim().to_string() };
    let drivers: Vec<String> = s
        .drivers
        .iter()
        .filter(|d| d.state != DriverState::NotInstalled)
        .map(|d| {
            let state = if d.state == DriverState::Running { "running" } else { "stopped" };
            if d.version.is_empty() { format!("{} ({state})", d.service) } else { format!("{} {} ({state})", d.service, d.version) }
        })
        .collect();
    let text = format!(
        "Model: {}\nSystem software: {}\nHow far: {}\nFirmware: {}\nBoard: {}\nWindows: {}\nDriver signing: {}\nDrivers: {}\n\n{}",
        or(app.get_report_model(), "(fill in)"),
        or(app.get_report_system_software(), "(fill in)"),
        stages.get(app.get_report_stage() as usize).copied().unwrap_or(stages[5]),
        if s.system.firmware.is_empty() { "unknown" } else { &s.system.firmware },
        if s.system.board.is_empty() { "unknown" } else { &s.system.board },
        s.system.windows,
        signing_mode(&s.security).0,
        if drivers.is_empty() { "none".to_string() } else { drivers.join(", ") },
        app.get_report_details().trim(),
    );
    app.set_report_preview(text.trim_end().into());
    app.set_report_note(SharedString::default());
}
