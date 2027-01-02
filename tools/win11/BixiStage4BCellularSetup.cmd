@echo off
setlocal EnableDelayedExpansion

REM Strictly one-shot direct-to-desktop hook: disarm SetupType=2 FIRST so Windows enters desktop cleanly
reg add HKLM\SYSTEM\Setup /v SystemSetupInProgress /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v OOBEInProgress /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v SetupType /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v SetupPhase /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v RestartSetup /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v SetupShutdownRequired /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v CmdLine /t REG_SZ /d "" /f >nul 2>&1

set LOG=C:\Windows\Temp\bixi_stage4b_cellular_report.txt
set STAGE=C:\Windows\Temp\BixiStage4B
set FWDIR=C:\BixiFw\modem
set LOGDIR=C:\BixiLogs

if not exist "%LOGDIR%" mkdir "%LOGDIR%" >nul 2>&1
if not exist "%FWDIR%" mkdir "%FWDIR%" >nul 2>&1

echo ==================================================================== > %LOG%
echo  bixi-woa Stage 4B v0.8.4: Windows 11 Native 5G Mobile Broadband    >> %LOG%
echo  MBBCx 1.0 + NetAdapterCx 2.0 + MBIMEx 2.0 + Live 5G Signal Bars    >> %LOG%
echo ==================================================================== >> %LOG%
date /t >> %LOG%
time /t >> %LOG%
ver >> %LOG%

