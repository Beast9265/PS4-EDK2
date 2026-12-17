# Remove every AMD display package that install-gpu.ps1 brought in (the
# display driver and the helpers its INF copies: amdfendr, amdxe, amdafd,
# the component INF).  Logs to uninstall-amd.log next to this script.
Start-Transcript -Path (Join-Path $PSScriptRoot 'uninstall-amd.log') -Force | Out-Null
$names = 'u0382934.inf', 'c0382934.inf', 'amdfendr.inf', 'amdxe.inf', 'amdafd.inf', 'amdkmdae.inf'
$list = pnputil /enum-drivers | Out-String
foreach ($m in [regex]::Matches($list, 'Published Name:\s+(oem\d+\.inf)\s+Original Name:\s+(\S+)')) {
    if ($names -contains $m.Groups[2].Value.ToLower()) {
        Write-Host "removing $($m.Groups[1].Value) ($($m.Groups[2].Value))"
        pnputil /delete-driver $m.Groups[1].Value /uninstall /force
    }
}
Write-Host '---- left over AMD services'
Get-CimInstance Win32_SystemDriver | Where-Object { $_.PathName -match 'amd' } | Format-Table -AutoSize Name, State, StartMode, PathName | Out-String -Width 300 | Write-Host
Stop-Transcript | Out-Null
