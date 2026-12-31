@echo off
title bixi-woa (MIX Flip 2 / SM8750) - Win11 ARM64 Stage 2C r8
mode con cols=76 lines=62 >nul 2>&1

echo ====================================================================
echo  bixi-woa Stage 2C r8: MIX Flip 2 (SM8750) Win11 24H2 ARM64 WinPE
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

echo [3/4] Loading Synaptics S3910 Touch Driver (r8 Timed-GPIO-SPI)...
if not exist X:\bixi\touch\BixiTouchS3910.inf goto no_inf
drvload X:\bixi\touch\BixiTouchS3910.inf
echo   drvload exit code = %ERRORLEVEL%
goto wait_hw

:no_inf
echo   [ERROR] X:\bixi\touch\BixiTouchS3910.inf not found!

:wait_hw
echo   Waiting 3s for S3910 handshake and config...
ping -n 4 127.0.0.1 >nul

echo.
echo [4/4] Driver Handshake Log (X:\bixi_touch.log):
echo --------------------------------------------------------------------
if not exist X:\bixi_touch.log goto no_log
type X:\bixi_touch.log
echo --------------------------------------------------------------------
echo.
echo [INFO] Pause 8s so handshake log above is readable / photographable...
echo [INFO] Tap screen after Task Manager opens (1-finger=click/drag, 2-finger=right-click)
ping -n 9 127.0.0.1 >nul
start "" taskmgr.exe
ping -n 11 127.0.0.1 >nul
echo.
echo === Refreshed Touch Coordinate Log (after 10s) ===
type X:\bixi_touch.log
echo --------------------------------------------------------------------
goto done

:no_log
echo   [WARN] X:\bixi_touch.log was not created.
pnputil /enum-devices /instanceid ACPI\BIXI3910\0
echo --------------------------------------------------------------------
start "" taskmgr.exe

:done
echo.
