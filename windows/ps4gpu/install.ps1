# Install ps4gpu (display driver for the PS4 GPU 1002:9923, stage 0: display-only)
# on the PS4's Windows.  Run as Administrator from the package folder (install.cmd
# does that).  Needs test-signing: bcdedit /set testsigning on, then reboot.
# Everything is logged to install.log next to this script.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
Start-Transcript -Path (Join-Path $PSScriptRoot 'install.log') -Force | Out-Null
try {
    $gpu = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_1002&DEV_9923*')
    if (-not $gpu) {
        Write-Host 'No PCI\VEN_1002&DEV_9923 device is present.'
        throw 'nothing to install on'
    }

    # The CKS release comes signed (tools/cks/Sign-Ps4Drivers.ps1): its catalog is next to this script.
    $presigned = Test-Path .\ps4gpu.cat
    if ($presigned) {
        # CKS package: trust its issuer (PS4DrvRoot) and its signer (PS4DrvSign), shipped next to this script
        foreach ($c in @(@('PS4DrvRoot.crt', 'Root'), @('PS4DrvSign.crt', 'TrustedPublisher'))) {
            if (-not (Test-Path ".\$($c[0])")) { throw "missing $($c[0]) next to install.ps1" }
            # certutil: Import-Certificate can fail with "Access is denied" even elevated
            $eap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
            $out = & certutil.exe -f -addstore $c[1] ".\$($c[0])" 2>&1
            $ErrorActionPreference = $eap
            if ($LASTEXITCODE -ne 0) { throw "certutil -addstore $($c[1]) $($c[0]) failed: $out" }
        }
    }
    if (-not $presigned) {
        $subject = 'CN=PS4 UEFI Test'
        $cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object Subject -eq $subject | Select-Object -First 1
        if (-not $cert) {
            $cert = New-SelfSignedCertificate -Subject $subject -Type CodeSigningCert `
                -CertStoreLocation Cert:\LocalMachine\My -KeyExportPolicy NonExportable `
                -HashAlgorithm SHA256 -NotAfter (Get-Date).AddYears(10)
            foreach ($store in 'Root', 'TrustedPublisher') {
                $s = New-Object System.Security.Cryptography.X509Certificates.X509Store($store, 'LocalMachine')
                $s.Open('ReadWrite'); $s.Add($cert); $s.Close()
            }
        }
    }

    # work on a copy on C: (the stick stays untouched)
    $pkg = Join-Path $env:TEMP ('ps4gpu-pkg-' + [guid]::NewGuid())   # a fresh name: nothing planted in advance
    Remove-Item $pkg -Recurse -Force -ErrorAction SilentlyContinue
    New-Item $pkg -ItemType Directory | Out-Null
    Copy-Item .\ps4gpu.sys, .\ps4gpuumd.dll, .\vulkan_radeon.dll, .\bc250d3d_router.dll, .\bc250d3d.dll, .\bc250d3d_radeonsi.dll, .\radeon_icd.x86_64.json, .\bc250d3d_router32.dll, .\bc250d3d_radeonsi32.dll, .\vulkan_radeon32.dll, .\radeon_icd32.json, .\ps4gpu_gl.dll, .\ps4gpu_gl32.dll, .\amdgpu_wddm_d3d11.dll, .\amdgpu_wddm_dxvk.dll, .\amdgpu_wddm_radv_d3d11.dll, .\amdgpu_wddm_d3d11.config, .\amdgpu_wddm_d3d12.dll, .\amdgpu_wddm_vkd3d.dll, .\amdgpu_wddm_radv_d3d12.dll, .\amdgpu_wddm_d3d1132.dll, .\amdgpu_wddm_dxvk32.dll, .\amdgpu_wddm_radv_d3d1132.dll, .\amdgpu_wddm_d3d1132.config, .\ps4gpu.inf, .\ps4hda.inf $pkg
    Get-ChildItem -Path . -Filter 'liverpool_*.bin' -ErrorAction SilentlyContinue | Copy-Item -Destination $pkg

    # Keep existing packages available for rollback, including on a no-op reinstall.
    # The boot-loop guard counts starts nobody confirmed and refuses the third.  An install
    # is a deliberate new attempt: give it a fresh count.  The rest of the driver's state is
    # left alone (it is a transaction store; removing parts of it stops the driver loading).
    $state = 'HKLM:\SYSTEM\CurrentControlSet\Services\ps4gpu\SharedState\StateV2\Generations'
    if (Test-Path $state) {
        foreach ($generation in Get-ChildItem $state) {
            $data = Join-Path $generation.PSPath 'Data'
            $count = (Get-ItemProperty $data -Name UnconfirmedStarts -ErrorAction SilentlyContinue).UnconfirmedStarts
            if ($null -ne $count) {
                Write-Host "boot-loop guard: UnconfirmedStarts was $count, reset"
                Remove-ItemProperty $data -Name UnconfirmedStarts -ErrorAction Continue
            }
            # An armed full WDDM table (set-stage 8) does not survive an install: the first load of a new
            # package is always the display-only table.
            if ($null -ne (Get-ItemProperty $data -Name Ps4GpuFullTableArm -ErrorAction SilentlyContinue).Ps4GpuFullTableArm) {
                Write-Host 'full WDDM table was armed: disarmed'
                Remove-ItemProperty $data -Name Ps4GpuFullTableArm -ErrorAction Continue
            }
        }
    }

    # No router route logs in a release package: an earlier package's RouteLogDirectory values are removed (the
    # INF no longer writes them), so no D3D process writes into C:\ps4gpu-route any more.
    foreach ($router in 'HKLM:\SOFTWARE\amdgpu-wddm\DesktopRouter', 'HKLM:\SOFTWARE\amdgpu-wddm\AppRouter') {
        if ($null -ne (Get-ItemProperty $router -Name RouteLogDirectory -ErrorAction SilentlyContinue).RouteLogDirectory) {
            Remove-ItemProperty $router -Name RouteLogDirectory -ErrorAction Continue
        }
    }
    $cat = Join-Path $pkg 'ps4gpu.cat'
    if ($presigned) {
        Copy-Item .\ps4gpu.cat $cat
    } else {
        Set-AuthenticodeSignature -FilePath "$pkg\ps4gpu.sys" -Certificate $cert -HashAlgorithm SHA256
        Set-AuthenticodeSignature -FilePath "$pkg\ps4gpuumd.dll" -Certificate $cert -HashAlgorithm SHA256
        Set-AuthenticodeSignature -FilePath "$pkg\vulkan_radeon.dll" -Certificate $cert -HashAlgorithm SHA256
        foreach ($umd in 'bc250d3d_router.dll', 'bc250d3d.dll', 'bc250d3d_radeonsi.dll', 'bc250d3d_router32.dll', 'bc250d3d_radeonsi32.dll', 'vulkan_radeon32.dll', 'ps4gpu_gl.dll', 'ps4gpu_gl32.dll') {
            Set-AuthenticodeSignature -FilePath "$pkg\$umd" -Certificate $cert -HashAlgorithm SHA256 | Out-Null
        }
        New-FileCatalog -Path $pkg -CatalogFilePath $cat -CatalogVersion 2.0 | Out-Null
        if (-not (Test-Path -LiteralPath $cat)) { throw "catalog not created: $cat" }
        Set-AuthenticodeSignature -FilePath $cat -Certificate $cert -HashAlgorithm SHA256
    }

    $inf = Join-Path $pkg 'ps4gpu.inf'
    pnputil /add-driver $inf /install
    $pnputil = $LASTEXITCODE
    Write-Host "pnputil exit code $pnputil"

    # The compositor keeps the user-mode driver it loaded: a device restart gives it a new device on the old DLL
    # image, so a fix in the D3D driver was not in dwm.exe until something else restarted it (2026-12-05: a
    # surface leak "fixed" three times before the fix ever ran there). winlogon starts a new one at once; the
    # screen blinks.
    Get-Process dwm -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Write-Host "dwm.exe restarted for the new user-mode driver"

    # HDMI audio: the extension INF that gives the GPU's HD Audio controller its MSI (ps4hda.inf says why).
    # Not fatal: the display driver is what this script is for.
    pnputil /add-driver (Join-Path $pkg 'ps4hda.inf') /install
    Write-Host "pnputil (ps4hda.inf) exit code $LASTEXITCODE"
    $hda = (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'PCI\VEN_1002&DEV_9921*' }).InstanceId
    if ($hda) { pnputil /restart-device "$hda" | Out-Null }

    # A test-signed package ranks below the inbox Basic Display driver, so
    # Windows keeps that one: force ours onto the GPU (= "Have Disk").
    Add-Type -Namespace Ps4 -Name NewDev -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("newdev.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
public static extern bool UpdateDriverForPlugAndPlayDevices(System.IntPtr hwnd, string hardwareId, string infPath, uint flags, out bool reboot);
'@
    $ids = @($gpu | ForEach-Object { (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_HardwareIds).Data } |
        Where-Object { $_ -match '^PCI\\VEN_1002&DEV_9923&SUBSYS_[0-9A-F]{8}$' } | Select-Object -Unique)
    if (-not $ids) { $ids = @('PCI\VEN_1002&DEV_9923&SUBSYS_99231002') }
    $forced = $false
    foreach ($id in $ids) {
        $reboot = $false
        $ok = [Ps4.NewDev]::UpdateDriverForPlugAndPlayDevices([System.IntPtr]::Zero, $id, $inf, 1, [ref]$reboot)
        $err = [System.Runtime.InteropServices.Marshal]::GetLastWin32Error()
        Write-Host ("force install on {0}: ok={1} error=0x{2:X8} reboot={3}" -f $id, $ok, $err, $reboot)
        if ($ok) { $forced = $true }
    }
    if ($pnputil -ne 0 -or -not $forced) {
        # the reason is only in the SetupAPI log
        Write-Host '---- setupapi.dev.log (tail) ----'
        Get-Content "$env:windir\INF\setupapi.dev.log" -Tail 120 | ForEach-Object { Write-Host $_ }
    }
    Write-Host '---- display adapters ----'
    Get-PnpDevice -Class Display | Format-Table -AutoSize Status, FriendlyName, InstanceId | Out-String -Width 300 | Write-Host
    Get-PnpDevice -Class Display | ForEach-Object { Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_ProblemCode, DEVPKEY_Device_ProblemStatus, DEVPKEY_Device_DriverVersion, DEVPKEY_Device_DriverInfPath -ErrorAction SilentlyContinue } |
        Format-Table -AutoSize InstanceId, KeyName, Data | Out-String -Width 300 | Write-Host
    Write-Host 'The driver logs to the console UART (lines starting with "ps4gpu: ").'
    Write-Host 'If the screen stays black: start Windows in Safe Mode (Basic Display) and run uninstall.cmd.'
} catch {
    Write-Host "FAILED: $_"
    Write-Host $_.ScriptStackTrace
} finally {
    Stop-Transcript | Out-Null
}
