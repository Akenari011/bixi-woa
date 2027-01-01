@echo off
setlocal EnableDelayedExpansion

rem Strictly one-shot: disarm SetupType=2 immediately before doing any work
reg add HKLM\SYSTEM\Setup /v SystemSetupInProgress /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v SetupType /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v CmdLine /t REG_SZ /d "" /f >nul 2>&1
sc config BixiStage3B start= disabled >nul 2>&1
sc delete BixiStage3B >nul 2>&1

set LOG=C:\Windows\Temp\bixi_stage3b_report.txt
echo ==================================================================== > %LOG%
echo  bixi-woa Stage 3B v0.4.3: 10-Point Touch ^& Dual-Cell Battery Setup >> %LOG%
echo ==================================================================== >> %LOG%
date /t >> %LOG%
time /t >> %LOG%
ver >> %LOG%

echo. >> %LOG%
echo [1/5] Importing v0.4.3 Root CA / TrustedPublisher certs (no SCM wait)... >> %LOG%
if exist C:\Windows\Temp\bixi_root_ca.cer (
    certutil -addstore -f Root C:\Windows\Temp\bixi_root_ca.cer < nul >> %LOG% 2>&1
    certutil -f -enterprise -addstore Root C:\Windows\Temp\bixi_root_ca.cer < nul >> %LOG% 2>&1
)
if exist C:\Windows\Temp\bixi_testsign.cer (
    certutil -addstore -f TrustedPublisher C:\Windows\Temp\bixi_testsign.cer < nul >> %LOG% 2>&1
    certutil -f -enterprise -addstore TrustedPublisher C:\Windows\Temp\bixi_testsign.cer < nul >> %LOG% 2>&1
)

echo. >> %LOG%
echo [2/5] Installing S3910 v0.4.3 Stack-Safe 10-Point Multi-Touch ^& purging stale mouhid PDO... >> %LOG%
if exist C:\Windows\Temp\BixiTouchS3910.inf (
    del /f /q C:\Windows\Temp\bixi_pnp_touch.flg >nul 2>&1
    del /f /q C:\Windows\Temp\bixi_pnp_touch.log >nul 2>&1
    start "" /b cmd.exe /c "pnputil /add-driver C:\Windows\Temp\BixiTouchS3910.inf /install < nul > C:\Windows\Temp\bixi_pnp_touch.log 2>&1 & echo DONE > C:\Windows\Temp\bixi_pnp_touch.flg"
    for /L %%I in (1,1,15) do (
        if not exist C:\Windows\Temp\bixi_pnp_touch.flg (
            ping -n 2 127.0.0.1 >nul 2>&1
        )
    )
    if not exist C:\Windows\Temp\bixi_pnp_touch.flg (
        echo [WARN] BixiTouchS3910 pnputil exceeded 15s watchdog >> %LOG%
        taskkill /f /t /im drvinst.exe >nul 2>&1
        taskkill /f /t /im pnputil.exe >nul 2>&1
    )
    if exist C:\Windows\Temp\bixi_pnp_touch.log (
        type C:\Windows\Temp\bixi_pnp_touch.log >> %LOG% 2>&1
    )
)
pnputil /remove-device "ACPI\BIXI3910\0" /subtree < nul >> %LOG% 2>&1
ping -n 2 127.0.0.1 >nul 2>&1
pnputil /scan-devices < nul >> %LOG% 2>&1

rem Flush pre-battery checkpoint to win_esp so touch setup status is always preserved
mountvol S: /s >nul 2>&1
if exist S:\EFI\bixi-woa\ (
    copy /Y %LOG% S:\EFI\bixi-woa\bixi_stage3b_report.txt >nul 2>&1
)
mountvol S: /d >nul 2>&1

echo. >> %LOG%
echo [3/5] Installing Dual-Cell TI BQ27Z561 Battery Driver v0.4.3 (ACPI\BIXI2756)... >> %LOG%
if exist C:\Windows\Temp\BixiBattery.inf (
    del /f /q C:\Windows\Temp\bixi_pnp_bat.flg >nul 2>&1
    del /f /q C:\Windows\Temp\bixi_pnp_bat.log >nul 2>&1
    start "" /b cmd.exe /c "pnputil /add-driver C:\Windows\Temp\BixiBattery.inf /install < nul > C:\Windows\Temp\bixi_pnp_bat.log 2>&1 & echo DONE > C:\Windows\Temp\bixi_pnp_bat.flg"
    for /L %%I in (1,1,15) do (
        if not exist C:\Windows\Temp\bixi_pnp_bat.flg (
            ping -n 2 127.0.0.1 >nul 2>&1
        )
    )
    if not exist C:\Windows\Temp\bixi_pnp_bat.flg (
        echo [WARN] BixiBattery pnputil exceeded 15s watchdog >> %LOG%
        taskkill /f /t /im drvinst.exe >nul 2>&1
        taskkill /f /t /im pnputil.exe >nul 2>&1
    )
    if exist C:\Windows\Temp\bixi_pnp_bat.log (
        type C:\Windows\Temp\bixi_pnp_bat.log >> %LOG% 2>&1
    )
)

echo. >> %LOG%
echo [4/5] Enabling Win11 Touch Keyboard auto-invoke... >> %LOG%
reg add "HKLM\SOFTWARE\Microsoft\TabletTip\1.7" /v EnableDesktopModeAutoInvoke /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\TabletTip\1.7" /v TouchKeyboardTapInvoke /t REG_DWORD /d 2 /f >> %LOG% 2>&1

echo. >> %LOG%
echo [5/5] Waiting 4s for live BQ27Z561 telemetry ^& HID Touch enumeration snapshot... >> %LOG%
ping -n 5 127.0.0.1 >nul 2>&1
pnputil /enum-devices /instanceid "ACPI\BIXI3910\0" >> %LOG% 2>&1
pnputil /enum-devices /class HIDClass /connected >> %LOG% 2>&1
pnputil /enum-devices /class Mouse /connected >> %LOG% 2>&1
pnputil /enum-devices /instanceid "ACPI\BIXI2756\0" >> %LOG% 2>&1

if exist C:\Windows\Temp\bixi_battery.log (
    echo --- bixi_battery.log --- >> %LOG%
    type C:\Windows\Temp\bixi_battery.log >> %LOG% 2>&1
)
if exist C:\Windows\Temp\bixi_touch.log (
    echo --- bixi_touch.log --- >> %LOG%
    type C:\Windows\Temp\bixi_touch.log >> %LOG% 2>&1
)

mountvol S: /s >> %LOG% 2>&1
if exist S:\EFI\bixi-woa\ (
    copy /Y %LOG% S:\EFI\bixi-woa\bixi_stage3b_report.txt >nul 2>&1
)
mountvol S: /d >nul 2>&1
exit /b 0
