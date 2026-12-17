# CKS release: drivers without test-signing

The CKS release of the PS4 Windows drivers loads with **Secure Boot on** and **test-signing off**.
It uses Windows *custom kernel signers*: a code integrity policy (`SiPolicy.p7b`) signed with the
firmware's KEK trusts drivers signed by the project's own driver CA.
The test-signing release is still built as before.

> [!WARNING]
> A wrong policy can stop Windows from booting. Ship and test an `-Audit` policy first.
> Recovery: UEFI Setup → `sec.secureboot` off → boot → delete `\EFI\Microsoft\Boot\SiPolicy.p7b`.

## Keys

`tools/mk-secureboot-keys.sh` makes them once (see the script header):

| File | Role | Where the private key lives |
| --- | --- | --- |
| `PS4PK.crt` | Platform key, enrolled by the firmware | Offline |
| `PS4KEK.crt` | KEK, enrolled by the firmware; signs `SiPolicy.p7b` | Offline |
| `PS4DrvRoot.crt` | Driver root CA, the CKS signer in the policy | Offline |
| `PS4DrvSign.crt` | Signs `.sys`, `.dll` and `.cat` | `private/PS4DrvSign.pfx` on the signing machine |

The KEK is only needed when the policy changes. Make its PFX on the offline machine and delete it after use:

```bash
openssl pkcs12 -export -inkey private/PS4KEK.key -in <(openssl x509 -inform DER -in PS4KEK.crt) \
  -keypbe AES-256-CBC -certpbe AES-256-CBC -macalg sha256 -out private/PS4KEK.pfx
```

On the Windows signing machine, add `PS4DrvRoot.crt` to *Current User → Trusted Root Certification Authorities*
once, so `Set-AuthenticodeSignature` can build the chain.

## Release steps (Windows signing machine)

1. Build the firmware with the new keys (`PS4KEK.crt` is in the KEK list of the FDF).
2. Policy, when it changes (raise `-Version` every time):
   `.\New-Ps4SiPolicy.ps1 -KeyDir <SecureBootKeys> -KekPfx <PS4KEK.pfx> [-Audit] -Version 1.0.0.0`
3. Copy the driver folders of the release to a new folder and sign them:
   `.\Sign-Ps4Drivers.ps1 -Release <folder> -Pfx <PS4DrvSign.pfx> [-TimestampServer <url>]`
4. Add `SiPolicy.p7b` and `Install-Ps4SiPolicy.ps1` to the CKS ZIP.

## GitHub Actions

The `windows-drivers` job in `.github/workflows/build.yml` builds and signs the drivers on a GitHub-hosted Windows runner (a fresh VM every run).
It runs for tags once the repository variable `CKS_RELEASE` is `true`, and by hand with the `cks` input.
Only the signing certificate goes to CI. PK, KEK and PS4DrvRoot keys stay offline.

| Kind | Name | Value |
| --- | --- | --- |
| Secret | `PS4_SIGN_PFX_B64` | `base64 < private/PS4DrvSign.pfx` |
| Secret | `PS4_SIGN_PFX_PASSWORD` | The PFX passphrase |
| Variable | `CKS_RELEASE` | `true` |
| File in the repository | `tools/cks/SiPolicy.p7b` | From `New-Ps4SiPolicy.ps1` (signed, public) |
| File in the repository | `Ps4Pkg/SecureBootKeys/PS4*.crt` | Certificates only (public) |

## On the PS4

1. Firmware with the new keys, `sec.secureboot` on.
2. Windows 10/11 Pro or later.
3. `cks\\Install-Ps4SiPolicy.ps1` as Administrator, reboot.
4. Turn Custom Kernel Signers on (this is what makes `CodeIntegrity-AllowConfigurablePolicy-CustomKernelSigners`
   licensed, so the kernel honours the policy):
   - **Windows 11 24H2 or later** (with the April 2026 update): use Microsoft's supported method
     (deploy the policy, then *Reset this PC*). CKS will not turn on on a running system without the reset.
   - **Windows 10**: run `ps4cks\\enable.cmd` (unofficial). It registers `ps4cks.sys`, a CKS-signed
     boot-start driver, and sets the product policy in setup mode across one reboot. See **Windows 10** below.
5. Each driver's `install.cmd`: it finds the signed catalog and installs without test-signing.
   Check first with `ps4cks\\Check-Ps4Cks.ps1`.

## Windows 10 (unofficial CKS)

Microsoft supports CKS on Windows 11 24H2+ only. Windows 10 has no supported way to license it, so the
`ps4cks` folder uses the method of Geoff Chappell's notes, HyperSine/Windows10-CustomKernelSigners and
valinet/ssde (MIT): set `CodeIntegrity-AllowConfigurablePolicy-CustomKernelSigners` to 1 in the `ProductPolicy`
value (writable only in setup mode), and keep a boot-start driver (`ps4cks.sys`) that writes it back whenever
the license service drops it. `ps4cks.sys` is itself CKS-signed by `PS4DrvSign`, so it loads only once the
policy and Secure Boot are in place; it has no device object or IOCTL.

Steps (as Administrator), after `Install-Ps4SiPolicy.ps1` and a reboot:

1. `ps4cks\\enable.cmd` → registers `ps4cks` (boot start), arms setup mode, reboots.
2. The next boot runs in setup mode (brief black screen), sets the value, leaves setup mode and reboots again.
3. `ps4cks\\Check-Ps4Cks.ps1` should show `KernelLicensed = 1` and `Ps4CksState = Running (Boot)`.
   It can take more than one try on some machines (see valinet/ssde's notes); rerun `enable.cmd` if so.
4. Install the drivers. Log: `%SystemRoot%\\Ps4Cks\\enable.log`.

`ps4cks\\Enable-Ps4Cks.ps1 -Undo` removes the keeper; CKS then turns off within two reboots.

## Not verified yet

- Whether the boot manager accepts an RSA 4096 KEK signature on `SiPolicy.p7b` (fallback: `KEK_BITS=2048`).
- Whether the single-policy conversion in `New-Ps4SiPolicy.ps1` is accepted as-is on current Windows 11 builds.
- That the CKS state survives on the PS4, whose UEFI variables do not persist (the keys are enrolled again at every boot).
