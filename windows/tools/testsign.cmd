@echo off
rem Double-click: test-signing on (self-signed drivers load), then reboot. Asks for administrator rights.
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath \"%~f0\"" & exit /b)
bcdedit /set testsigning on
if errorlevel 1 (
  echo.
  echo FAILED. If it says the value is protected by Secure Boot, Secure Boot is on: turn it off in the firmware.
  pause
  exit /b 1
)
bcdedit /enum {current} | find /i "testsigning"
echo.
echo Test-signing is on. Press a key to reboot now ^(close this window to reboot later^).
pause >nul
shutdown /r /t 0
