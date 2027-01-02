@echo off
setlocal EnableDelayedExpansion

rem Strictly one-shot: disarm SetupType=2 immediately before doing any work
reg add HKLM\SYSTEM\Setup /v SystemSetupInProgress /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v SetupType /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\Setup /v CmdLine /t REG_SZ /d "" /f >nul 2>&1

set LOG=C:\Windows\Temp\bixi_stage3c_report.txt
set STAGE=C:\Windows\Temp\BixiStage3C
set FWDIR=C:\BixiFw
set VKDIR=C:\Program Files\nxgpu

echo ==================================================================== > %LOG%
echo  bixi-woa Stage 3C v0.5.0: Adreno 830 GPU + WCN7860 BT 5.4 + Wi-Fi >> %LOG%
echo ==================================================================== >> %LOG%
date /t >> %LOG%
time /t >> %LOG%
ver >> %LOG%

echo. >> %LOG%
echo [1/9] Unpacking phone-extracted bixi firmware into %FWDIR% and Stage 3C drivers into %STAGE%... >> %LOG%
if not exist "%FWDIR%" mkdir "%FWDIR%" >> %LOG% 2>&1
if exist C:\Windows\Temp\bixi_fw.tar (
    C:\Windows\System32\tar.exe -xf C:\Windows\Temp\bixi_fw.tar -C "%FWDIR%" >> %LOG% 2>&1
) else (
    echo [WARN] C:\Windows\Temp\bixi_fw.tar not found >> %LOG%
)
if exist "%STAGE%" rmdir /s /q "%STAGE%" >nul 2>&1
mkdir "%STAGE%" >> %LOG% 2>&1
if exist C:\Windows\Temp\bixi-stage3c-drivers.tar.gz (
    C:\Windows\System32\tar.exe -xzf C:\Windows\Temp\bixi-stage3c-drivers.tar.gz -C "%STAGE%" >> %LOG% 2>&1
) else (
    echo [ERROR] C:\Windows\Temp\bixi-stage3c-drivers.tar.gz not found >> %LOG%
)
echo --- Firmware inventory (%FWDIR%) --- >> %LOG%
dir /s /b "%FWDIR%" >> %LOG% 2>&1

echo. >> %LOG%
echo [2/9] Importing bixi-woa Root CA / TrustedPublisher certs... >> %LOG%
if exist C:\Windows\Temp\bixi_root_ca.cer (
    certutil -addstore -f Root C:\Windows\Temp\bixi_root_ca.cer < nul >> %LOG% 2>&1
    certutil -f -enterprise -addstore Root C:\Windows\Temp\bixi_root_ca.cer < nul >> %LOG% 2>&1
)
if exist C:\Windows\Temp\bixi_testsign.cer (
    certutil -addstore -f TrustedPublisher C:\Windows\Temp\bixi_testsign.cer < nul >> %LOG% 2>&1
    certutil -f -enterprise -addstore TrustedPublisher C:\Windows\Temp\bixi_testsign.cer < nul >> %LOG% 2>&1
)

echo. >> %LOG%
echo [3/9] Disabling Windows Update (anti-brick) ^& locking SM8750 Gunyah IRQ routing (Mode=4)... >> %LOG%
reg add "HKLM\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate" /v DoNotConnectToWindowsUpdateInternetLocations /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate" /v ExcludeWUDriversInQualityUpdate /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate" /v DisableWindowsUpdateAccess /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate\AU" /v NoAutoUpdate /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate\AU" /v AUOptions /t REG_DWORD /d 1 /f >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\DriverSearching" /v SearchOrderConfig /t REG_DWORD /d 0 /f >> %LOG% 2>&1
for %%S in (wuauserv UsoSvc WaaSMedicSvc) do (
    sc stop %%S >nul 2>&1
    sc config %%S start= disabled >nul 2>&1
    reg add "HKLM\SYSTEM\CurrentControlSet\Services\%%S" /v Start /t REG_DWORD /d 4 /f >> %LOG% 2>&1
)
set SUB_INT=48672f38-7a9a-4bb2-8bf8-3d85be19de4e
set SET_MODE=2bfc24f9-5ea2-4801-8213-3dbae01aa39d
powercfg /setacvalueindex SCHEME_CURRENT %SUB_INT% %SET_MODE% 4 >> %LOG% 2>&1
powercfg /setdcvalueindex SCHEME_CURRENT %SUB_INT% %SET_MODE% 4 >> %LOG% 2>&1
for /f "tokens=4" %%G in ('powercfg /list ^| findstr /i "GUID"') do (
    powercfg /setacvalueindex %%G %SUB_INT% %SET_MODE% 4 >nul 2>&1
    powercfg /setdcvalueindex %%G %SUB_INT% %SET_MODE% 4 >nul 2>&1
)
powercfg /setactive SCHEME_CURRENT >> %LOG% 2>&1
powercfg /qh SCHEME_CURRENT %SUB_INT% %SET_MODE% >> %LOG% 2>&1

