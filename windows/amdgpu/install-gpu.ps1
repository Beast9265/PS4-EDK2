# Install AMD's display driver (patched INF) for the PS4 GPU 1002:9923.
# Needs test-signing.  Logs to install-gpu.log next to this script.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
Start-Transcript -Path (Join-Path $PSScriptRoot 'install-gpu.log') -Force | Out-Null
try {
    $subject = 'CN=PS4 UEFI Test'
    $cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object Subject -eq $subject | Select-Object -First 1
    if (-not $cert) { throw 'run the ps4gbe install once first (it creates the test certificate)' }

    $pkg = Join-Path $env:TEMP ('ps4-amdgpu-pkg-' + [guid]::NewGuid())   # a fresh name: nothing planted in advance
    Write-Host "copying the package to $pkg ..."
    Remove-Item $pkg -Recurse -Force -ErrorAction SilentlyContinue
    Copy-Item .\WT6A_INF $pkg -Recurse

    Write-Host 'catalog (this takes a while) ...'
    $cat = Join-Path $pkg 'ps4amd.cat'
    New-FileCatalog -Path $pkg -CatalogFilePath $cat -CatalogVersion 2.0 | Out-Null
    if (-not (Test-Path -LiteralPath $cat)) { throw "catalog not created: $cat" }
    Set-AuthenticodeSignature -FilePath $cat -Certificate $cert -HashAlgorithm SHA256

    pnputil /add-driver (Join-Path $pkg 'U0382934.inf') /install
    Write-Host "pnputil exit code $LASTEXITCODE"

    # A test-signed package ranks below the inbox Basic Display driver, so
    # Windows keeps that one: force ours onto the GPU (= "Have Disk").
    Add-Type -Namespace Ps4 -Name NewDev -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("newdev.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
public static extern bool UpdateDriverForPlugAndPlayDevices(System.IntPtr hwnd, string hardwareId, string infPath, uint flags, out bool reboot);
'@
    $reboot = $false
    $ok = [Ps4.NewDev]::UpdateDriverForPlugAndPlayDevices([System.IntPtr]::Zero, 'PCI\VEN_1002&DEV_9923&SUBSYS_99231002', (Join-Path $pkg 'U0382934.inf'), 1, [ref]$reboot)
    $err = [System.Runtime.InteropServices.Marshal]::GetLastWin32Error()
    Write-Host ("force install: ok={0} error=0x{1:X8} reboot={2}" -f $ok, $err, $reboot)
    if ($LASTEXITCODE -ne 0) {
        Write-Host '---- setupapi.dev.log (tail) ----'
        Get-Content "$env:windir\INF\setupapi.dev.log" -Tail 120 | ForEach-Object { Write-Host $_ }
    }
    Write-Host '---- display adapters ----'
    Get-PnpDevice -Class Display | Format-Table -AutoSize Status,FriendlyName,InstanceId | Out-String -Width 300 | Write-Host
    Get-PnpDevice -Class Display | ForEach-Object { Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_ProblemCode,DEVPKEY_Device_DriverVersion -ErrorAction SilentlyContinue } |
        Format-Table -AutoSize InstanceId,KeyName,Data | Out-String -Width 300 | Write-Host
} catch {
    Write-Host "FAILED: $_"
} finally {
    Stop-Transcript | Out-Null
}
