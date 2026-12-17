@echo off
rem Double-click: installs the AMD display driver for the PS4 GPU (asks for administrator rights).
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath \"%~f0\"" & exit /b)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install-gpu.ps1"
pause
