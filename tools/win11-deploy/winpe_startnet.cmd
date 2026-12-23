@echo off
REM SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
REM Magi WinPE 24H2 ARM64 Bring-Up and Automated Driver Test / Win11 Installer
setlocal enabledelayedexpansion

set "LOG=X:\magi_live_log.txt"
echo === MAGI WINPE 24H2 ARM64 LIVE BRING-UP === > "%LOG%"
echo === MAGI WINPE 24H2 ARM64 LIVE BRING-UP ===

REM Import USBFn registry BEFORE wpeinit so ufxsynopsys.sys/ufx01000.sys enumerates GenericUsbFn on first start.
if exist "X:\magi\system32\magi_usbfn.reg" reg import "X:\magi\system32\magi_usbfn.reg" >> "%LOG%" 2>&1

wpeinit >> "%LOG%" 2>&1

if exist "X:\magi\system32\magi_usb_bridge.exe" start "" "X:\magi\system32\magi_usb_bridge.exe" --console

echo [1] Trusting MagiTestSign.cer via crypt32.dll...
echo --- install-cert --- >> "%LOG%"
if exist "X:\magi\system32\magi_gpu_diag.exe" "X:\magi\system32\magi_gpu_diag.exe" --install-cert "X:\magi\system32\MagiTestSign.cer" >> "%LOG%" 2>&1

if not exist "X:\Windows\System32\drivers\MagiFw" mkdir "X:\Windows\System32\drivers\MagiFw"
if exist "X:\magi\MagiFw" xcopy /Y /I /E "X:\magi\MagiFw\*" "X:\Windows\System32\drivers\MagiFw\" >> "%LOG%" 2>&1

echo [2] Loading magikmd.inf first...
echo --- drvload magikmd.inf --- >> "%LOG%"
drvload "X:\magi\drivers\magikmd\magikmd.inf" >> "%LOG%" 2>&1
echo --- magi_gpu_diag --- >> "%LOG%"
if exist "X:\magi\system32\magi_gpu_diag.exe" "X:\magi\system32\magi_gpu_diag.exe" >> "%LOG%" 2>&1
if exist "X:\magi\system32\magi_vk_smoke.exe" (
    echo --- magi_vk_smoke --- >> "%LOG%"
    set "MAGI_PANVK_DLL=X:\magi\system32\vulkan_panfrost.dll"
    "X:\magi\system32\magi_vk_smoke.exe" >> "%LOG%" 2>&1
    echo VK_SMOKE_RC=!ERRORLEVEL! >> "%LOG%"
)
if exist "X:\magi\system32\magi_gpu_diag.exe" "X:\magi\system32\magi_gpu_diag.exe" --ramoops-file "%LOG%"

echo [3] Loading rk3562emmc.inf...
echo --- drvload rk3562emmc.inf --- >> "%LOG%"
drvload "X:\magi\drivers\rk3562emmc\rk3562emmc.inf" >> "%LOG%" 2>&1
ping -n 3 127.0.0.1 >nul

set "MAGI_EMMC_DISK="
set "MAGI_ESP_PART="
set "MAGI_WIN11_PART="
set "MAGI_SRC_PART="
if exist "X:\magi\system32\magi_gpu_diag.exe" (
    "X:\magi\system32\magi_gpu_diag.exe" --gpt-env > X:\magi_gpt_parts.cmd
    if !ERRORLEVEL! EQU 0 call X:\magi_gpt_parts.cmd
)

echo list disk > X:\dp.txt
if not "%MAGI_EMMC_DISK%"=="" (
    echo select disk %MAGI_EMMC_DISK% >> X:\dp.txt
    echo list partition >> X:\dp.txt
)
echo --- diskpart --- >> "%LOG%"
diskpart /s X:\dp.txt >> "%LOG%" 2>&1

if not "%MAGI_EMMC_DISK%"=="" if not "%MAGI_ESP_PART%"=="" (
    echo select volume S > X:\dp_clr_s.txt
    echo remove letter=S noerr >> X:\dp_clr_s.txt
    diskpart /s X:\dp_clr_s.txt >> "%LOG%" 2>&1

    echo select disk %MAGI_EMMC_DISK% > X:\dp_s.txt
    echo select partition %MAGI_ESP_PART% >> X:\dp_s.txt
    echo remove noerr >> X:\dp_s.txt
    echo assign letter=S noerr >> X:\dp_s.txt
    diskpart /s X:\dp_s.txt >> "%LOG%" 2>&1
)
if not "%MAGI_EMMC_DISK%"=="" if not "%MAGI_SRC_PART%"=="" (
    echo select volume W > X:\dp_clr_w.txt
    echo remove letter=W noerr >> X:\dp_clr_w.txt
    diskpart /s X:\dp_clr_w.txt >> "%LOG%" 2>&1

    echo select disk %MAGI_EMMC_DISK% > X:\dp_w.txt
    echo select partition %MAGI_SRC_PART% >> X:\dp_w.txt
    echo remove noerr >> X:\dp_w.txt
    echo assign letter=W noerr >> X:\dp_w.txt
    diskpart /s X:\dp_w.txt >> "%LOG%" 2>&1
)
echo list vol > X:\dp_v.txt
diskpart /s X:\dp_v.txt >> "%LOG%" 2>&1

