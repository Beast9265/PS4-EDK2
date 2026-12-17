# PS4 GPU driver

## Build

Needs: clang-cl / lld-link (LLVM), python3, the WDK and SDK NuGet packages 10.0.26100.0
unpacked in `~/dev/wdk` (see `../README.md`), and an upstream checkout:

```sh
git clone https://github.com/D-Ogi/amdgpu-wddm ~/dev/ref/amdgpu-wddm
./build.sh --apply      # once: creates branch ps4 = d58af2be + patches/ps4-liverpool.patch
./build.sh              # out/ps4gpu.sys, out/package/
```

`build.sh` refuses to build unless the checkout is on branch `ps4`, based on
`d58af2be`, clean, and identical to the patch in this directory. After changing
the port in the upstream checkout (commit there, never push), run
`./build.sh --patch` to regenerate the patch. `AMDGPU_WDDM` and `WDK` override the
two locations.

Release builds (the signed package) leave out every debug and test path. Defining
`PS4GPU_DEBUG_ESCAPES` (add `-DPS4GPU_DEBUG_ESCAPES` to the kernel flags in
`build.sh`) brings back the raw UVD job escape, the registry switches
`Ps4GpuInjectGfxHang`, `Ps4GpuInjectPagingHang`, `Ps4GpuVramLimitMB`,
`Ps4GpuPerfLog`, `Ps4GpuPictureDump`, `Ps4GpuPictureNow`, the UVD ring test and
diagnostic bits of `Ps4GpuUvd` (release builds take only 0 or 1), and `GuardLog`
(kernel log and console UART). Never sign or ship such a build. The router writes
no route logs: the INF sets no `RouteLogDirectory`, and `install.ps1` removes
one left behind by an earlier package.

The driver reads GPU microcode from the PS4F ACPI table provided by the
firmware at boot. The build does not require separate microcode files.
If the table is unavailable, the driver looks for `liverpool_*.bin` in
its installation directory. The build copies any files supplied via `FW`
into `out/package/` for local use.

## Install

1. Test signing on, once: `bcdedit /set testsigning on`, reboot.
2. Copy `out/package/` to the PS4 and double-click `install.cmd`. It signs the
   driver with the same self-made test certificate as `ps4gbe`, adds the package
   and forces it onto the GPU (a test-signed package ranks below the inbox Basic
   Display driver). Everything it does is in `install.log` next to it.

The driver logs to the console UART through the hypervisor (`VMMCALL 'PS4L'`),
every line prefixed `ps4gpu: `. A good start ends with
`ps4gpu: liverpool: started, display-only, no register written`, and about a
minute into the desktop `ps4gpu: liverpool: presents for 60 s, confirming this start`.

`uninstall.cmd` removes the package and the service; the GPU goes back to Basic
Display. Reboot afterwards, and install again only after that reboot.

## If the screen stays black

Upstream's boot-loop guard is active on this image, in its strict form:

- Every device start is counted in the registry and flushed to disk **before**
  anything else happens. A start that cannot record its count is refused.
- The driver confirms a start itself, once presents have been arriving for 60
  seconds. A confirmed start clears the count.
- With two unconfirmed starts on record the driver refuses to start
  (`ps4gpu: guard: 2 starts nobody confirmed, refusing to start`) and Windows uses
  Basic Display again. So a start that crashes or hangs the machine costs at most
  two boots.
- The other side of that rule: two sessions in a row that end before their 60
  seconds are up (shut down right after the desktop appears) also leave two
  unconfirmed starts. Re-run `install.cmd` to reset the count.

What the guard cannot see is a driver that runs fine while the picture is gone.
For that, and for anything else:

1. Start Windows in Safe Mode (after two failed starts Windows offers Automatic Repair:
   *Advanced options → Startup Settings → Safe Mode*). Basic Display draws the desktop.
2. Run `uninstall.cmd`, reboot.

Re-running `install.cmd` resets the guard's count (an install is a deliberate new
attempt). If the driver refuses to load after its version string or the upstream
base changed (`ps4gpu: state: initialization failed 0xC0000059`), run
`uninstall.cmd`, reboot, install again: the driver keeps a persistent state store
under its service key that is bound to both.

One refusal is ours and deliberate: if Windows assigned a line (not message)
interrupt and the previous owner left the GPU's interrupt controller enabled, the
start fails with `the GPU interrupt controller is enabled on a line interrupt
nobody acknowledges`, because acknowledging is a register write and an
unacknowledged level interrupt is a storm. Basic Display stays. The log line
before it shows the registers; `-DLIVERPOOL_ALLOW_LINE_IH=1` in `build.sh`'s
`FLAGS` overrides it.

### Licenses of what stage 1 is built from

The Linux files followed (`gmc_v7_0.c`, `cik_ih.c`, `gfx_v7_0.c`, `cik_sdma.c`,
`cik.c`, `amdgpu_ucode.h`, `cikd.h`, the `asic_reg` headers, `clearstate_ci.h`)
are MIT-licensed AMD code. `liverpool_clearstate.h` in the patch is a verbatim copy
of `clearstate_defs.h` + `clearstate_ci.h` with their notices; the rest is written
for this driver from those files' sequences and register values, with the source
function named at each step. Nothing was taken from the GPL-only PS4 files
(`liverpool_smu.c`, `ps4_samu_vm.c`); the SAMU address space they set up is not
part of stage 1. AMD GPU microcode is not included in this repository.

## License

`crt.c`, `prefix.h`, `checkpe.py`, `build.sh` and the scripts in this directory are
ours (GPL-2.0, like the rest of `windows/`).

The patch, and every `ps4gpu.sys` built from it, is a modified copy of
amdgpu-wddm and is under upstream's license, the **PolyForm Noncommercial License
1.0.0** (<https://polyformproject.org/licenses/noncommercial/1.0.0>):
noncommercial use only. Upstream's required notices, which must travel with every
copy of any part of that software, modified or not (`build.sh` also puts them into
`out/package/NOTICE.txt`):

> Required Notice: Copyright (c) 2026 D-Ogi. Licensed under the PolyForm Noncommercial License 1.0.0 (https://polyformproject.org/licenses/noncommercial/1.0.0).

> Required Notice: Unofficial community project, not affiliated with or endorsed by AMD, ASRock or Microsoft. Genuine releases are published only by D-Ogi, as source code with signed checksums (see SECURITY.md). Tester pre-releases are binary zips published by D-Ogi on the GitHub releases page of D-Ogi/amdgpu-wddm, with their SHA256 in the release notes and in manifest.json. A binary obtained anywhere else does not come from this project.

`ps4gpu.sys` is **not** a release of that project and does not come from D-Ogi.
Third-party code inside amdgpu-wddm (AMD's MIT-licensed sources and tables, see
its `THIRD-PARTY.md`) keeps its own licenses.