echo. >> %LOG%
echo [0/4] Verifying C:\Users\bixi user profile hives (kernel RegLoadKey) and ProfileList... >> %LOG%
if exist "C:\Users\bixi" (
    attrib -h -s -r "C:\Users\bixi\NTUSER.DAT*" >nul 2>&1
    del /f /q "C:\Users\bixi\NTUSER.DAT*.TxR.*" >nul 2>&1
    del /f /q "C:\Users\bixi\NTUSER.DAT*.TM.blf" >nul 2>&1
    del /f /q "C:\Users\bixi\NTUSER.DAT*.TMContainer*.regtrans-ms" >nul 2>&1
    set NTUSER_OK=0
    if exist "C:\Users\bixi\NTUSER.DAT" (
        reg load HKU\BixiTestHive "C:\Users\bixi\NTUSER.DAT" >> %LOG% 2>&1
        if not errorlevel 1 (
            reg unload HKU\BixiTestHive >> %LOG% 2>&1
            set NTUSER_OK=1
            echo [OK] C:\Users\bixi\NTUSER.DAT passed live kernel RegLoadKey >> %LOG%
        ) else (
            echo [WARN] C:\Users\bixi\NTUSER.DAT failed RegLoadKey, retrying without dirty LOG1/LOG2... >> %LOG%
            if not exist "C:\Users\bixi\NTUSER_corrupt_bak" mkdir "C:\Users\bixi\NTUSER_corrupt_bak" >nul 2>&1
            xcopy /H /R /Y "C:\Users\bixi\NTUSER.DAT*" "C:\Users\bixi\NTUSER_corrupt_bak\" >nul 2>&1
            del /f /q "C:\Users\bixi\NTUSER.DAT.LOG1" "C:\Users\bixi\NTUSER.DAT.LOG2" >nul 2>&1
            reg load HKU\BixiTestHive "C:\Users\bixi\NTUSER.DAT" >> %LOG% 2>&1
            if not errorlevel 1 (
                reg unload HKU\BixiTestHive >> %LOG% 2>&1
                set NTUSER_OK=1
                echo [OK] C:\Users\bixi\NTUSER.DAT recovered cleanly after clearing dirty LOG1/LOG2 >> %LOG%
            )
        )
    )
    if "!NTUSER_OK!"=="0" (
        echo [REPAIR] Replacing corrupt C:\Users\bixi\NTUSER.DAT from C:\Users\Default\NTUSER.DAT, user files preserved... >> %LOG%
        if not exist "C:\Users\bixi\NTUSER_corrupt_bak" mkdir "C:\Users\bixi\NTUSER_corrupt_bak" >nul 2>&1
        xcopy /H /R /Y "C:\Users\bixi\NTUSER.DAT*" "C:\Users\bixi\NTUSER_corrupt_bak\" >nul 2>&1
        del /f /q "C:\Users\bixi\NTUSER.DAT" "C:\Users\bixi\NTUSER.DAT.LOG1" "C:\Users\bixi\NTUSER.DAT.LOG2" >nul 2>&1
        xcopy /H /R /Y "C:\Users\Default\NTUSER.DAT" "C:\Users\bixi\" >> %LOG% 2>&1
        attrib -h -s -r "C:\Users\bixi\NTUSER.DAT" >nul 2>&1
        icacls "C:\Users\bixi\NTUSER.DAT" /setowner "bixi" >> %LOG% 2>&1
        icacls "C:\Users\bixi\NTUSER.DAT" /grant "bixi:(F)" /grant "SYSTEM:(F)" /grant "Administrators:(F)" >> %LOG% 2>&1
        reg load HKU\BixiTestHive "C:\Users\bixi\NTUSER.DAT" >> %LOG% 2>&1
        if not errorlevel 1 (
            reg unload HKU\BixiTestHive >> %LOG% 2>&1
            echo [OK] Replaced C:\Users\bixi\NTUSER.DAT passed live kernel RegLoadKey >> %LOG%
        ) else (
            echo [ERROR] Replaced C:\Users\bixi\NTUSER.DAT still failed RegLoadKey >> %LOG%
        )
    )
    attrib +h +s "C:\Users\bixi\NTUSER.DAT" >nul 2>&1

    if exist "C:\Users\bixi\AppData\Local\Microsoft\Windows\UsrClass.dat" (
        attrib -h -s -r "C:\Users\bixi\AppData\Local\Microsoft\Windows\UsrClass.dat*" >nul 2>&1
        del /f /q "C:\Users\bixi\AppData\Local\Microsoft\Windows\UsrClass.dat*.TxR.*" >nul 2>&1
        reg load HKU\BixiTestUsr "C:\Users\bixi\AppData\Local\Microsoft\Windows\UsrClass.dat" >> %LOG% 2>&1
        if not errorlevel 1 (
            reg unload HKU\BixiTestUsr >> %LOG% 2>&1
            echo [OK] UsrClass.dat passed live kernel RegLoadKey >> %LOG%
        ) else (
            echo [REPAIR] Backing up and removing corrupt UsrClass.dat so Windows recreates it cleanly... >> %LOG%
            if not exist "C:\Users\bixi\NTUSER_corrupt_bak" mkdir "C:\Users\bixi\NTUSER_corrupt_bak" >nul 2>&1
            xcopy /H /R /Y "C:\Users\bixi\AppData\Local\Microsoft\Windows\UsrClass.dat*" "C:\Users\bixi\NTUSER_corrupt_bak\" >nul 2>&1
            del /f /q "C:\Users\bixi\AppData\Local\Microsoft\Windows\UsrClass.dat" "C:\Users\bixi\AppData\Local\Microsoft\Windows\UsrClass.dat.LOG*" >nul 2>&1
        )
    )
)

set "PL=HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList"
for /f "delims=" %%K in ('reg query "%PL%" 2^>nul ^| findstr /I /L /E ".bak"') do (
    set "BAKKEY=%%K"
    set "ORIGKEY=!BAKKEY:.bak=!"
    echo [REPAIR] Restoring ProfileList backup !BAKKEY! -^> !ORIGKEY! >> %LOG%
    reg delete "!ORIGKEY!" /f >> %LOG% 2>&1
    reg copy "!BAKKEY!" "!ORIGKEY!" /s /f >> %LOG% 2>&1
    reg delete "!BAKKEY!" /f >> %LOG% 2>&1
)
for /f "delims=" %%K in ('reg query "%PL%" 2^>nul ^| findstr /I /L "S-1-5-21-"') do (
    reg query "%%K" /v ProfileImagePath 2>nul | findstr /I /L /C:"\Users\bixi" /C:"\Users\TEMP" >nul 2>&1
    if not errorlevel 1 (
        reg add "%%K" /v ProfileImagePath /t REG_EXPAND_SZ /d "C:\Users\bixi" /f >> %LOG% 2>&1
        reg add "%%K" /v State /t REG_DWORD /d 0 /f >> %LOG% 2>&1
        reg add "%%K" /v RefCount /t REG_DWORD /d 0 /f >> %LOG% 2>&1
        echo [OK] ProfileList %%K pinned to C:\Users\bixi State=0 RefCount=0 >> %LOG%
    )
)
reg query "%PL%" /s >> %LOG% 2>&1

