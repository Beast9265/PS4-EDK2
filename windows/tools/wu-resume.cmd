@echo off
rem Double-click: undo wu-pause.cmd (asks for administrator rights).
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath \"%~f0\"" & exit /b)
set P=HKLM\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate
reg delete "%P%\AU" /v NoAutoUpdate /f
reg delete "%P%" /v ExcludeWUDriversInQualityUpdate /f
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\DriverSearching" /v SearchOrderConfig /t REG_DWORD /d 1 /f
set U=HKLM\SOFTWARE\Microsoft\WindowsUpdate\UX\Settings
for %%v in (PauseUpdatesStartTime PauseFeatureUpdatesStartTime PauseQualityUpdatesStartTime PauseUpdatesExpiryTime PauseFeatureUpdatesEndTime PauseQualityUpdatesEndTime) do reg delete "%U%" /v %%v /f
echo Windows Update back to normal.
pause