echo. >> %LOG%
echo [4/9] Installing WCN7860 Bluetooth 5.4 Bus Driver (BixiBt.inf / ACPI\BIXI7860)... >> %LOG%
if exist "%STAGE%\BixiBt\BixiBt.inf" (
    call :InstallInf "%STAGE%\BixiBt\BixiBt.inf" bixi_pnp_bt 20
) else (
    echo [WARN] Missing BixiBt.inf >> %LOG%
)

echo. >> %LOG%
echo [5/9] Installing WCN7860 Wi-Fi PCIe Transport (BixiPeach.inf) ^& Native WiFiCx Adapter (BixiWifi.inf)... >> %LOG%
reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiPeach\Parameters /v StartTries /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiWifi\Parameters /v Arm /t REG_DWORD /d 2 /f >nul 2>&1
if exist "%STAGE%\BixiPeach\BixiPeach.inf" (
    call :InstallInf "%STAGE%\BixiPeach\BixiPeach.inf" bixi_pnp_peach 25
) else (
    echo [WARN] Missing BixiPeach.inf >> %LOG%
)
if exist "%STAGE%\BixiWifi\BixiWifi.inf" (
    call :InstallInf "%STAGE%\BixiWifi\BixiWifi.inf" bixi_pnp_wifi 25
) else (
    echo [WARN] Missing BixiWifi.inf >> %LOG%
)

echo. >> %LOG%
echo [6/9] Registering ^& starting Adreno 830 Kernel GPU service (nxgpu -> BixiGpu.sys, Stage=12 on-demand)... >> %LOG%
if exist "%STAGE%\BixiGpu\BixiGpu.sys" (
    copy /Y "%STAGE%\BixiGpu\BixiGpu.sys" C:\Windows\System32\drivers\BixiGpu.sys >> %LOG% 2>&1
)
sc query nxgpu >nul 2>&1
if errorlevel 1 (
    sc create nxgpu binPath= C:\Windows\System32\drivers\BixiGpu.sys type= kernel start= auto DisplayName= "bixi Adreno 830 GPU (nxgpu)" >> %LOG% 2>&1
) else (
    sc stop nxgpu >nul 2>&1
    sc config nxgpu binPath= C:\Windows\System32\drivers\BixiGpu.sys type= kernel start= auto >> %LOG% 2>&1
)
reg add HKLM\SYSTEM\CurrentControlSet\Services\nxgpu /v Stage /t REG_DWORD /d 12 /f >> %LOG% 2>&1
sc start nxgpu >> %LOG% 2>&1
sc query nxgpu >> %LOG% 2>&1

echo. >> %LOG%
echo [7/9] Staging Mesa Turnip Vulkan 1.4 ICDs into "%VKDIR%"... >> %LOG%
if not exist "%VKDIR%" mkdir "%VKDIR%" >> %LOG% 2>&1
if exist "%STAGE%\vk_icd\nxicd.dll" (
    xcopy /Y /E /I "%STAGE%\vk_icd\*" "%VKDIR%\" >> %LOG% 2>&1
    > "%VKDIR%\freedreno_icd.json" echo {"file_format_version":"1.0.1","ICD":{"library_path":".\\nxicd.dll","api_version":"1.4.354"}}
    > "%VKDIR%\freedreno_icd32.json" echo {"file_format_version":"1.0.1","ICD":{"library_path":".\\nxicd32.dll","api_version":"1.4.354"}}
    reg add "HKLM\SOFTWARE\Khronos\Vulkan\Drivers" /v "%VKDIR%\freedreno_icd.json" /t REG_DWORD /d 0 /f >> %LOG% 2>&1
    reg add "HKLM\SOFTWARE\WOW6432Node\Khronos\Vulkan\Drivers" /v "%VKDIR%\freedreno_icd32.json" /t REG_DWORD /d 0 /f >> %LOG% 2>&1
) else (
    echo [WARN] Missing vk_icd staging directory >> %LOG%
)

