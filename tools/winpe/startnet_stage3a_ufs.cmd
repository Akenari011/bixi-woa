@echo off
title bixi-woa Stage 3A - SM8750 UFS 4.0 (QCOM24A5) & Touch Verification
mode con cols=78 lines=64 >nul 2>&1

set REPORT=X:\bixi_ufs_winpe_report.txt
echo ==================================================================== > %REPORT%
echo  bixi-woa Stage 3A: MIX Flip 2 (SM8750) UFS 4.0 WinPE Probe Report  >> %REPORT%
echo ==================================================================== >> %REPORT%

echo ====================================================================
echo  bixi-woa Stage 3A: MIX Flip 2 (SM8750) UFS 4.0 + Touch Verification
echo ====================================================================
echo.
echo [1/5] Initializing WinPE (wpeinit)...
wpeinit

echo [2/5] Loading Synaptics S3910 Touch + UFS 4.0 HS-Gear5 Link Drivers...
if exist X:\bixi\touch\BixiTouchS3910.inf (
    drvload X:\bixi\touch\BixiTouchS3910.inf >> %REPORT% 2>&1
    echo   BixiTouchS3910 drvload exit = %ERRORLEVEL%
)
if exist X:\bixi\ufs\BixiUfsAdapt.sys (
    copy /Y X:\bixi\ufs\BixiUfsAdapt.sys X:\Windows\System32\drivers\BixiUfsAdapt.sys >nul 2>&1
    sc create BixiUfsAdapt type= kernel start= demand binPath= "System32\drivers\BixiUfsAdapt.sys" >> %REPORT% 2>&1
    sc start BixiUfsAdapt >> %REPORT% 2>&1
    echo   BixiUfsAdapt service start exit = %ERRORLEVEL%
)
ping -n 4 127.0.0.1 >nul

echo. >> %REPORT%
echo === [A] Windows Version & CPU === >> %REPORT%
ver >> %REPORT% 2>&1
echo Arch=%PROCESSOR_ARCHITECTURE% Cores=%NUMBER_OF_PROCESSORS% >> %REPORT%

echo. >> %REPORT%
echo === [B] UFS 4.0 Controller PnP Status (ACPI\QCOM24A5) === >> %REPORT%
echo [3/5] Checking Windows inbox storufs.sys (ACPI\QCOM24A5)...
pnputil /enum-devices /instanceid "ACPI\QCOM24A5\0" >> %REPORT% 2>&1
pnputil /enum-devices /class SCSIAdapter >> %REPORT% 2>&1
pnputil /enum-devices /class DiskDrive >> %REPORT% 2>&1

echo. >> %REPORT%
echo === [C] DiskPart UFS LUN & Partition Enumeration === >> %REPORT%
echo [4/5] Enumerating UFS 4.0 LUN0 GPT partitions (win_esp & win_os)...
(
echo list disk
echo list volume
echo select disk 0
echo detail disk
echo list partition
) > X:\dp_probe.txt
diskpart /s X:\dp_probe.txt >> %REPORT% 2>&1

echo. >> %REPORT%
echo === [D] BixiUfsAdapt HS-Gear5 Link Training Log === >> %REPORT%
if exist X:\bixi_ufs_adapt.txt (
    type X:\bixi_ufs_adapt.txt >> %REPORT%
) else (
    echo [INFO] X:\bixi_ufs_adapt.txt not written yet ^(waiting 2s^)... >> %REPORT%
    ping -n 3 127.0.0.1 >nul
    if exist X:\bixi_ufs_adapt.txt type X:\bixi_ufs_adapt.txt >> %REPORT%
)

echo. >> %REPORT%
echo === [E] BixiTouchS3910 Handshake Log === >> %REPORT%
if exist X:\bixi_touch.log type X:\bixi_touch.log >> %REPORT%

echo [5/5] Writing single .txt report to win_esp:\EFI\bixi-woa\ via UFS 4.0...
set SAVED_ESP=0
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
    if exist %%D:\EFI\bixi-woa\BixiWoaLoader.efi (
        copy /Y %REPORT% %%D:\EFI\bixi-woa\bixi_ufs_winpe_report.txt >nul 2>&1
        echo   [OK] Saved report to %%D:\EFI\bixi-woa\bixi_ufs_winpe_report.txt
        set SAVED_ESP=1
    )
)
if "%SAVED_ESP%"=="0" (
    mountvol S: /s >nul 2>&1
    if exist S:\EFI\bixi-woa\ (
        copy /Y %REPORT% S:\EFI\bixi-woa\bixi_ufs_winpe_report.txt >nul 2>&1
        echo   [OK] Mounted ESP as S: and saved S:\EFI\bixi-woa\bixi_ufs_winpe_report.txt
    ) else (
        echo   [WARN] Could not locate win_esp:\EFI\bixi-woa\ ^(check ACPI\QCOM24A5 in report below^)
    )
)

echo.
echo ------------------------ UFS PROBE SUMMARY -------------------------
type %REPORT%
echo --------------------------------------------------------------------
echo [READY] Launching Task Manager + Command Prompt (Touch is active).
echo         Hold Power 10s anytime to reboot cleanly back to HyperOS.
start "" taskmgr.exe