echo. >> %LOG%
echo [1/4] Verifying read-only MPSS + IPA v5.5 firmware in %FWDIR%... >> %LOG%
if exist C:\Windows\Temp\bixi_modem_fw.tar (
    C:\Windows\System32\tar.exe -xf C:\Windows\Temp\bixi_modem_fw.tar -C "%FWDIR%" >> %LOG% 2>&1
    del /f /q C:\Windows\Temp\bixi_modem_fw.tar >nul 2>&1
)
if exist C:\Windows\Temp\bixi_modem_extra.tar (
    C:\Windows\System32\tar.exe -xf C:\Windows\Temp\bixi_modem_extra.tar -C "%FWDIR%" >> %LOG% 2>&1
    del /f /q C:\Windows\Temp\bixi_modem_extra.tar >nul 2>&1
)
if exist "%FWDIR%\modem.mdt" echo [OK] modem.mdt present >> %LOG%
if exist "%FWDIR%\modem_dtb.mdt" echo [OK] modem_dtb.mdt present >> %LOG%
if exist "%FWDIR%\ipa_fws.mdt" echo [OK] ipa_fws.mdt present >> %LOG%
if exist "%FWDIR%\efs\modemst1.bin" echo [OK] efs\modemst1.bin present >> %LOG%

echo. >> %LOG%
echo [2/4] Ensuring BixiModem.sys (MPSS + IPA v5.5 + MBBCx Link v0x00010002) is active... >> %LOG%
set NEED_MODEM_START=0
if exist C:\Windows\Temp\BixiModem.sys (
    if exist C:\Windows\System32\drivers\BixiModem.sys (
        fc /b C:\Windows\Temp\BixiModem.sys C:\Windows\System32\drivers\BixiModem.sys >nul 2>&1
        if errorlevel 1 (
            echo [INFO] Updating System32\drivers\BixiModem.sys... >> %LOG%
            sc stop BixiModem >> %LOG% 2>&1
            ping -n 3 127.0.0.1 >nul 2>&1
            set NEED_MODEM_START=1
        )
    ) else (
        set NEED_MODEM_START=1
    )
)
sc query BixiModem | findstr /I "RUNNING" >nul 2>&1
if errorlevel 1 set NEED_MODEM_START=1
reg query HKLM\SYSTEM\CurrentControlSet\Services\BixiModem\Parameters /v Skipped 2>nul | findstr /I "0x1 0x2" >nul 2>&1
if not errorlevel 1 (
    sc stop BixiModem >> %LOG% 2>&1
    ping -n 3 127.0.0.1 >nul 2>&1
    set NEED_MODEM_START=1
)
if "%NEED_MODEM_START%"=="1" (
    if exist C:\Windows\Temp\BixiModem.sys (
        copy /Y C:\Windows\Temp\BixiModem.sys C:\Windows\System32\drivers\BixiModem.sys >> %LOG% 2>&1
    )
    sc query BixiModem >nul 2>&1
    if errorlevel 1 (
        sc create BixiModem binPath= C:\Windows\System32\drivers\BixiModem.sys type= kernel start= auto DisplayName= "bixi Snapdragon X80 5G Modem & IPA v5.5" >> %LOG% 2>&1
    ) else (
        sc config BixiModem binPath= C:\Windows\System32\drivers\BixiModem.sys type= kernel start= auto >> %LOG% 2>&1
    )
    reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiModem\Parameters /v Enabled /t REG_DWORD /d 1 /f >nul 2>&1
    reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiModem\Parameters /v StartTries /t REG_DWORD /d 0 /f >nul 2>&1
    reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiModem\Parameters /v Skipped /t REG_DWORD /d 0 /f >nul 2>&1
    del /f /q "%LOGDIR%\bixi_modem.log" >nul 2>&1
    sc start BixiModem >> %LOG% 2>&1
) else (
    echo [OK] BixiModem already RUNNING from System32\drivers\BixiModem.sys >> %LOG%
)

