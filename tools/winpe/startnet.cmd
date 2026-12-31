@echo off
title bixi-woa (Xiaomi MIX Flip 2 / SM8750) - Win11 ARM64 Stage 2C Touch Bring-Up
mode con cols=76 lines=64 >nul 2>&1

echo ========================================================================
echo  bixi-woa Stage 2C: Xiaomi MIX Flip 2 (SM8750) Win11 24H2 ARM64 WinPE
echo ========================================================================
echo.
echo [1/4] Initializing WinPE runtime (wpeinit)...
wpeinit
echo.

echo [2/4] Hardware Summary (Oryon V2 / ACPI):
ver
echo   Arch      : %PROCESSOR_ARCHITECTURE%
echo   CPU Cores : %NUMBER_OF_PROCESSORS%
reg query "HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\0" /v ProcessorNameString 2>nul | findstr /I "ProcessorNameString"
echo.

echo [3/4] Loading Synaptics S3910 Inner Touch Driver (ACPI\BIXI3910)...
if exist X:\bixi\touch\BixiTouchS3910.inf (
    drvload X:\bixi\touch\BixiTouchS3910.inf
    echo   drvload exit code = %ERRORLEVEL%
) else (
    echo   [ERROR] X:\bixi\touch\BixiTouchS3910.inf not found!
)

echo   Waiting 3s for S3910 power/clock/SPI2 handshake...
ping -n 4 127.0.0.1 >nul

echo.
echo [4/4] Driver Diagnostic Log (X:\bixi_touch.log):
echo ------------------------------------------------------------------------
if exist X:\bixi_touch.log (
    type X:\bixi_touch.log
) else (
    echo   [WARN] X:\bixi_touch.log was not created yet.
    echo   Checking PnP device state for ACPI\BIXI3910:
    pnputil /enum-devices /instanceid ACPI\BIXI3910\0
    echo.
    echo   Checking HID devices:
    pnputil /enum-devices /class HIDClass
)
echo ------------------------------------------------------------------------
echo.

if exist X:\bixi_touch.log (
    findstr /C:"S3910=ONLINE" X:\bixi_touch.log >nul 2>&1
    if not errorlevel 1 (
        echo [READY] Synaptics S3910 is ONLINE! Launching Task Manager in 2s...
        echo         Tap screen to move pointer & click; 2-finger tap = right-click.
        ping -n 3 127.0.0.1 >nul
        start "" taskmgr.exe
    ) else (
        echo [DIAG] S3910 still probing - keeping console unobstructed for log photo.
        echo        Run 'taskmgr' anytime if pointer is responsive.
    )
)
echo.
