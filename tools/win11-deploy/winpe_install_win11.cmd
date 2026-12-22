@echo off
REM SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
REM Automated On-Device WinPE ARM64 Installer for Full Windows 11 24H2 Pro PL on DOOGEE U10 (RK3562)
REM Runs inside Magi WinPE 24H2 ARM64 with rk3562emmc.sys loaded on internal eMMC (Disk 0).

setlocal enabledelayedexpansion
echo ========================================================================
echo  MAGI WINDOWS 11 24H2 PRO ARM64 (PL) DUAL-BOOT INSTALLER - DOOGEE U10
echo ========================================================================

set "ESP_DRV="
set "WIN_DRV="
set "SRC_DIR="

for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
    if exist "%%D:\EFI\Microsoft\Boot\bootmgfw.efi" set "ESP_DRV=%%D:"
    if exist "%%D:\magi-install\win11-24h2-arm64-pl.esd" (
        set "WIN_DRV=%%D:"
        set "SRC_DIR=%%D:\magi-install"
    )
)

if "%ESP_DRV%"=="" (
    echo ERROR: FAT32 ESP partition not found. Check rk3562emmc.sys / diskpart list vol.
    exit /b 1
)
if "%WIN_DRV%"=="" (
    echo ERROR: \magi-install\win11-24h2-arm64-pl.esd not found on win11 NTFS partition.
    exit /b 2
)

echo [1/6] ESP=%ESP_DRV%  Target=%WIN_DRV%  Bundle=%SRC_DIR%

echo [2/6] Applying Windows 11 24H2 Pro ARM64 (pl-PL, Index 5) to %WIN_DRV%\ ...
dism /Apply-Image /ImageFile:"%SRC_DIR%\win11-24h2-arm64-pl.esd" /Index:5 /ApplyDir:%WIN_DRV%\ /CheckIntegrity
if errorlevel 1 (
    echo ERROR: DISM Apply-Image failed!
    exit /b 3
)

echo [3/6] Injecting signed Magi ARM64 drivers (eMMC, WDDM GPU, Touch, Wi-Fi, BT)...
dism /Image:%WIN_DRV%\ /Add-Driver /Driver:"%SRC_DIR%\bundle\drivers" /Recurse
if errorlevel 1 (
    echo WARN: DISM Add-Driver returned non-zero; retrying with /ForceUnsigned...
    dism /Image:%WIN_DRV%\ /Add-Driver /Driver:"%SRC_DIR%\bundle\drivers" /Recurse /ForceUnsigned
)

echo [4/6] Staging Magi UMD, Vulkan ICD, Dual-Boot Switcher, GPU Diag, Firmware & Unattend...
xcopy /Y /I "%SRC_DIR%\bundle\system32\*" "%WIN_DRV%\Windows\System32\" >nul
if not exist "%WIN_DRV%\Windows\Panther" mkdir "%WIN_DRV%\Windows\Panther"
copy /Y "%SRC_DIR%\bundle\panther\Unattend.xml" "%WIN_DRV%\Windows\Panther\Unattend.xml" >nul
if exist "%SRC_DIR%\bundle\MagiFw" (
    if not exist "%WIN_DRV%\Windows\System32\drivers\MagiFw" mkdir "%WIN_DRV%\Windows\System32\drivers\MagiFw"
    xcopy /Y /I "%SRC_DIR%\bundle\MagiFw\*" "%WIN_DRV%\Windows\System32\drivers\MagiFw\" >nul
)

echo [5/6] Configuring UEFI BCD on %ESP_DRV% (testsigning on, bootmenupolicy standard)...
bcdboot %WIN_DRV%\Windows /s %ESP_DRV% /f UEFI
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {default} testsigning on
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {default} nointegritychecks on
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {default} bootstatuspolicy IgnoreAllFailures
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {bootmgr} timeout 0

echo [6/6] COMPLETE! Rebooting into Full Windows 11 24H2 Pro ARM64 (PL)...
wpeutil reboot
