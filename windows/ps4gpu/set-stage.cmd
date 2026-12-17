@echo off
rem set-stage N: sets the ps4gpu bring-up level (asks for administrator rights). See set-stage.ps1.
if "%~1"=="" (echo usage: set-stage N   with N from 0 to 8 & exit /b 1)
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath \"%~f0\" -ArgumentList \"%~1\"" & exit /b)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0set-stage.ps1" -Stage %~1
pause
