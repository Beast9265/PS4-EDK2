# Remove ps4gpu: the GPU goes back to the Microsoft Basic Display driver.
# Run as Administrator (uninstall.cmd does that).  Works in Safe Mode, which
# uses Basic Display: the way back from a black screen.
# Logs to uninstall.log next to this script.
Start-Transcript -Path (Join-Path $PSScriptRoot 'uninstall.log') -Force | Out-Null
try {
    $list = pnputil /enum-drivers | Out-String
    foreach ($m in [regex]::Matches($list, 'Published Name:\s+(oem\d+\.inf)\s+Original Name:\s+ps4(?:gpu|hda)\.inf')) {
        Write-Host "removing $($m.Groups[1].Value)"
        pnputil /delete-driver $m.Groups[1].Value /uninstall /force
    }
    # The service and, with it, the driver's persistent state (boot-loop guard count, state
    # generations).  While the driver image is still loaded this only marks the service for
    # deletion; it is gone after the next boot.  Install again only after that boot.
    sc.exe delete ps4gpu
    Write-Host "sc delete exit code $LASTEXITCODE (1060 = there was no service left)"
    Write-Host '---- display adapters ----'
    Get-PnpDevice -Class Display | Format-Table -AutoSize Status, FriendlyName, InstanceId | Out-String -Width 300 | Write-Host
    Write-Host 'Reboot now.'
} catch {
    Write-Host "FAILED: $_"
} finally {
    Stop-Transcript | Out-Null
}