echo. >> %LOG%
echo [3/4] Installing BixiCell v0.8.4 Native Windows 11 MBBCx 5G Cellular driver... >> %LOG%
if exist "%STAGE%" rmdir /s /q "%STAGE%" >nul 2>&1
mkdir "%STAGE%" >> %LOG% 2>&1
if exist C:\Windows\Temp\bixi-stage4b-cellular.tar.gz (
    C:\Windows\System32\tar.exe -xzf C:\Windows\Temp\bixi-stage4b-cellular.tar.gz -C "%STAGE%" >> %LOG% 2>&1
) else (
    echo [ERROR] C:\Windows\Temp\bixi-stage4b-cellular.tar.gz not found >> %LOG%
)

if exist "%STAGE%\bixi_root_ca.cer" (
    certutil -addstore -f Root "%STAGE%\bixi_root_ca.cer" < nul >> %LOG% 2>&1
    certutil -f -enterprise -addstore Root "%STAGE%\bixi_root_ca.cer" < nul >> %LOG% 2>&1
)
if exist "%STAGE%\bixi_testsign.cer" (
    certutil -addstore -f TrustedPublisher "%STAGE%\bixi_testsign.cer" < nul >> %LOG% 2>&1
    certutil -f -enterprise -addstore TrustedPublisher "%STAGE%\bixi_testsign.cer" < nul >> %LOG% 2>&1
)

REM Refresh ACPI\BIXI5000\0 cleanly (old BixiCell was disarmed with Arm=0 offline so removal is instant)
call :RunWatchdog "pnputil /remove-device ""ACPI\BIXI5000\0""" bixi_pnp_rm_acpi 12
call :RunWatchdog "pnputil /remove-device ""ROOT\BIXICELL\0000""" bixi_pnp_rm_root 6

REM Re-arm BixiCell for v0.8.4, install driver first, then start NdisUio + WwanSvc
reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiCell\Parameters /v Arm /t REG_DWORD /d 2 /f >nul 2>&1
sc config WwanSvc start= auto >> %LOG% 2>&1

if exist "%STAGE%\BixiCell\BixiCell.inf" (
    call :RunWatchdog "pnputil /add-driver ""%STAGE%\BixiCell\BixiCell.inf"" /install" bixi_pnp_cell 25
    call :RunWatchdog "pnputil /scan-devices" bixi_pnp_scan 15
) else (
    echo [ERROR] "%STAGE%\BixiCell\BixiCell.inf" missing >> %LOG%
)

reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiCell\Parameters /v Arm /t REG_DWORD /d 2 /f >nul 2>&1
ping -n 4 127.0.0.1 >nul 2>&1
call :RunWatchdog "net start NdisUio" bixi_ndisuio_start 8
call :RunWatchdog "net start WwanSvc" bixi_wwan_start1 10

