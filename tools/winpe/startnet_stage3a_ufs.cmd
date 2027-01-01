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

echo [2/5] Loading Synaptics S3910 Touch (IRQ pinned to CPU0) + checking BixiUfsAdapt...
if exist X:\bixi\touch\BixiTouchS3910.inf (
    drvload X:\bixi\touch\BixiTouchS3910.inf >> %REPORT% 2>&1
    echo   BixiTouchS3910 drvload exit = %ERRORLEVEL%
)
ping -n 3 127.0.0.1 >nul

echo. >> %REPORT%
echo === [A] Windows Version & CPU === >> %REPORT%
ver >> %REPORT% 2>&1
echo Arch=%PROCESSOR_ARCHITECTURE% Cores=%NUMBER_OF_PROCESSORS% >> %REPORT%
reg query "HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\0" /v ProcessorNameString >> %REPORT% 2>&1

echo. >> %REPORT%
echo === [B] UFS 4.0 Controller PnP & Service Status (ACPI\QCOM24A5) === >> %REPORT%
echo [3/5] Checking Windows inbox storufs.sys (ACPI\QCOM24A5) & BixiUfsAdapt...
pnputil /enum-devices /instanceid "ACPI\QCOM24A5\0" >> %REPORT% 2>&1
pnputil /enum-devices /class SCSIAdapter >> %REPORT% 2>&1
pnputil /enum-devices /class DiskDrive >> %REPORT% 2>&1
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\QCOM24A5\0" /s >> %REPORT% 2>&1
reg query "HKLM\SYSTEM\CurrentControlSet\Services\BixiUfsAdapt" /s >> %REPORT% 2>&1

echo. >> %REPORT%
echo === [C] DiskPart UFS 4.0 Multi-LUN & LUN0 GPT Enumeration === >> %REPORT%
echo [4/5] Enumerating UFS 4.0 LUN0..LUN5 & LUN0 GPT (win_esp sda35 / win_os sda38)...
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
if not exist X:\bixi_ufs_adapt.txt ping -n 3 127.0.0.1 >nul
if exist X:\bixi_ufs_adapt.txt (
    type X:\bixi_ufs_adapt.txt >> %REPORT%
) else (
    if exist X:\Windows\Temp\bixi_ufs_adapt.txt (
        type X:\Windows\Temp\bixi_ufs_adapt.txt >> %REPORT%
    ) else (
        echo [WARN] bixi_ufs_adapt.txt not found yet >> %REPORT%
    )
)

echo. >> %REPORT%
echo === [E] BixiTouchS3910 Handshake & Gunyah CPU0 IRQ Pinning === >> %REPORT%
if exist X:\bixi_touch.log type X:\bixi_touch.log >> %REPORT%
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\BIXI3910\0\Device Parameters\Interrupt Management\Affinity Policy" >> %REPORT% 2>&1

echo [5/5] Mounting sda35 (win_esp) via native UFS 4.0 storufs.sys and writing report...
set SAVED_ESP=0
(
echo select disk 0
echo select partition 35
echo assign letter=S noerr
) > X:\dp_mount_esp.txt
diskpart /s X:\dp_mount_esp.txt > X:\dp_mount_esp.log 2>&1

if exist S:\EFI\bixi-woa\BixiWoaLoader.efi (
    echo. >> %REPORT%
    echo === [F] UFS 4.0 Native Write-Readback Verification on win_esp === >> %REPORT%
    echo [OK] Mounted Disk 0 Partition 35 ^(win_esp^) as S:\ via storufs.sys >> %REPORT%
    dir S:\EFI\bixi-woa >> %REPORT% 2>&1
    copy /Y %REPORT% S:\EFI\bixi-woa\bixi_ufs_winpe_report.txt >nul 2>&1
    if exist S:\EFI\bixi-woa\bixi_ufs_winpe_report.txt (
        echo   [OK] Verified write-back -> win_esp:\EFI\bixi-woa\bixi_ufs_winpe_report.txt
        set SAVED_ESP=1
    )
    (
    echo select disk 0
    echo select partition 35
    echo remove letter=S noerr
    ) > X:\dp_unmount_esp.txt
    diskpart /s X:\dp_unmount_esp.txt >nul 2>&1
)

if "%SAVED_ESP%"=="0" (
    for %%D in (C D E F G H I J K L M N O P Q R T U V W Y Z) do (
        if exist %%D:\EFI\bixi-woa\BixiWoaLoader.efi (
            copy /Y %REPORT% %%D:\EFI\bixi-woa\bixi_ufs_winpe_report.txt >nul 2>&1
            echo   [OK] Saved report to %%D:\EFI\bixi-woa\bixi_ufs_winpe_report.txt
            set SAVED_ESP=1
        )
    )
)
if "%SAVED_ESP%"=="0" (
    echo   [WARN] Could not mount win_esp:\EFI\bixi-woa\ ^(see DiskPart log below^)
    type X:\dp_mount_esp.log
)

echo.
echo ------------------------ UFS PROBE SUMMARY -------------------------
type %REPORT%
echo --------------------------------------------------------------------
echo [READY] Launching Task Manager + Command Prompt (Touch is active).
echo         Hold Power 10s anytime to reboot cleanly back to HyperOS.
start "" taskmgr.exe
