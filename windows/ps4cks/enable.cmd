@echo off
rem Double-click: turns Custom Kernel Signers on for Windows 10 (asks for administrator rights).
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath \"%~f0\"" & exit /b)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Enable-Ps4Cks.ps1"
pause
