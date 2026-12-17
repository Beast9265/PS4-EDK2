@echo off
rem Double-click: removes the AMD display driver packages again (asks for administrator rights).
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath \"%~f0\"" & exit /b)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0uninstall-amd.ps1"
pause
