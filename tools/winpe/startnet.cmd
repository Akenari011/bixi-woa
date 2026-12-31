@echo off
title bixi-woa (MIX Flip 2 / SM8750) - Win11 ARM64 Stage 2C
mode con cols=70 lines=58 >nul 2>&1

echo ====================================================================
echo  bixi-woa Stage 2C: MIX Flip 2 (SM8750) Win11 24H2 ARM64 WinPE
echo ====================================================================
echo.
echo [1/4] Running wpeinit...
wpeinit
echo.

echo [2/4] Hardware Summary:
ver
echo   Arch      : %PROCESSOR_ARCHITECTURE%
echo   CPU Cores : %NUMBER_OF_PROCESSORS%
reg query "HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\0" /v ProcessorNameString >X:\cpu.txt 2>&1
find /I "ProcessorNameString" X:\cpu.txt
echo.

echo [3/4] Loading Synaptics S3910 Touch Driver (ACPI\BIXI3910)...
if not exist X:\bixi\touch\BixiTouchS3910.inf goto no_inf
dir /b X:\bixi\touch
drvload X:\bixi\touch\BixiTouchS3910.inf
echo   drvload exit code = %ERRORLEVEL%
goto wait_hw

:no_inf
echo   [ERROR] X:\bixi\touch\BixiTouchS3910.inf not found!

:wait_hw
echo   Waiting 3s for S3910 power/clock/SPI2 handshake...
ping -n 4 127.0.0.1 >nul

echo.
echo [4/4] Driver Diagnostic Log (X:\bixi_touch.log):
echo --------------------------------------------------------------------
if not exist X:\bixi_touch.log goto no_log
type X:\bixi_touch.log
echo --------------------------------------------------------------------
echo.
find /I "S3910=ONLINE" X:\bixi_touch.log >nul 2>&1
if errorlevel 1 goto probing
echo [READY] Synaptics S3910 ONLINE! Launching Task Manager in 2s...
echo         Tap screen to click/drag; 2-finger tap = right-click.
ping -n 3 127.0.0.1 >nul
start "" taskmgr.exe
goto done

:no_log
echo   [WARN] X:\bixi_touch.log was not created.
echo   --- PnP ACPI\BIXI3910 ---
pnputil /enum-devices /instanceid ACPI\BIXI3910\0
echo   --- PnP HIDClass ---
pnputil /enum-devices /class HIDClass
echo --------------------------------------------------------------------
goto done

:probing
echo [DIAG] S3910 still probing - keeping log visible for inspection.
echo        Launching Task Manager is skipped so log stays readable.

:done
echo.
