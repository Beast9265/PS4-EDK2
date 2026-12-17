# Runs d3d11bench in the logged-on user's session (a window needs it), on the current UMD (old) or through the
# D3D11.1 shell (new); prints the bench log.
param([string]$Umd = "old", [string]$ArgList = "flip 100000 8 1280 720")
$k = "HKLM:\SOFTWARE\amdgpu-wddm\AppRouter"
Remove-Item C:\perf\bench.txt -ErrorAction SilentlyContinue
if ($Umd -eq "new") {
    Set-ItemProperty $k -Name Mode -Value allowlist
    Set-ItemProperty $k -Name GpuUmdPath -Value "C:\perf\shell\amdgpu_wddm_d3d11.dll"
    Set-ItemProperty $k -Name Allow -Type MultiString -Value @("d3d11bench.exe")
}
try {
    Set-Content C:\perf\bench.cmd "cd /d C:\perf && d3d11bench.exe $ArgList"
    $u = (Get-CimInstance Win32_ComputerSystem).UserName
    $a = New-ScheduledTaskAction -Execute 'cmd.exe' -Argument '/c C:\perf\bench.cmd'
    $p = New-ScheduledTaskPrincipal -UserId $u -LogonType Interactive
    Register-ScheduledTask -TaskName perfbench -Action $a -Principal $p -Force | Out-Null
    Start-ScheduledTask -TaskName perfbench
    Start-Sleep 3
    for ($i = 0; $i -lt 40 -and (Get-Process d3d11bench -ErrorAction SilentlyContinue); $i++) { Start-Sleep 1 }
    Get-Process d3d11bench -ErrorAction SilentlyContinue | Stop-Process -Force
    Get-Content C:\perf\bench.txt -Tail 4
} finally {
    if ($Umd -eq "new") {
        Set-ItemProperty $k -Name Mode -Value gpu-default
        Remove-ItemProperty $k -Name GpuUmdPath -ErrorAction SilentlyContinue
        Set-ItemProperty $k -Name Allow -Type MultiString -Value @("rsid3d11.exe","rsid3d11draw.exe","rsiclear.exe")
    }
}
