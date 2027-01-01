@echo off
setlocal EnableDelayedExpansion

set PHASE=%~1
if "%PHASE%"=="" set PHASE=setupcomplete
set LOG=C:\Windows\Temp\bixi_win11_boot_report.txt
echo ==================================================================== >> %LOG%
echo  bixi-woa Stage 3A: Windows 11 ARM64 First-Boot Report [%PHASE%] >> %LOG%
echo ==================================================================== >> %LOG%
date /t >> %LOG%
time /t >> %LOG%
ver >> %LOG%

echo. >> %LOG%
echo [1/5] Importing bixi-woa driver certificate... >> %LOG%
if exist C:\Windows\Temp\bixi_testsign.cer (
    certutil -addstore -f Root C:\Windows\Temp\bixi_testsign.cer < nul >> %LOG% 2>&1
    certutil -addstore -f TrustedPublisher C:\Windows\Temp\bixi_testsign.cer < nul >> %LOG% 2>&1
    certutil -f -enterprise -addstore Root C:\Windows\Temp\bixi_testsign.cer < nul >> %LOG% 2>&1
    certutil -f -enterprise -addstore TrustedPublisher C:\Windows\Temp\bixi_testsign.cer < nul >> %LOG% 2>&1
)

echo. >> %LOG%
echo [2/5] Ensuring UFS 4.0 HS-Gear5 link adaptation service is active... >> %LOG%
sc query BixiUfsAdapt < nul >> %LOG% 2>&1
sc start BixiUfsAdapt < nul >> %LOG% 2>&1

echo. >> %LOG%
echo [3/5] Installing Synaptics S3910 inner display touch driver (20s non-blocking guard)... >> %LOG%
if exist C:\Windows\Temp\BixiTouchS3910.inf (
    del /f /q C:\Windows\Temp\bixi_pnp_done.flg >nul 2>&1
    del /f /q C:\Windows\Temp\bixi_pnputil.log >nul 2>&1
    start "" /b cmd.exe /c "pnputil /add-driver C:\Windows\Temp\BixiTouchS3910.inf /install < nul > C:\Windows\Temp\bixi_pnputil.log 2>&1 & echo DONE > C:\Windows\Temp\bixi_pnp_done.flg"
    for /L %%I in (1,1,20) do (
        if not exist C:\Windows\Temp\bixi_pnp_done.flg (
            ping -n 2 127.0.0.1 >nul 2>&1
        )
    )
    if not exist C:\Windows\Temp\bixi_pnp_done.flg (
        echo [WARN] pnputil exceeded 20s watchdog during %PHASE%; terminating child to prevent specialize hang >> %LOG%
        taskkill /f /t /im pnputil.exe >nul 2>&1
    )
    if exist C:\Windows\Temp\bixi_pnputil.log (
        type C:\Windows\Temp\bixi_pnputil.log >> %LOG% 2>&1
    )
)

echo. >> %LOG%
echo [4/5] Configuring power policy ^& zero-OTG touch keyboard... >> %LOG%
powercfg /h off >> %LOG% 2>&1
powercfg /change standby-timeout-ac 0 >> %LOG% 2>&1
powercfg /change standby-timeout-dc 0 >> %LOG% 2>&1
powercfg /change hibernate-timeout-ac 0 >> %LOG% 2>&1
powercfg /change hibernate-timeout-dc 0 >> %LOG% 2>&1
powercfg /change monitor-timeout-ac 15 >> %LOG% 2>&1
powercfg /change monitor-timeout-dc 15 >> %LOG% 2>&1
rem Lock Interrupt Routing (=4) under Gunyah hypervisor so Windows never steers line IRQs across cores
powercfg /setacvalueindex SCHEME_CURRENT 48672f38-7a9a-4bb2-8bf8-3d85be19de4e 2bfc24f9-5ea2-4801-8213-3dbae01aa39d 4 >> %LOG% 2>&1
powercfg /setdcvalueindex SCHEME_CURRENT 48672f38-7a9a-4bb2-8bf8-3d85be19de4e 2bfc24f9-5ea2-4801-8213-3dbae01aa39d 4 >> %LOG% 2>&1
powercfg /setactive SCHEME_CURRENT >> %LOG% 2>&1
net accounts /maxpwage:unlimited >> %LOG% 2>&1

reg add "HKLM\SOFTWARE\Microsoft\TabletTip\1.7" /v EnableDesktopModeAutoInvoke /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\TabletTip\1.7" /v TouchKeyboardTapInvoke /t REG_DWORD /d 2 /f >> %LOG% 2>&1
reg load HKU\BIXIDEF "C:\Users\Default\NTUSER.DAT" >> %LOG% 2>&1
if "!ERRORLEVEL!"=="0" (
    reg add "HKU\BIXIDEF\Software\Microsoft\TabletTip\1.7" /v TipbandDesiredVisibility /t REG_DWORD /d 1 /f >> %LOG% 2>&1
    reg unload HKU\BIXIDEF >> %LOG% 2>&1
)

echo. >> %LOG%
echo [5/5] Hardware ^& Storage Status Snapshot... >> %LOG%
pnputil /enum-devices /instanceid "ACPI\QCOM24A5\0" >> %LOG% 2>&1
pnputil /enum-devices /instanceid "ACPI\BIXI3910\0" >> %LOG% 2>&1
fsutil volume diskfree C: >> %LOG% 2>&1
if exist C:\Windows\Temp\bixi_ufs_adapt.txt (
    echo --- bixi_ufs_adapt.txt --- >> %LOG%
    type C:\Windows\Temp\bixi_ufs_adapt.txt >> %LOG%
)

(
echo select disk 0
echo select partition 35
echo assign letter=S noerr
) > C:\Windows\Temp\dp_esp_on.txt
diskpart /s C:\Windows\Temp\dp_esp_on.txt >nul 2>&1
if exist S:\EFI\bixi-woa\ (
    copy /Y %LOG% S:\EFI\bixi-woa\bixi_win11_boot_report.txt >nul 2>&1
)
(
echo select disk 0
echo select partition 35
echo remove letter=S noerr
) > C:\Windows\Temp\dp_esp_off.txt
diskpart /s C:\Windows\Temp\dp_esp_off.txt >nul 2>&1
exit /b 0
