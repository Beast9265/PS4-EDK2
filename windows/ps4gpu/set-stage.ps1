# Set the ps4gpu bring-up level (Ps4GpuStage) on the PS4's Windows.  Run as Administrator
# (set-stage.cmd N does that).  Logs to set-stage.log next to this script.
#
#   0  stage 0: display only, no GPU register written (the state after every install)
#   1  map BAR5 read/write, verify the memory controller state (reads only)
#   2  + enable the GART (VMID 0)
#   3  + interrupt ring on the MSI
#   4  + RLC and CP microcode, GFX ring test, fence by interrupt
#   5  + SDMA microcode and ring tests
#   6  + VM contexts, an indirect buffer in VMID 1
#   7  + SDMA paging primitives
#   8  the full WDDM table (stage 2). Takes TWO starts: the first one, still on the display-only
#      table, arms it; the driver load after that takes the full table. Leaving 8 takes one: a level
#      below 8 removes the arm value here, so the next driver load is display-only.
#
# Every call also writes a new arm value.  If a level hung or crashed the machine, the driver
# stays at stage 0 until this script is run again: that is what the arm value is for.
param([Parameter(Mandatory)][ValidateRange(0, 8)][int]$Stage)
Start-Transcript -Path (Join-Path $PSScriptRoot 'set-stage.log') -Force | Out-Null
try {
    $gpu = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_1002&DEV_9923*')[0]
    if (-not $gpu) { throw 'no PCI\VEN_1002&DEV_9923 device is present' }
    $service = (Get-PnpDeviceProperty -InstanceId $gpu.InstanceId -KeyName DEVPKEY_Device_Service).Data
    if ($service -ne 'ps4gpu') { throw "the GPU is driven by '$service', not by ps4gpu: run install.cmd first" }
    $driver = (Get-PnpDeviceProperty -InstanceId $gpu.InstanceId -KeyName DEVPKEY_Device_Driver).Data
    $key = "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$driver"
    if (-not (Test-Path $key)) { throw "driver key not found: $key" }
    $before = (Get-ItemProperty $key -Name Ps4GpuStage -ErrorAction SilentlyContinue).Ps4GpuStage
    Set-ItemProperty $key -Name Ps4GpuStage -Type DWord -Value $Stage
    Set-ItemProperty $key -Name Ps4GpuStageArm -Type DWord -Value (Get-Random -Minimum 1 -Maximum 0x7FFFFFFF)
    if ($Stage -lt 8) {
        # Leaving level 8 in one start: the arm value the next DriverEntry reads goes now (as install.ps1 does),
        # not at the next start of the full table, which would only take effect at the load after it.
        $state = 'HKLM:\SYSTEM\CurrentControlSet\Services\ps4gpu\SharedState\StateV2\Generations'
        if (Test-Path $state) {
            foreach ($generation in Get-ChildItem $state) {
                $data = Join-Path $generation.PSPath 'Data'
                if ($null -ne (Get-ItemProperty $data -Name Ps4GpuFullTableArm -ErrorAction SilentlyContinue).Ps4GpuFullTableArm) {
                    Remove-ItemProperty $data -Name Ps4GpuFullTableArm -ErrorAction Continue
                    Write-Host 'full WDDM table was armed: disarmed, the next driver load is display-only'
                }
            }
        }
    }
    Write-Host "Ps4GpuStage: $before -> $Stage   ($key)"
    Write-Host 'It takes effect at the next start of the device: reboot, or'
    Write-Host "    pnputil /restart-device `"$($gpu.InstanceId)`""
    Write-Host 'Read the result on the console UART: lines "ps4gpu: liverpool: stage N ...: PASS" or "FAIL".'
} catch {
    Write-Host "FAILED: $_"
} finally {
    Stop-Transcript | Out-Null
}