echo. >> %LOG%
echo [4/4] Enabling native 5G Cellular auto-connect, capturing snapshot, and entering Windows 11 Desktop... >> %LOG%
ping -n 10 127.0.0.1 >nul 2>&1
netsh mbn show interface 2>&1 | findstr /I "GUID" >nul 2>&1
if errorlevel 1 (
    echo [INFO] WwanSvc did not enumerate MB interface yet, bouncing WwanSvc once... >> %LOG%
    call :RunWatchdog "net stop WwanSvc /y" bixi_wwan_stop 10
    ping -n 2 127.0.0.1 >nul 2>&1
    call :RunWatchdog "net start WwanSvc" bixi_wwan_start2 10
    ping -n 8 127.0.0.1 >nul 2>&1
)
netsh mbn set dataenablement interface=* profileset=internet mode=yes >> %LOG% 2>&1
netsh mbn set acstate interface=* state=auto >> %LOG% 2>&1
ping -n 5 127.0.0.1 >nul 2>&1
pnputil /enum-devices /instanceid "ACPI\BIXI5000\0" >> %LOG% 2>&1
pnputil /enum-devices /class Net /connected >> %LOG% 2>&1
sc query BixiModem >> %LOG% 2>&1
sc query BixiCell >> %LOG% 2>&1
sc query WwanSvc >> %LOG% 2>&1
sc qc WwanSvc >> %LOG% 2>&1
sc query NdisUio >> %LOG% 2>&1
reg query HKLM\SYSTEM\CurrentControlSet\Services\BixiModem\Parameters >> %LOG% 2>&1
reg query HKLM\SYSTEM\CurrentControlSet\Services\BixiCell\Parameters >> %LOG% 2>&1
netsh mbn show interface >> %LOG% 2>&1
netsh mbn show radio interface=* >> %LOG% 2>&1
netsh mbn show signal interface=* >> %LOG% 2>&1
netsh mbn show profiles >> %LOG% 2>&1
netsh mbn show connection interface=* >> %LOG% 2>&1
ipconfig /all >> %LOG% 2>&1
echo --- WWAN-SVC Operational (last 25 events) --- >> %LOG%
wevtutil qe Microsoft-Windows-WWAN-SVC-Events/Operational /c:25 /rd:true /f:text >> %LOG% 2>&1
if exist "%LOGDIR%\bixi_modem.log" (
    echo --- C:\BixiLogs\bixi_modem.log --- >> %LOG%
    type "%LOGDIR%\bixi_modem.log" >> %LOG% 2>&1
)

copy /Y %LOG% "%LOGDIR%\bixi_stage4b_cellular_report.txt" >nul 2>&1
mountvol S: /s >nul 2>&1
if exist S:\EFI\bixi-woa\ (
    copy /Y %LOG% S:\EFI\bixi-woa\bixi_stage4b_cellular_report.txt >nul 2>&1
    if exist "%LOGDIR%\bixi_modem.log" copy /Y "%LOGDIR%\bixi_modem.log" S:\EFI\bixi-woa\bixi_modem.log >nul 2>&1
)
mountvol S: /d >nul 2>&1

echo [OK] Stage 4B v0.8.4 native 5G Cellular setup complete -> continuing directly to Windows 11 Desktop! >> %LOG%
exit /b 0

:RunWatchdog
set "RUN_CMD=%~1"
set "TAG=%~2"
set "WAIT_SEC=%~3"
del /f /q "C:\Windows\Temp\%TAG%.flg" >nul 2>&1
del /f /q "C:\Windows\Temp\%TAG%.log" >nul 2>&1
start "" /b cmd.exe /c "%RUN_CMD% < nul > C:\Windows\Temp\%TAG%.log 2>&1 & echo DONE > C:\Windows\Temp\%TAG%.flg"
for /L %%I in (1,1,%WAIT_SEC%) do (
    if not exist "C:\Windows\Temp\%TAG%.flg" (
        ping -n 2 127.0.0.1 >nul 2>&1
    )
)
if not exist "C:\Windows\Temp\%TAG%.flg" (
    echo [WARN] %TAG% exceeded %WAIT_SEC%s watchdog >> %LOG%
    taskkill /f /t /im drvinst.exe >nul 2>&1
    taskkill /f /t /im pnputil.exe >nul 2>&1
)
if exist "C:\Windows\Temp\%TAG%.log" (
    type "C:\Windows\Temp\%TAG%.log" >> %LOG% 2>&1
)
exit /b 0