rem Checkpoint log to win_esp BEFORE installing WDDM display driver
mountvol S: /s >nul 2>&1
if exist S:\EFI\bixi-woa\ (
    copy /Y %LOG% S:\EFI\bixi-woa\bixi_stage3c_report.txt >nul 2>&1
)
mountvol S: /d >nul 2>&1

echo. >> %LOG%
echo [8/9] Installing Adreno 830 WDDM Display + 120Hz + D3D9/10/11/OpenGL UMD (BixiDisp.inf)... >> %LOG%
reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiDisp\Parameters /v Tries /t REG_DWORD /d 0 /f >nul 2>&1
reg add HKLM\SYSTEM\CurrentControlSet\Services\BixiDisp\Parameters /v Hz /t REG_DWORD /d 120 /f >nul 2>&1
if exist "%STAGE%\BixiDisp\BixiDisp.inf" (
    call :InstallInf "%STAGE%\BixiDisp\BixiDisp.inf" bixi_pnp_disp 30
) else (
    echo [WARN] Missing BixiDisp.inf >> %LOG%
)

echo. >> %LOG%
echo [9/9] Collecting live PnP ^& driver telemetry snapshot... >> %LOG%
ping -n 6 127.0.0.1 >nul 2>&1
pnputil /scan-devices < nul >> %LOG% 2>&1
ping -n 3 127.0.0.1 >nul 2>&1

echo --- PnP Devices --- >> %LOG%
pnputil /enum-devices /instanceid "ACPI\BIXI7860\0" >> %LOG% 2>&1
pnputil /enum-devices /instanceid "ACPI\BIXI7861\0" >> %LOG% 2>&1
pnputil /enum-devices /instanceid "ACPI\BIXI0830\0" >> %LOG% 2>&1
pnputil /enum-devices /class Bluetooth /connected >> %LOG% 2>&1
pnputil /enum-devices /class Net /connected >> %LOG% 2>&1
pnputil /enum-devices /class Display /connected >> %LOG% 2>&1

echo --- Driver Service Registry Telemetry --- >> %LOG%
reg query HKLM\SYSTEM\CurrentControlSet\Services\BixiBt\Parameters >> %LOG% 2>&1
reg query HKLM\SYSTEM\CurrentControlSet\Services\BixiPeach\Parameters >> %LOG% 2>&1
reg query HKLM\SYSTEM\CurrentControlSet\Services\BixiWifi\Parameters >> %LOG% 2>&1
reg query HKLM\SYSTEM\CurrentControlSet\Services\nxgpu >> %LOG% 2>&1
reg query HKLM\SYSTEM\CurrentControlSet\Services\BixiDisp\Parameters >> %LOG% 2>&1

if exist C:\Windows\Temp\nxdisp.log (
    echo --- nxdisp.log --- >> %LOG%
    type C:\Windows\Temp\nxdisp.log >> %LOG% 2>&1
)

mountvol S: /s >> %LOG% 2>&1
if exist S:\EFI\bixi-woa\ (
    copy /Y %LOG% S:\EFI\bixi-woa\bixi_stage3c_report.txt >nul 2>&1
)
mountvol S: /d >nul 2>&1

echo [DONE] Rebooting cleanly so GPU WDDM + Wi-Fi + Bluetooth come up fresh... >> %LOG%
shutdown /r /t 2 /f >nul 2>&1
ping -n 10 127.0.0.1 >nul 2>&1
exit /b 0

:InstallInf
set "INF_PATH=%~1"
set "TAG=%~2"
set "WAIT_SEC=%~3"
del /f /q "C:\Windows\Temp\%TAG%.flg" >nul 2>&1
del /f /q "C:\Windows\Temp\%TAG%.log" >nul 2>&1
start "" /b cmd.exe /c "pnputil /add-driver "%INF_PATH%" /install < nul > C:\Windows\Temp\%TAG%.log 2>&1 & echo DONE > C:\Windows\Temp\%TAG%.flg"
for /L %%I in (1,1,%WAIT_SEC%) do (
    if not exist "C:\Windows\Temp\%TAG%.flg" (
        ping -n 2 127.0.0.1 >nul 2>&1
    )
)
if not exist "C:\Windows\Temp\%TAG%.flg" (
    echo [WARN] %INF_PATH% pnputil exceeded %WAIT_SEC%s watchdog >> %LOG%
    taskkill /f /t /im drvinst.exe >nul 2>&1
    taskkill /f /t /im pnputil.exe >nul 2>&1
)
if exist "C:\Windows\Temp\%TAG%.log" (
    type "C:\Windows\Temp\%TAG%.log" >> %LOG% 2>&1
)
exit /b 0
