@echo off
rem Double-click: Windows Update stops installing by itself (asks for administrator rights).
rem An update applied at a restart left this Windows unbootable once (C000021A, 2026-12-03).
rem Undo: wu-resume.cmd
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath \"%~f0\"" & exit /b)
set P=HKLM\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate
rem Policy: no automatic updates, no driver updates (Windows Update must not replace ps4gpu / ps4gbe)
reg add "%P%\AU" /v NoAutoUpdate /t REG_DWORD /d 1 /f
reg add "%P%" /v ExcludeWUDriversInQualityUpdate /t REG_DWORD /d 1 /f
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\DriverSearching" /v SearchOrderConfig /t REG_DWORD /d 0 /f
rem Pause as Settings does, until the end of 2027
set U=HKLM\SOFTWARE\Microsoft\WindowsUpdate\UX\Settings
for %%v in (PauseUpdatesStartTime PauseFeatureUpdatesStartTime PauseQualityUpdatesStartTime) do reg add "%U%" /v %%v /t REG_SZ /d 2026-12-01T00:00:00Z /f
for %%v in (PauseUpdatesExpiryTime PauseFeatureUpdatesEndTime PauseQualityUpdatesEndTime) do reg add "%U%" /v %%v /t REG_SZ /d 2027-12-31T00:00:00Z /f
echo.
echo Windows Update paused (automatic install off, driver updates off, paused until 2027-12-31).
pause
