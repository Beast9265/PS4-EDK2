//! The setup page's guide: from what the system says now, the list of steps and the one thing to do next.
//! Nothing here touches the system, so every branch is tested below.

use crate::sys::{DriverState, Tri};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
    Cks,
    TestSigning,
}

/// What the guide decides from.
#[derive(Clone, Debug)]
pub struct Facts {
    /// The chosen package, if any
    pub package: Option<Kind>,
    pub build: u32,
    pub secure_boot: Tri,
    pub test_signing: Tri,
    /// The custom kernel signers value the running Windows uses
    pub cks: Tri,
    /// ps4cks, the driver that keeps CKS on across restarts (Windows 10)
    pub keeper: DriverState,
    /// Windows is set to start in setup mode (CKS is being turned on)
    pub setup_armed: bool,
    /// A change made since Windows started needs a restart
    pub restart_pending: bool,
    /// The signing policy was put on the EFI system partition from this dashboard
    pub policy_installed: bool,
    /// Drivers the package would install or update
    pub drivers_pending: usize,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Action {
    /// Nothing to press: the text says what to do (UEFI Setup, another package, ...)
    None,
    ChoosePackage,
    Restart,
    Policy,
    Cks10,
    Keeper,
    TestSigning,
    InstallDrivers,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum State {
    Done,
    Now,
    Later,
    /// Cannot be done on this system
    Blocked,
}

#[derive(Clone, Debug)]
pub struct Item {
    pub title: &'static str,
    pub detail: String,
    pub state: State,
}

#[derive(Clone, Debug)]
pub struct Plan {
    pub items: Vec<Item>,
    pub title: String,
    pub detail: String,
    pub action: Action,
    /// The button's text; empty when `action` is None
    pub button: &'static str,
    /// 0 good (all done), 1 attention (something to do), 3 stopped (cannot go on)
    pub level: i32,
}

struct Builder {
    items: Vec<Item>,
    next: Option<(String, String, Action, &'static str, i32)>,
}

impl Builder {
    /// A step: done, or (when nothing earlier is open) the current one, or one for later.
    fn step(&mut self, title: &'static str, done: bool, detail: &str, now: impl FnOnce() -> (String, Action, &'static str, i32)) {
        let state = if done {
            State::Done
        } else if self.next.is_none() {
            let (text, action, button, level) = now();
            self.next = Some((title.to_string(), text, action, button, level));
            if level == 3 { State::Blocked } else { State::Now }
        } else {
            State::Later
        };
        self.items.push(Item { title, detail: detail.to_string(), state });
    }
}

fn s(t: &str) -> String {
    t.to_string()
}

pub fn plan(f: &Facts) -> Plan {
    let mut b = Builder { items: Vec::new(), next: None };

    b.step("Driver package", f.package.is_some(), "The drivers, from a USB stick or the latest release.", || {
        (
            s("Choose the driver package. Before the Ethernet driver is in there is no network: copy \
               PS4-Windows-Drivers-CKS.zip to a USB stick and choose it here."),
            Action::ChoosePackage,
            "Choose the package…",
            1,
        )
    });

    // A restart that is owed comes before anything else: the next step depends on what Windows sees after it.
    if f.restart_pending || f.setup_armed {
        b.step("Restart", false, "", || {
            (
                if f.setup_armed {
                    s("Windows is set to finish turning on CKS while it starts: restart now. It restarts once more by \
                       itself (a black screen for a moment). Do not press Turn on CKS again.")
                } else {
                    s("The last change takes effect after a restart. Restart now, then open the dashboard again for the next step.")
                },
                Action::Restart,
                "Restart now",
                1,
            )
        });
    }

    match f.package {
        Some(Kind::TestSigning) => {
            let sb_off = f.secure_boot == Tri::Off;
            b.step("Secure Boot off", sb_off, "Test-signed drivers load only with Secure Boot off.", || {
                (
                    s("Restart into 42EDK II's UEFI Setup, set sec.secureboot to off, save and start Windows again. \
                       Or use the CKS package, which works with Secure Boot on."),
                    Action::None,
                    "",
                    3,
                )
            });
            b.step("Test-signing", f.test_signing == Tri::On, "Lets Windows load the self-signed drivers.", || {
                (s("Turn on test-signing, then restart."), Action::TestSigning, "Turn on test-signing", 1)
            });
        }
        _ => {
            let sb_on = f.secure_boot == Tri::On;
            b.step("Secure Boot on", sb_on, "The CKS package needs Secure Boot with the 42EDK II keys.", || {
                (
                    s("Restart into 42EDK II's UEFI Setup, set sec.secureboot to on, save and start Windows again."),
                    Action::None,
                    "",
                    3,
                )
            });
            let cks_on = f.cks == Tri::On;
            if (22000..26100).contains(&f.build) && !cks_on {
                b.step("Custom kernel signers", false, "", || {
                    (
                        s("This Windows 11 (before 24H2) cannot turn on custom kernel signers. Update Windows to 24H2, \
                           or use the test-signing package with Secure Boot off."),
                        Action::None,
                        "",
                        3,
                    )
                });
            } else {
                b.step(
                    "Signing policy",
                    cks_on || f.policy_installed,
                    "SiPolicy.p7b on the EFI system partition: it names the project's driver signer.",
                    || (s("Install the signing policy. A restart follows."), Action::Policy, "Install the signing policy", 1),
                );
                if f.build >= 26100 {
                    b.step("Custom kernel signers", cks_on, "", || {
                        (
                            s("Windows 11 24H2 turns custom kernel signers on only through Settings › System › Recovery › \
                               Reset this PC, after the policy is in (tools/cks/README.md)."),
                            Action::None,
                            "",
                            1,
                        )
                    });
                } else {
                    b.step(
                        "Custom kernel signers",
                        cks_on,
                        "Windows 10 has no switch for it: Windows starts once in setup mode to set it, then restarts twice.",
                        || {
                            (
                                s("Turn on custom kernel signers. Windows restarts twice by itself; afterwards open the \
                                   dashboard again. Press it once only."),
                                Action::Cks10,
                                "Turn on CKS",
                                1,
                            )
                        },
                    );
                    b.step(
                        "Keep CKS on",
                        f.keeper == DriverState::Running,
                        "ps4cks: without it Windows turns CKS off again at a later restart.",
                        || {
                            if f.keeper == DriverState::NotInstalled {
                                (s("Install ps4cks, which keeps CKS on. A restart follows."), Action::Keeper, "Install ps4cks", 1)
                            } else {
                                (
                                    s("ps4cks is installed but did not start. Install it again, then restart; if it still does \
                                       not start, send C:\\Windows\\Ps4Cks\\enable.log."),
                                    Action::Keeper,
                                    "Install ps4cks again",
                                    1,
                                )
                            }
                        },
                    );
                }
            }
        }
    }

    b.step(
        "Drivers",
        f.package.is_some() && f.drivers_pending == 0,
        "Graphics, Ethernet, SD and Bluetooth, Wi-Fi.",
        || {
            (
                format!("Install the drivers ({} to install or update). The screen may blink; a restart may follow.", f.drivers_pending),
                Action::InstallDrivers,
                "Install the drivers",
                1,
            )
        },
    );

    let (title, detail, action, button, level) = b.next.unwrap_or_else(|| {
        (s("All set"), s("Windows trusts the drivers and every driver in the package is installed."), Action::None, "", 0)
    });
    Plan { items: b.items, title, detail, action, button, level }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn win10() -> Facts {
        Facts {
            package: Some(Kind::Cks),
            build: 19044,
            secure_boot: Tri::On,
            test_signing: Tri::Off,
            cks: Tri::Off,
            keeper: DriverState::NotInstalled,
            setup_armed: false,
            restart_pending: false,
            policy_installed: false,
            drivers_pending: 5,
        }
    }

    #[test]
    fn win10_in_order() {
        let mut f = win10();
        f.package = None;
        assert_eq!(plan(&f).action, Action::ChoosePackage);
        f.package = Some(Kind::Cks);
        f.secure_boot = Tri::Off;
        let p = plan(&f);
        assert_eq!((p.action, p.level), (Action::None, 3));
        f.secure_boot = Tri::On;
        assert_eq!(plan(&f).action, Action::Policy);
        f.policy_installed = true;
        f.restart_pending = true;
        assert_eq!(plan(&f).action, Action::Restart);
        f.restart_pending = false;
        assert_eq!(plan(&f).action, Action::Cks10);
        f.setup_armed = true;
        assert_eq!(plan(&f).action, Action::Restart);
        f.setup_armed = false;
        f.cks = Tri::On;
        assert_eq!(plan(&f).action, Action::Keeper);
        f.keeper = DriverState::Running;
        assert_eq!(plan(&f).action, Action::InstallDrivers);
        f.drivers_pending = 0;
        let p = plan(&f);
        assert_eq!((p.action, p.level), (Action::None, 0));
        assert!(p.items.iter().all(|i| i.state == State::Done));
    }

    /// CKS already on: never offer to turn it on again (that is what broke the start-up), only the keeper.
    #[test]
    fn cks_on_is_never_turned_on_again() {
        let mut f = win10();
        f.cks = Tri::On;
        for keeper in [DriverState::NotInstalled, DriverState::Stopped, DriverState::Running] {
            f.keeper = keeper;
            assert_ne!(plan(&f).action, Action::Cks10);
            assert_ne!(plan(&f).action, Action::Policy);
        }
    }

    #[test]
    fn windows11() {
        let mut f = win10();
        f.build = 22631;
        let p = plan(&f);
        assert_eq!((p.action, p.level), (Action::None, 3));
        f.build = 26100;
        assert_eq!(plan(&f).action, Action::Policy);
        f.policy_installed = true;
        assert_eq!(plan(&f).action, Action::None);
        f.cks = Tri::On;
        assert_eq!(plan(&f).action, Action::InstallDrivers);
    }

    #[test]
    fn test_signing() {
        let mut f = win10();
        f.package = Some(Kind::TestSigning);
        assert_eq!(plan(&f).level, 3);
        f.secure_boot = Tri::Off;
        assert_eq!(plan(&f).action, Action::TestSigning);
        f.test_signing = Tri::On;
        assert_eq!(plan(&f).action, Action::InstallDrivers);
    }
}