if "%MAGI_WIN11_PART%"=="" if exist "X:\magi\dualboot-gpt\dualboot_gpt_primary.img" if exist "X:\magi\system32\magi_gpu_diag.exe" (
    echo --- apply-gpt --- >> "%LOG%"
    "X:\magi\system32\magi_gpu_diag.exe" --apply-gpt "X:\magi\dualboot-gpt" >> "%LOG%" 2>&1
    set "APPLY_GPT_RC=!ERRORLEVEL!"
    echo APPLY_GPT_RC=!APPLY_GPT_RC! >> "%LOG%"
    "X:\magi\system32\magi_gpu_diag.exe" --ramoops-file "%LOG%"
    if !APPLY_GPT_RC! NEQ 0 (
        echo [ERROR] --apply-gpt failed rc=!APPLY_GPT_RC!; halting in WinPE shell to avoid reboot loop.
        exit /b 1
    )
    wpeutil reboot
    exit /b 0
)

echo [4] Loading magitouch, magisdio, magiwifi, magibt...
reg query HKLM\SYSTEM\CurrentControlSet\Services\vhf >nul 2>&1 || (
    reg add HKLM\SYSTEM\CurrentControlSet\Services\vhf /v Type /t REG_DWORD /d 1 /f >> "%LOG%" 2>&1
    reg add HKLM\SYSTEM\CurrentControlSet\Services\vhf /v Start /t REG_DWORD /d 3 /f >> "%LOG%" 2>&1
    reg add HKLM\SYSTEM\CurrentControlSet\Services\vhf /v ErrorControl /t REG_DWORD /d 1 /f >> "%LOG%" 2>&1
    reg add HKLM\SYSTEM\CurrentControlSet\Services\vhf /v ImagePath /t REG_EXPAND_SZ /d system32\drivers\vhf.sys /f >> "%LOG%" 2>&1
)
echo --- drvload magitouch.inf --- >> "%LOG%"
drvload "X:\magi\drivers\magitouch\magitouch.inf" >> "%LOG%" 2>&1
echo --- drvload magisdio.inf --- >> "%LOG%"
drvload "X:\magi\drivers\magisdio\magisdio.inf" >> "%LOG%" 2>&1
ping -n 2 127.0.0.1 >nul
echo --- drvload magiwifi.inf --- >> "%LOG%"
drvload "X:\magi\drivers\magiwifi\magiwifi.inf" >> "%LOG%" 2>&1
echo --- drvload magibt.inf --- >> "%LOG%"
drvload "X:\magi\drivers\magibt\magibt.inf" >> "%LOG%" 2>&1

echo [5] Checking PnP device status...
echo --- pnputil problem --- >> "%LOG%"
pnputil /enum-devices /problem >> "%LOG%" 2>&1
echo --- pnputil Display --- >> "%LOG%"
pnputil /enum-devices /class Display >> "%LOG%" 2>&1
echo --- pnputil SCSIAdapter --- >> "%LOG%"
pnputil /enum-devices /class SCSIAdapter >> "%LOG%" 2>&1
echo --- pnputil HIDClass --- >> "%LOG%"
pnputil /enum-devices /class HIDClass >> "%LOG%" 2>&1
echo --- pnputil Net --- >> "%LOG%"
pnputil /enum-devices /class Net >> "%LOG%" 2>&1

if exist "S:\EFI\Microsoft\Boot\bootmgfw.efi" copy /Y "%LOG%" "S:\magi_live_log.txt" >nul 2>&1
for %%D in (W C D E F G H I J K L M N O P Q R T U V Y Z) do if exist "%%D:\EFI\Microsoft\Boot\bootmgfw.efi" copy /Y "%LOG%" "%%D:\magi_live_log.txt" >nul 2>&1

type "%LOG%"
if exist "X:\magi\system32\magi_gpu_diag.exe" "X:\magi\system32\magi_gpu_diag.exe" --ramoops-file "%LOG%"

if exist "X:\magi\update_drivers_only.flag" goto :run_win11_install
for %%D in (W S C D E F G H I J K L M N O P Q R T U V Y Z) do (
    if exist "%%D:\magi-install\install.swm" goto :run_win11_install
    if exist "%%D:\magi-install\win11-24h2-arm64-pl.esd" goto :run_win11_install
)
goto :after_win11_install
:run_win11_install
call "X:\magi\winpe_install_win11.cmd"
if !ERRORLEVEL! NEQ 0 (
    echo [ERROR] Win11 installer failed rc=!ERRORLEVEL!; halting in WinPE shell to avoid reboot loop.
    exit /b 1
)
:after_win11_install

echo [6] Diagnostic telemetry complete. Auto-rebooting in 4 seconds...
ping -n 5 127.0.0.1 >nul
wpeutil reboot
