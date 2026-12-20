# Explicitly arm one experimental TX attempt on the recoverable PS4 installation.
# The registry arm is volatile, not persisted across a cold reboot.
# Do not run twice in the same boot. Do not disable/uninstall after publication.
$ErrorActionPreference = 'Stop'
$d = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_104D&DEV_90D8&SUBSYS_90DF104D&REV_00*')
if ($d.Count -ne 1 -or $d[0].Status -ne 'OK') { throw 'TX diagnostic device not ready' }
$svc = (Get-PnpDeviceProperty -InstanceId $d[0].InstanceId -KeyName DEVPKEY_Device_Service).Data
if ($svc -ne 'ps4mtstxprobe') { throw "Wrong driver ($svc); do not arm" }
$glue = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_104D&DEV_90DB*')
if ($glue.Count -ne 1 -or $glue[0].Status -ne 'OK') { throw 'Glue device not ready' }
$base = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Services\ps4mtstxprobe\Parameters', $true)
if (-not $base) { throw 'Missing diagnostic service key' }
try {
    # Delete an old key first, so CreateSubKey cannot reopen a persistent key.
    $base.DeleteSubKeyTree('LiveArm', $false)
    $key = $base.CreateSubKey('LiveArm', [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree, [Microsoft.Win32.RegistryOptions]::Volatile)
    try {
        $key.SetValue('RunTxOnce', 1, [Microsoft.Win32.RegistryValueKind]::DWord)
        Write-Host 'TX test armed for this boot. Do not restart again after publication.'
        & pnputil.exe /restart-device "$($d[0].InstanceId)"
        if ($LASTEXITCODE -ne 0) { throw "Device restart failed ($LASTEXITCODE)" }
    } finally {
        $key.SetValue('RunTxOnce', 0, [Microsoft.Win32.RegistryValueKind]::DWord)
        $key.Dispose()
    }
} finally {
    $base.Dispose()
}
