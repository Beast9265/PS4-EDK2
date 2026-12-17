# Windows drivers for PS4 hardware

Built on Linux with clang-cl + lld-link against the WDK/SDK NuGet packages
(`Microsoft.Windows.WDK.x64`, `Microsoft.Windows.SDK.CPP` 10.0.26100.x, unpacked
into `~/dev/wdk`, then `python3 tools/wdk-fixcase.py <include dirs>` once for
the case-sensitive file system).

For installation, see the [Windows guide](../docs/windows-install.md) or the [Japanese guide](../docs/ja/windows-install.md).

| Directory | Driver | Distribution |
|---|---|---|
| ps4gbe | Wired Ethernet | Drivers ZIP |
| ps4sdio | SD host and Bluetooth | Drivers ZIP |
| ps4wdi | Windows 10 Wi-Fi | Drivers ZIP |
| ps4wlan | Windows 11 Wi-Fi | Drivers ZIP |
| [ps4gpu](ps4gpu/README.md) | Graphics and HDMI audio | Drivers ZIP |
| ps4cks | Keeps custom kernel signers on (Windows 10) | CKS ZIP |
| [dashboard](dashboard/README.md) | 42EDK II Dashboard: setup and updates | `42EDK2-Dashboard.exe` in the release |
