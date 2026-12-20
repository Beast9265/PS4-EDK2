# Terminal measurement on a running M9 adapter. Use locally, not over Ethernet.
# The adapter will disconnect and cannot be used again until a cold boot.
$ErrorActionPreference = 'Stop'
$owner = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_104D&DEV_90D8&SUBSYS_90DF104D&REV_00*')
$front = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'ROOT\PS4MTSNET\*')
if ($owner.Count -ne 1 -or $front.Count -ne 1 -or $owner[0].Status -ne 'OK' -or $front[0].Status -ne 'OK') {
    throw 'Expected one working M9 physical and root device'
}
foreach ($d in @($owner[0],$front[0])) {
    $version = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_DriverVersion).Data
    if ($version -ne '1.0.0.17') { throw "Wrong driver version: $version" }
}
if ((Get-PnpDeviceProperty -InstanceId $owner[0].InstanceId -KeyName DEVPKEY_Device_Service).Data -ne 'ps4mtstxprobe' -or
    (Get-PnpDeviceProperty -InstanceId $front[0].InstanceId -KeyName DEVPKEY_Device_Service).Data -ne 'ps4mtsnet') {
    throw 'Wrong service'
}
$adapters = @(Get-NetAdapter | Where-Object { $_.InterfaceDescription -eq 'PS4 Baikal MTS Ethernet' -and $_.Status -eq 'Up' })
if ($adapters.Count -ne 1) { throw 'M9 Ethernet must be Up to test stop' }
$svc = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Services\ps4mtsnet', $true)
if (-not $svc) { throw 'Missing service registry key (run as Administrator)' }
try {
    $base = $svc.CreateSubKey('Parameters')
    try {
        $previous = $base.OpenSubKey('StopArm')
        if ($previous) {
            try { if ($previous.GetValue('RunStopAttempted',0) -eq 1) { throw 'Stop already attempted this boot; cold shutdown required' } }
            finally { $previous.Dispose() }
        }
        $base.DeleteSubKeyTree('StopArm',$false)
        $key = $base.CreateSubKey('StopArm',[Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,[Microsoft.Win32.RegistryOptions]::Volatile)
        try {
            $key.SetValue('RunStopAttempted',1,[Microsoft.Win32.RegistryValueKind]::DWord)
            $since = Get-Date
            $key.SetValue('RunStopOnce',1,[Microsoft.Win32.RegistryValueKind]::DWord)
            Write-Host 'M9 terminal stop requested; Ethernet will disconnect. Do not restart or disable the device.'
            $found = $false
            for ($i=0; $i -lt 30; $i++) {
                Start-Sleep -Seconds 1
                $events = Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=$since} -ErrorAction SilentlyContinue
                foreach ($event in $events) {
                    if ($event.ToXml() -match '3053544[dD]35000000([0-9a-fA-F]{8})') {
                        $h = $Matches[1]
                        $status = [Convert]::ToUInt32($h.Substring(6,2)+$h.Substring(4,2)+$h.Substring(2,2)+$h.Substring(0,2),16)
                        Write-Host ('Stop IOCTL status: 0x{0:X8}' -f $status)
                        $found = $true
                        break
                    }
                }
                if ($found) { break }
            }
            if (-not $found) { Write-Warning 'No completion event within 30s. Do not retry; collect the report.' }
            Get-NetAdapter -IncludeHidden | Where-Object InterfaceDescription -eq 'PS4 Baikal MTS Ethernet' | Format-Table Name,Status,LinkSpeed
            Write-Host 'Collect mts-probe.txt now. After collecting, fully shut down. No sleep, restart, disable or re-arm.'
        } finally {
            $key.SetValue('RunStopOnce',0,[Microsoft.Win32.RegistryValueKind]::DWord)
            $key.Dispose()
        }
    } finally { $base.Dispose() }
} finally { $svc.Dispose() }
