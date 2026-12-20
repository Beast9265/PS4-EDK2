# SPDX-License-Identifier: GPL-2.0-only
# One experimental automatic START after a measured M9 stop and a full power-off.
# No driver install, certificate change, permanent autostart or DMA release.
[CmdletBinding()]
param([switch]$ConfirmColdBoot,[switch]$Cancel,[switch]$SelfTest)
$ErrorActionPreference = 'Stop'
$taskName = 'PS4 MTS Next Cold Boot Test'
$stateKey = 'HKLM:\SOFTWARE\PS4MTS\NextBootTest'
function Get-MtsValues([string]$hex,[int]$stage,[int]$count) {
    $hex = $hex -replace '\s',''
    $marker = '3053544D' + ('{0:X2}000000' -f $stage)
    $at = $hex.IndexOf($marker,[StringComparison]::OrdinalIgnoreCase)
    if ($at -lt 0 -or $hex.Length -lt $at+16+8*$count) { return }
    for ($j=0;$j -lt $count;$j++) {
        $h = $hex.Substring($at+16+8*$j,8)
        [Convert]::ToUInt32($h.Substring(6,2)+$h.Substring(4,2)+$h.Substring(2,2)+$h.Substring(0,2),16)
    }
}
function Test-MtsEvidence($records) {
    foreach ($stage in 46,50,51,52,53) { if (-not $records.ContainsKey($stage)) { return $false } }
    $a=$records[46].Values; $b=$records[50].Values; $c=$records[51].Values; $d=$records[52].Values; $e=$records[53].Values
    foreach ($stage in 46,50,51,52) {
        if ($records[$stage].Id -ge $records[53].Id -or
            [Math]::Abs(($records[$stage].Time-$records[53].Time).TotalSeconds) -gt 10) { return $false }
    }
    if ($records.ContainsKey(44) -and $records[44].Id -gt $records[53].Id) { return $false }
    return ($a[0] -eq 9 -and $a[1] -eq 0 -and $a[2] -eq $a[3] -and
        $b[0] -eq 0 -and $b[2] -eq 0 -and $b[3] -eq 0 -and $b[4] -eq 0 -and $b[5] -eq 0 -and $b[6] -eq 8 -and
        $c[0] -eq 0 -and $c[1] -eq 256 -and $c[2] -eq 256 -and $c[3] -eq 1 -and $c[4] -eq 1 -and $c[5] -eq 1 -and
        $c[6] -eq 0x007ffffa -and $d[0] -eq 0 -and $d[5] -eq $d[6] -and $d[5] -eq $a[2] -and $e[0] -eq 0)
}
# This script block is embedded directly into the Task Scheduler definition.
# At SYSTEM startup it never loads a script from Downloads, USB or a user-writable directory.
$bootAction = {
    $ErrorActionPreference='Stop'
    $taskName='PS4 MTS Next Cold Boot Test'
    $stateKey='HKLM:\SOFTWARE\PS4MTS\NextBootTest'
    try {
        # Disable first; no automatic retry even if an operation fails.
        Disable-ScheduledTask -TaskName $taskName -TaskPath '\' | Out-Null
        $state=Get-ItemProperty -LiteralPath $stateKey
        if ($state.Status -ne 'Pending' -or $state.RequestId -ne '__REQUEST__') { throw 'Request missing, consumed or replaced' }
        Set-ItemProperty -LiteralPath $stateKey -Name Status -Value 'Consumed'
        $nowBoot=(Get-CimInstance Win32_OperatingSystem).LastBootUpTime.ToUniversalTime().Ticks
        if ($nowBoot -le [long]$state.PreparedBoot) { throw 'Not a new Windows boot' }
        $timer=[Diagnostics.Stopwatch]::StartNew()
        do {
            $owner=@(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_104D&DEV_90D8&SUBSYS_90DF104D&REV_00*')
            $glue=@(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_104D&DEV_90DB&SUBSYS_90DF104D&REV_00*')
            $root=@(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'ROOT\PS4MTSNET\*')
            if ($owner.Count -eq 1 -and $glue.Count -eq 1 -and $root.Count -eq 1 -and
                $owner[0].Status -eq 'OK' -and $glue[0].Status -eq 'OK') { break }
            Start-Sleep -Seconds 2
        } while ($timer.Elapsed.TotalSeconds -lt 60)
        if ($owner.Count -ne 1 -or $glue.Count -ne 1 -or $root.Count -ne 1 -or
            $owner[0].Status -ne 'OK' -or $glue[0].Status -ne 'OK') { throw 'PnP devices not ready' }
        foreach ($pair in @(@($owner[0],'ps4mtstxprobe','1.0.0.17'),@($glue[0],'ps4mtsglue','1.0.0.2'),@($root[0],'ps4mtsnet','1.0.0.17'))) {
            if ((Get-PnpDeviceProperty -InstanceId $pair[0].InstanceId -KeyName DEVPKEY_Device_Service).Data -ne $pair[1] -or
                (Get-PnpDeviceProperty -InstanceId $pair[0].InstanceId -KeyName DEVPKEY_Device_DriverVersion).Data -ne $pair[2]) { throw 'Unexpected driver service or version' }
        }
        $problem=(Get-PnpDeviceProperty -InstanceId $root[0].InstanceId -KeyName DEVPKEY_Device_ProblemCode).Data
        if ($problem -ne 10) { throw "Root device not in expected unarmed Code 10 state ($problem); no PCI restart" }
        $oldArm=Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Services\ps4mtstxprobe\Parameters\LiveArm' -ErrorAction SilentlyContinue
        if ($oldArm -and $oldArm.RunLiveAttempted -eq 1) { throw 'Already armed in this boot' }
        Set-ItemProperty -LiteralPath $stateKey -Name Status -Value 'Arming owner'
        & {
            # Explicitly arm one experimental live NDIS attempt on the recoverable PS4 installation.
            # The registry arm is volatile, not persisted across a cold reboot.
            # Do not run twice in the same boot. Do not disable/uninstall after publication.
            $ErrorActionPreference = 'Stop'
            $d = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_104D&DEV_90D8&SUBSYS_90DF104D&REV_00*')
            if ($d.Count -ne 1 -or $d[0].Status -ne 'OK') { throw 'MTS hardware owner not ready' }
            $svc = (Get-PnpDeviceProperty -InstanceId $d[0].InstanceId -KeyName DEVPKEY_Device_Service).Data
            if ($svc -ne 'ps4mtstxprobe') { throw "Wrong driver ($svc); do not arm" }
            $version = (Get-PnpDeviceProperty -InstanceId $d[0].InstanceId -KeyName DEVPKEY_Device_DriverVersion).Data
            if ($version -ne '1.0.0.17') { throw "Wrong diagnostic version ($version); install M9 first" }
            $glue = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_104D&DEV_90DB*')
            if ($glue.Count -ne 1 -or $glue[0].Status -ne 'OK') { throw 'Glue device not ready' }
            $base = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Services\ps4mtstxprobe\Parameters', $true)
            if (-not $base) { throw 'Missing diagnostic service key' }
            try {
                # Delete an old key first, so CreateSubKey cannot reopen a persistent key.
                $previous = $base.OpenSubKey('LiveArm')
                if ($previous) {
                    try { if ($previous.GetValue('RunLiveAttempted', 0) -eq 1) { throw 'M9 already attempted this boot. Cold shutdown required.' } }
                    finally { $previous.Dispose() }
                }
                $base.DeleteSubKeyTree('LiveArm', $false)
                $key = $base.CreateSubKey('LiveArm', [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree, [Microsoft.Win32.RegistryOptions]::Volatile)
                try {
                    $key.SetValue('RunLiveAttempted', 1, [Microsoft.Win32.RegistryValueKind]::DWord)
                    $key.SetValue('RunTxOnce', 3, [Microsoft.Win32.RegistryValueKind]::DWord)
                    Write-Host 'Live NDIS hardware owner armed for this boot. Do not restart again after publication.'
                    & "$env:SystemRoot\System32\pnputil.exe" /restart-device "$($d[0].InstanceId)"
                    if ($LASTEXITCODE -ne 0) { throw "Device restart failed ($LASTEXITCODE)" }
                    Write-Host 'Physical owner restarted. Install the NDIS frontend next; do not restart the PCI device again.' 
                } finally {
                    $key.SetValue('RunTxOnce', 0, [Microsoft.Win32.RegistryValueKind]::DWord)
                    $key.Dispose()
                }
            } finally {
                $base.Dispose()
            }
        }
        # The only second restart is the software root NDIS frontend.
        Set-ItemProperty -LiteralPath $stateKey -Name Status -Value 'Starting NDIS'
        & "$env:SystemRoot\System32\pnputil.exe" /restart-device "$($root[0].InstanceId)"
        if ($LASTEXITCODE -ne 0) { throw "NDIS restart failed ($LASTEXITCODE)" }
        $timer.Restart()
        do {
            $net=@(Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object InterfaceDescription -eq 'PS4 Baikal MTS Ethernet')
            if ($net.Count -eq 1 -and $net[0].Status -eq 'Up') {
                Set-ItemProperty -LiteralPath $stateKey -Name Status -Value 'Up'
                Set-ItemProperty -LiteralPath $stateKey -Name Detail -Value ("Link: "+$net[0].LinkSpeed)
                exit 0
            }
            Start-Sleep -Seconds 2
        } while ($timer.Elapsed.TotalSeconds -lt 30)
        throw 'No Up adapter within 30 seconds. Collect report; no retry this boot.'
    } catch {
        Set-ItemProperty -LiteralPath $stateKey -Name Status -Value 'Failed' -ErrorAction SilentlyContinue
        Set-ItemProperty -LiteralPath $stateKey -Name Detail -Value $_.Exception.Message -ErrorAction SilentlyContinue
        exit 1
    }
}
if ($SelfTest) {
    $t=[datetime]'2026-12-21T04:21:07'
    $r=@{}
    $samples=@{
        46='3053544D2E00000009000000000000009D3103009D31030091770C000000000000000000'
        50='3053544D3200000000000000000000000000000000000000000000000000000008000000'
        51='3053544D33000000000000000001000000010000010000000100000001000000FAFF7F00'
        52='3053544D3400000000000000D089C47F2009CB7F0080C47F0000CB7F9D3103009D310300'
        53='3053544D3500000000000000'
    }
    foreach ($i in 46,50,51,52,53) {
        $n=7; if ($i -eq 53) { $n=1 }
        $r[$i]=@{Values=@(Get-MtsValues $samples[$i] $i $n); Id=$i; Time=$t}
    }
    if (-not (Test-MtsEvidence $r)) { throw 'Positive M9 report check failed' }
    $r[50].Values[5]=1
    if (Test-MtsEvidence $r) { throw 'Pending-transaction rejection failed' }
    $r[50].Values[5]=0
    $r[51].Values[4]=0
    if (Test-MtsEvidence $r) { throw 'Guard rejection failed' }
    $r[51].Values[4]=1
    $r[44]=@{Id=54; Time=$t}
    if (Test-MtsEvidence $r) { throw 'Later publication rejection failed' }
    $r.Remove(44)
    $r[53].Time=$t.AddSeconds(11)
    if (Test-MtsEvidence $r) { throw 'Stale sample rejection failed' }
    $testBody=$bootAction.ToString().Replace('__REQUEST__','test')
    $null=[scriptblock]::Create($testBody)
    $testArgs=[Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($testBody))
    if ($testArgs.Length -gt 29000) { throw 'Encoded action too long' }
    # Exercise creation of the scheduler objects only, never register or execute.
    $null=New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" -Argument "-NoProfile -EncodedCommand $testArgs"
    $testTrigger=New-ScheduledTaskTrigger -AtStartup
    $testTrigger.Delay='PT30S'
    $null=New-ScheduledTaskSettingsSet -MultipleInstances IgnoreNew -ExecutionTimeLimit (New-TimeSpan -Minutes 5) -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries
    $null=New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
    'MTS next-boot evidence and payload tests passed'
    return
}
$principal=New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run in Administrator PowerShell' }
if ($Cancel) {
    if (Get-ScheduledTask -TaskName $taskName -TaskPath '\' -ErrorAction SilentlyContinue) {
        Unregister-ScheduledTask -TaskName $taskName -TaskPath '\' -Confirm:$false
    }
    if (Test-Path $stateKey) { Set-ItemProperty -LiteralPath $stateKey -Name Status -Value 'Cancelled' }
    Write-Host 'Next-boot test cancelled. This does not stop or restart Ethernet.'
    return
}
if (-not $ConfirmColdBoot) { throw 'Use -ConfirmColdBoot only after M9 measured stop, and fully power off before the next boot.' }
$boot=(Get-CimInstance Win32_OperatingSystem).LastBootUpTime
$stopArm=Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Services\ps4mtsnet\Parameters\StopArm' -ErrorAction SilentlyContinue
if (-not $stopArm -or $stopArm.RunStopAttempted -ne 1 -or $stopArm.RunStopOnce -ne 0) { throw 'Run M9 Measure-Stop.ps1 first, in this boot' }
$records=@{}
$events=Get-WinEvent -FilterHashtable @{LogName='System';StartTime=$boot} -MaxEvents 8000 -ErrorAction Stop
foreach ($event in $events) {
    if ($event.ProviderName -notin 'ps4mtstxprobe','ps4mtsnet') { continue }
    $xml=[xml]$event.ToXml()
    foreach ($node in $xml.SelectNodes("//*[local-name()='Binary']")) {
        foreach ($stage in 44,46,50,51,52,53) {
            if ($records.ContainsKey($stage)) { continue }
            if (($stage -eq 53 -and $event.ProviderName -ne 'ps4mtsnet') -or ($stage -ne 53 -and $event.ProviderName -ne 'ps4mtstxprobe')) { continue }
            $n=7; if ($stage -eq 53) { $n=1 }
            $v=@(Get-MtsValues $node.InnerText $stage $n)
            if ($v.Count -eq $n) { $records[$stage]=@{Values=$v; Id=$event.RecordId; Time=$event.TimeCreated} }
        }
    }
}
if (-not (Test-MtsEvidence $records)) { throw 'Current boot lacks complete clean M9 stop evidence. Do not schedule.' }
if (Get-ScheduledTask -TaskName $taskName -TaskPath '\' -ErrorAction SilentlyContinue) { throw 'A test task already exists. Use -Cancel to remove it before scheduling another.' }
$id=[guid]::NewGuid().ToString()
$body=$bootAction.ToString().Replace('__REQUEST__',$id)
$encoded=[Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($body))
$arguments="-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $encoded"
if ($arguments.Length -gt 30000) { throw 'Task action too long' }
if (-not (Test-Path 'HKLM:\SOFTWARE\PS4MTS')) { $null=New-Item -Path 'HKLM:\SOFTWARE\PS4MTS' }
if (-not (Test-Path $stateKey)) { $null=New-Item -Path $stateKey }
Set-ItemProperty -LiteralPath $stateKey -Name RequestId -Value $id
Set-ItemProperty -LiteralPath $stateKey -Name PreparedBoot -Value ([string]$boot.ToUniversalTime().Ticks)
Set-ItemProperty -LiteralPath $stateKey -Name Status -Value 'Pending'
Set-ItemProperty -LiteralPath $stateKey -Name Detail -Value 'Awaiting next cold boot'
$action=New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" -Argument $arguments -WorkingDirectory "$env:SystemRoot\System32"
$trigger=New-ScheduledTaskTrigger -AtStartup
$trigger.Delay='PT30S'
$settings=New-ScheduledTaskSettingsSet -MultipleInstances IgnoreNew -ExecutionTimeLimit (New-TimeSpan -Minutes 5) -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries
$user=New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
Register-ScheduledTask -TaskName $taskName -TaskPath '\' -Action $action -Trigger $trigger -Settings $settings -Principal $user -Description 'One manually requested M9 cold-boot qualification; disables itself before arming' | Out-Null
Write-Host 'Scheduled once. Fully shut down now, wait for PS4 power LED to go out, then power on. Do not use Restart or sleep.'
Write-Host 'After login: Get-ItemProperty HKLM:\SOFTWARE\PS4MTS\NextBootTest'
