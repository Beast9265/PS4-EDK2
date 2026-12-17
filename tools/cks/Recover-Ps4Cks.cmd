@echo off
rem Undoes the CKS setup when Windows no longer starts (Automatic Repair loop, SrtTrail.txt says
rem "Boot critical file c:\sipolicy.p7b is corrupt", or a stop right after ps4cks was turned on).
rem Run it in the recovery environment: Advanced options > Troubleshoot > Advanced options > Command Prompt,
rem then  D:\42EDK2-test\cks\Recover-Ps4Cks.cmd  (the USB drive letter may differ: try D: E: F:).
rem Needs only cmd.exe, mountvol and reg, which the recovery environment has.
setlocal

rem 1. The signing policy on the EFI system partition
set ESP=
for %%L in (S T U V W) do if not defined ESP if not exist %%L:\ set ESP=%%L
mountvol %ESP%: /s
if errorlevel 1 (
    echo Could not mount the EFI system partition.
    goto cks
)
if exist %ESP%:\EFI\Microsoft\Boot\SiPolicy.p7b (
    copy /y %ESP%:\EFI\Microsoft\Boot\SiPolicy.p7b %ESP%:\EFI\Microsoft\Boot\SiPolicy.p7b.bad >nul
    del /f %ESP%:\EFI\Microsoft\Boot\SiPolicy.p7b
    echo Removed SiPolicy.p7b ^(a copy is SiPolicy.p7b.bad^).
) else (
    echo No SiPolicy.p7b on the EFI system partition.
)
mountvol %ESP%: /d

:cks
rem 2. The ps4cks boot driver, on the drive that holds Windows (in the recovery environment it is not always C:)
set WIN=
for %%L in (C D E F G H I J K) do if not defined WIN if exist %%L:\Windows\System32\config\SYSTEM set WIN=%%L
if not defined WIN (
    echo Windows was not found on C: to K:.
    goto end
)
reg load HKLM\PS4RECOVER %WIN%:\Windows\System32\config\SYSTEM >nul
if errorlevel 1 (
    echo Could not open the registry of %WIN%:\Windows.
    goto end
)
for %%S in (ControlSet001 ControlSet002) do (
    reg query HKLM\PS4RECOVER\%%S\Services\ps4cks >nul 2>&1 && (
        reg add HKLM\PS4RECOVER\%%S\Services\ps4cks /v Start /t REG_DWORD /d 4 /f >nul
        echo ps4cks turned off in %%S.
    )
)
reg unload HKLM\PS4RECOVER >nul

:end
echo.
echo Done. Close this window and choose Continue (Windows 10).
endlocal
