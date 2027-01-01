@echo off
setlocal EnableDelayedExpansion

set LOG=C:\Windows\Temp\bixi_win11_boot_report.txt
echo ==================================================================== >> %LOG%
echo  bixi-woa Stage 3A: Direct-to-Desktop OOBE Finalizer (v0.3.14) >> %LOG%
echo ==================================================================== >> %LOG%
date /t >> %LOG%
time /t >> %LOG%
ver >> %LOG%

echo. >> %LOG%
echo [1/5] Waiting for SAM / ProfSvc readiness... >> %LOG%
for /L %%I in (1,1,15) do (
    net start SamSs < nul >> %LOG% 2>&1
    net user >nul 2>&1 && goto :sam_ready
    ping -n 2 127.0.0.1 >nul 2>&1
)
:sam_ready
net start ProfSvc < nul >> %LOG% 2>&1

echo. >> %LOG%
echo [2/5] Creating and activating local Administrator account "bixi"... >> %LOG%
set TARGET_USER=bixi
net user bixi "" /add /active:yes < nul >> %LOG% 2>&1
net user bixi "" /active:yes < nul >> %LOG% 2>&1
net localgroup Administrators bixi /add < nul >> %LOG% 2>&1
net accounts /maxpwage:unlimited < nul >> %LOG% 2>&1
net user bixi < nul >> %LOG% 2>&1
if errorlevel 1 (
    echo [WARN] Failed to verify local user bixi; activating built-in Administrator fallback >> %LOG%
    set TARGET_USER=Administrator
    net user Administrator "" /active:yes < nul >> %LOG% 2>&1
)
net user defaultuser0 /delete < nul >> %LOG% 2>&1

echo. >> %LOG%
echo [3/5] Marking Windows 11 Setup/OOBE complete and arming AutoAdminLogon... >> %LOG%
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Setup\State" /v ImageState /t REG_SZ /d "IMAGE_STATE_COMPLETE" /f >> %LOG% 2>&1
if not exist C:\Windows\Setup\State mkdir C:\Windows\Setup\State >nul 2>&1
(
    echo [State]
    echo ImageState=IMAGE_STATE_COMPLETE
) > C:\Windows\Setup\State\State.ini

reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE" /v BypassNRO /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE" /v SkipMachineOOBE /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE" /v SkipUserOOBE /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE" /v LaunchUserOOBE /t REG_DWORD /d 0 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE" /v PrivacyConsentStatus /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE" /v SetupDisplayedEula /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE" /v DefaultAccountAction /t REG_DWORD /d 0 /f >> %LOG% 2>&1
reg delete "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE" /v DefaultAccountSAMName /f >nul 2>&1

reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\PasswordLess\Device" /v DevicePasswordLessBuildVersion /t REG_DWORD /d 0 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System" /v EnableFirstLogonAnimation /t REG_DWORD /d 0 /f >> %LOG% 2>&1

reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v AutoAdminLogon /t REG_SZ /d "1" /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v ForceAutoLogon /t REG_SZ /d "1" /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v DefaultUserName /t REG_SZ /d "%TARGET_USER%" /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v DefaultPassword /t REG_SZ /d "" /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v DefaultDomainName /t REG_SZ /d "%COMPUTERNAME%" /f >> %LOG% 2>&1
reg delete "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v AutoLogonCount /f >nul 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v Shell /t REG_SZ /d "explorer.exe" /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v Userinit /t REG_SZ /d "C:\Windows\system32\userinit.exe," /f >> %LOG% 2>&1

reg add "HKLM\SYSTEM\Setup\Status\ChildCompletion" /v setup.exe /t REG_DWORD /d 3 /f >> %LOG% 2>&1
reg add "HKLM\SYSTEM\Setup\Status\SysprepStatus" /v CleanupState /t REG_DWORD /d 2 /f >> %LOG% 2>&1
reg add "HKLM\SYSTEM\Setup\Status\SysprepStatus" /v GeneralizationState /t REG_DWORD /d 7 /f >> %LOG% 2>&1
reg add "HKLM\SYSTEM\Setup" /v SystemSetupInProgress /t REG_DWORD /d 0 /f >> %LOG% 2>&1
reg add "HKLM\SYSTEM\Setup" /v OOBEInProgress /t REG_DWORD /d 0 /f >> %LOG% 2>&1
reg add "HKLM\SYSTEM\Setup" /v SetupType /t REG_DWORD /d 0 /f >> %LOG% 2>&1
reg add "HKLM\SYSTEM\Setup" /v SetupPhase /t REG_DWORD /d 0 /f >> %LOG% 2>&1
reg add "HKLM\SYSTEM\Setup" /v RestartSetup /t REG_DWORD /d 0 /f >> %LOG% 2>&1
reg add "HKLM\SYSTEM\Setup" /v SetupShutdownRequired /t REG_DWORD /d 0 /f >> %LOG% 2>&1
reg add "HKLM\SYSTEM\Setup" /v CmdLine /t REG_SZ /d "" /f >> %LOG% 2>&1

echo. >> %LOG%
echo [4/5] Running BixiFirstBoot hardware/touch/power snapshot... >> %LOG%
if exist C:\Windows\Temp\BixiFirstBoot.cmd (
    call C:\Windows\Temp\BixiFirstBoot.cmd finishoobe
)

echo. >> %LOG%
echo [5/5] Final Setup/Winlogon verification ^& ESP log flush... >> %LOG%
net user >> %LOG% 2>&1
reg query "HKLM\SYSTEM\Setup" /v SystemSetupInProgress >> %LOG% 2>&1
reg query "HKLM\SYSTEM\Setup" /v SetupType >> %LOG% 2>&1
reg query "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v DefaultUserName >> %LOG% 2>&1
reg query "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v AutoAdminLogon >> %LOG% 2>&1

mountvol S: /s >nul 2>&1
if exist S:\EFI\bixi-woa\ (
    copy /Y %LOG% S:\EFI\bixi-woa\bixi_win11_boot_report.txt >nul 2>&1
)
mountvol S: /d >nul 2>&1

echo [OK] BixiFinishOobe complete -> handing off to Winlogon (%TARGET_USER%) >> %LOG%
exit /b 0
