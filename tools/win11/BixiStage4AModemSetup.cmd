@echo off
setlocal EnableExtensions

REM Disarm one-shot setup hook FIRST so a crash can never boot-loop Windows
reg add HKLM\SYSTEM\Setup /v SetupType /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v CmdLine /t REG_SZ /d "" /f >nul 2>&1

set LOG=C:\Windows\Temp\bixi_stage4a_modem_report.txt
set FWDIR=C:\BixiFw\modem
set LOGDIR=C:\BixiLogs

if not exist "%LOGDIR%" mkdir "%LOGDIR%" >nul 2>&1
if not exist "%FWDIR%" mkdir "%FWDIR%" >nul 2>&1

echo ==================================================================== > %LOG%
echo  bixi-woa Stage 4A v0.6.4: Snapdragon X80 5G Modem (BixiModem.sys) >> %LOG%
echo  Safety: UFS EFS partitions strictly READ-ONLY via RAM shadow >> %LOG%
echo ==================================================================== >> %LOG%
date /t >> %LOG%
time /t >> %LOG%
ver >> %LOG%

echo. >> %LOG%
echo [1/4] Checking phone-extracted read-only modem firmware in %FWDIR%... >> %LOG%
if exist C:\Windows\Temp\bixi_modem_fw.tar (
    C:\Windows\System32\tar.exe -xf C:\Windows\Temp\bixi_modem_fw.tar -C "%FWDIR%" >> %LOG% 2>&1
    del /f /q C:\Windows\Temp\bixi_modem_fw.tar >nul 2>&1
)
if exist C:\Windows\Temp\bixi_modem_extra.tar (
    echo [SYNC] Extracting supplemental MPSS DMM/TFTP modules into %FWDIR%... >> %LOG%
    C:\Windows\System32\tar.exe -xf C:\Windows\Temp\bixi_modem_extra.tar -C "%FWDIR%" >> %LOG% 2>&1
    del /f /q C:\Windows\Temp\bixi_modem_extra.tar >nul 2>&1
) else (
    echo [FAST] Reusing already-extracted %FWDIR% firmware >> %LOG%
)
echo --- Modem Firmware Check --- >> %LOG%
if exist "%FWDIR%\modem.mdt" echo [OK] modem.mdt present >> %LOG%
if exist "%FWDIR%\modem_dtb.mdt" echo [OK] modem_dtb.mdt present >> %LOG%
if exist "%FWDIR%\efs\modemst1.bin" echo [OK] efs\modemst1.bin present >> %LOG%

echo. >> %LOG%
echo [2/4] Ensuring BixiModem.sys v0.6.4 kernel service (start= auto)... >> %LOG%
set NEED_START=0
sc query BixiModem | findstr /I "RUNNING" >nul 2>&1
if errorlevel 1 set NEED_START=1
reg query HKLM\SYSTEM\CurrentControlSet\Services\BixiModem\Parameters /v Skipped 2>nul | findstr /I "0x1 0x2" >nul 2>&1
if not errorlevel 1 (
    echo [HEAL] Clearing previous StartTries/Skipped guard and restarting BixiModem... >> %LOG%
    sc stop BixiModem >> %LOG% 2>&1
    ping -n 3 127.0.0.1 >nul 2>&1
    set NEED_START=1
)
if "%NEED_START%"=="1" (
    if exist C:\Windows\Temp\BixiModem.sys (
        copy /Y C:\Windows\Temp\BixiModem.sys C:\Windows\System32\drivers\BixiModem.sys >> %LOG% 2>&1
    ) else (
        echo [ERROR] C:\Windows\Temp\BixiModem.sys not found >> %LOG%
    )
    sc query BixiModem >nul 2>&1
    if errorlevel 1 (
        sc create BixiModem binPath= C:\Windows\System32\drivers\BixiModem.sys type= kernel start= auto DisplayName= "bixi Snapdragon X80 5G Modem" >> %LOG% 2>&1
    ) else (
        sc config BixiModem binPath= C:\Windows\System32\drivers\BixiModem.sys type= kernel start= auto >> %LOG% 2>&1
    )
    reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiModem\Parameters /v Enabled /t REG_DWORD /d 1 /f >nul 2>&1
    reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiModem\Parameters /v StartTries /t REG_DWORD /d 0 /f >nul 2>&1
    reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiModem\Parameters /v Skipped /t REG_DWORD /d 0 /f >nul 2>&1
    del /f /q "%LOGDIR%\bixi_modem.log" >nul 2>&1

    echo. >> %LOG%
    echo [3/4] Starting BixiModem live and waiting 32s for MPSS PAS + TFTP MCFG + QMI 5GA/LTE... >> %LOG%
    sc start BixiModem >> %LOG% 2>&1
) else (
    echo [OK] BixiModem v0.6.4 already RUNNING from pre-updated System32\drivers\BixiModem.sys >> %LOG%
    echo. >> %LOG%
    echo [3/4] Waiting 32s for MPSS PAS + TFTP MCFG + QMI 5GA/LTE... >> %LOG%
)
ping -n 33 127.0.0.1 >nul 2>&1

echo. >> %LOG%
echo [4/4] Capturing live BixiModem telemetry & log... >> %LOG%
sc query BixiModem >> %LOG% 2>&1
echo --- BixiModem Registry Telemetry --- >> %LOG%
reg query HKLM\SYSTEM\CurrentControlSet\Services\BixiModem\Parameters >> %LOG% 2>&1
echo --- C:\BixiLogs\bixi_modem.log --- >> %LOG%
if exist "%LOGDIR%\bixi_modem.log" (
    type "%LOGDIR%\bixi_modem.log" >> %LOG% 2>&1
) else (
    echo [WARN] bixi_modem.log not created yet >> %LOG%
)

copy /Y %LOG% "%LOGDIR%\bixi_stage4a_modem_report.txt" >nul 2>&1
mountvol S: /s >> %LOG% 2>&1
if exist S:\EFI\bixi-woa\ (
    copy /Y %LOG% S:\EFI\bixi-woa\bixi_stage4a_modem_report.txt >nul 2>&1
    if exist "%LOGDIR%\bixi_modem.log" copy /Y "%LOGDIR%\bixi_modem.log" S:\EFI\bixi-woa\bixi_modem.log >nul 2>&1
)
mountvol S: /d >nul 2>&1

echo [DONE] Stage 4A report exported; rebooting cleanly... >> %LOG%
shutdown /r /t 2 /f >nul 2>&1
ping -n 10 127.0.0.1 >nul 2>&1
exit /b 0
