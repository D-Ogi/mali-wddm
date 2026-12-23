@echo off
REM SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
REM Automated On-Device WinPE ARM64 Installer for Full Windows 11 24H2 Pro PL on DOOGEE U10 (RK3562)
REM Runs inside Magi WinPE 24H2 ARM64 with rk3562emmc.sys loaded on internal eMMC (Disk 0).

setlocal enabledelayedexpansion
set "ILOG=X:\magi_install_log.txt"
echo ======================================================================== > "%ILOG%"
echo  MAGI WINDOWS 11 24H2 PRO ARM64 (PL) DUAL-BOOT INSTALLER - DOOGEE U10 >> "%ILOG%"
echo ======================================================================== >> "%ILOG%"
type "%ILOG%"

REM Discover internal eMMC disk index and GPT partition numbers by verified GPT Name + Type GUID + size.
set "MAGI_EMMC_DISK="
set "MAGI_ESP_PART="
set "MAGI_WIN11_PART="
set "MAGI_SRC_PART="
if not exist "X:\magi\system32\magi_gpu_diag.exe" (
    echo ERROR: X:\magi\system32\magi_gpu_diag.exe missing; refusing to guess partition numbers. >> "%ILOG%"
    goto :fail
)
"X:\magi\system32\magi_gpu_diag.exe" --gpt-env > X:\magi_gpt_parts.cmd
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: Failed to resolve verified GPT partitions on PhysicalDrive0..7 (rc=!ERRORLEVEL!). >> "%ILOG%"
    goto :fail
)
call X:\magi_gpt_parts.cmd
echo [0/6] Verified GPT disk=%MAGI_EMMC_DISK% ESP=%MAGI_ESP_PART% WIN11=%MAGI_WIN11_PART% SRC=%MAGI_SRC_PART% >> "%ILOG%"
if "%MAGI_EMMC_DISK%"=="" (
    echo ERROR: Verified internal eMMC disk not found. >> "%ILOG%"
    goto :fail
)
if "%MAGI_ESP_PART%"=="" (
    echo ERROR: Verified EFI System Partition 'cache' not found in GPT. >> "%ILOG%"
    goto :fail
)
if "%MAGI_WIN11_PART%"=="" (
    echo ERROR: Verified Basic Data partition 'win11' (>= 30 GiB) not found in GPT. >> "%ILOG%"
    goto :fail
)

REM Free any pre-existing S: collision in an isolated call, then strictly pin verified eMMC ESP -> S:.
echo select volume S > X:\dp_clr_s.txt
echo remove letter=S noerr >> X:\dp_clr_s.txt
diskpart /s X:\dp_clr_s.txt >> "%ILOG%" 2>&1

echo select disk %MAGI_EMMC_DISK% > X:\dp_esp.txt
echo select partition %MAGI_ESP_PART% >> X:\dp_esp.txt
echo remove noerr >> X:\dp_esp.txt
echo assign letter=S >> X:\dp_esp.txt
diskpart /s X:\dp_esp.txt >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: Failed to assign S: to verified eMMC ESP Disk %MAGI_EMMC_DISK% Partition %MAGI_ESP_PART% (rc=!ERRORLEVEL!). >> "%ILOG%"
    goto :fail
)

if not "%MAGI_SRC_PART%"=="" (
    echo select volume W > X:\dp_clr_w.txt
    echo remove letter=W noerr >> X:\dp_clr_w.txt
    diskpart /s X:\dp_clr_w.txt >> "%ILOG%" 2>&1

    echo select disk %MAGI_EMMC_DISK% > X:\dp_src.txt
    echo select partition %MAGI_SRC_PART% >> X:\dp_src.txt
    echo remove noerr >> X:\dp_src.txt
    echo assign letter=W >> X:\dp_src.txt
    diskpart /s X:\dp_src.txt >> "%ILOG%" 2>&1
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: Failed to assign W: to verified eMMC win11_src Disk %MAGI_EMMC_DISK% Partition %MAGI_SRC_PART% (rc=!ERRORLEVEL!). >> "%ILOG%"
        goto :fail
    )
)

echo list vol > X:\dp_lvol.txt
diskpart /s X:\dp_lvol.txt >> "%ILOG%" 2>&1

REM Always target the verified internal eMMC ESP (S:); never fall back to a USB stick's bootmgfw.efi.
set "ESP_DRV=S:"
set "WIN_DRV=C:"
set "SRC_DIR="
set "SRC_MODE="
set "SRC_DRV="

for %%D in (W S C D E F G H I J K L M N O P Q R T U V Y Z) do (
    if "!SRC_DIR!"=="" if exist "%%D:\magi-install\install.swm" (
        set "SRC_DRV=%%D:"
        set "SRC_DIR=%%D:\magi-install"
        set "SRC_MODE=SWM"
    )
    if "!SRC_DIR!"=="" if exist "%%D:\magi-install\win11-24h2-arm64-pl.esd" (
        set "SRC_DRV=%%D:"
        set "SRC_DIR=%%D:\magi-install"
        set "SRC_MODE=ESD"
    )
)

REM If install media landed on C:, move C: to M: before reclaiming C: for target win11.
if /I "%SRC_DRV%"=="C:" (
    echo [0b/6] Moving install media from C: to M: before assigning C: to target win11 partition... >> "%ILOG%"
    echo select volume M > X:\dp_clr_m.txt
    echo remove letter=M noerr >> X:\dp_clr_m.txt
    diskpart /s X:\dp_clr_m.txt >> "%ILOG%" 2>&1

    echo select volume C > X:\dp_mov_src.txt
    echo remove letter=C noerr >> X:\dp_mov_src.txt
    echo assign letter=M >> X:\dp_mov_src.txt
    diskpart /s X:\dp_mov_src.txt >> "%ILOG%" 2>&1
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: Failed to relocate install media from C: to M: (rc=!ERRORLEVEL!). >> "%ILOG%"
        goto :fail
    )
    set "SRC_DRV=M:"
    set "SRC_DIR=M:\magi-install"
)

set "BUNDLE_DIR="
if exist "X:\magi\drivers\magikmd\magikmd.inf" set "BUNDLE_DIR=X:\magi"
if "%BUNDLE_DIR%"=="" if not "%SRC_DIR%"=="" if exist "%SRC_DIR%\bundle\drivers\magikmd\magikmd.inf" set "BUNDLE_DIR=%SRC_DIR%\bundle"
if "%BUNDLE_DIR%"=="" (
    echo ERROR: Magi driver bundle not found in X:\magi or install media. >> "%ILOG%"
    goto :fail
)

REM Unconditionally release any pre-existing C: letter (including RAW volumes where `if exist C:\` is FALSE).
echo select volume C > X:\dp_clr_c.txt
echo remove letter=C noerr >> X:\dp_clr_c.txt
diskpart /s X:\dp_clr_c.txt >> "%ILOG%" 2>&1

if exist "X:\magi\update_drivers_only.flag" (
    echo [FAST] update_drivers_only.flag present: assigning C: to verified win11 partition %MAGI_WIN11_PART% on disk %MAGI_EMMC_DISK%... >> "%ILOG%"
    echo select disk %MAGI_EMMC_DISK% > X:\dp_assign.txt
    echo select partition %MAGI_WIN11_PART% >> X:\dp_assign.txt
    echo remove noerr >> X:\dp_assign.txt
    echo assign letter=C >> X:\dp_assign.txt
    diskpart /s X:\dp_assign.txt >> "%ILOG%" 2>&1
    if !ERRORLEVEL! EQU 0 if exist "C:\Windows\System32\ntoskrnl.exe" goto :inject_drivers
    echo WARN: C:\Windows\System32\ntoskrnl.exe not found; falling back to full format + apply. >> "%ILOG%"
)

if "%SRC_DIR%"=="" (
    echo ERROR: Neither \magi-install\install.swm nor win11-24h2-arm64-pl.esd found. >> "%ILOG%"
    goto :fail
)

echo [1b/6] Formatting verified target win11 partition (Disk %MAGI_EMMC_DISK% Partition %MAGI_WIN11_PART% as C: NTFS)... >> "%ILOG%"
echo [1b/6] Formatting verified target win11 partition (Disk %MAGI_EMMC_DISK% Partition %MAGI_WIN11_PART% as C: NTFS)...
echo select disk %MAGI_EMMC_DISK% > X:\dp_assign.txt
echo select partition %MAGI_WIN11_PART% >> X:\dp_assign.txt
echo remove noerr >> X:\dp_assign.txt
echo assign letter=C >> X:\dp_assign.txt
diskpart /s X:\dp_assign.txt >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: Failed to assign C: to Disk %MAGI_EMMC_DISK% Partition %MAGI_WIN11_PART% (rc=!ERRORLEVEL!) >> "%ILOG%"
    goto :fail
)

format C: /FS:NTFS /Q /V:Windows11 /Y >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo WARN: format.com failed rc=!ERRORLEVEL!; retrying via diskpart format fs=ntfs quick... >> "%ILOG%"
    echo select disk %MAGI_EMMC_DISK% > X:\dp_fmt.txt
    echo select partition %MAGI_WIN11_PART% >> X:\dp_fmt.txt
    echo format fs=ntfs quick label="Windows11" >> X:\dp_fmt.txt
    echo remove noerr >> X:\dp_fmt.txt
    echo assign letter=C >> X:\dp_fmt.txt
    echo list vol >> X:\dp_fmt.txt
    diskpart /s X:\dp_fmt.txt >> "%ILOG%" 2>&1
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: Failed to format win11 partition as NTFS (rc=!ERRORLEVEL!) >> "%ILOG%"
        goto :fail
    )
)
fsutil fsinfo volumeinfo C:\ >> "%ILOG%" 2>&1

echo [1/6] ESP=%ESP_DRV%  Target=%WIN_DRV%  Source=%SRC_DIR% (%SRC_MODE%)  Bundle=%BUNDLE_DIR% >> "%ILOG%"
echo [1/6] ESP=%ESP_DRV%  Target=%WIN_DRV%  Source=%SRC_DIR% (%SRC_MODE%)  Bundle=%BUNDLE_DIR%

echo [2/6] Applying Windows 11 24H2 Pro ARM64 (pl-PL) to %WIN_DRV%\ ... >> "%ILOG%"
echo [2/6] Applying Windows 11 24H2 Pro ARM64 (pl-PL) to %WIN_DRV%\ ...
if /I "%SRC_MODE%"=="SWM" (
    dism /Apply-Image /ImageFile:"%SRC_DIR%\install.swm" /SWMFile:"%SRC_DIR%\install*.swm" /Index:1 /ApplyDir:%WIN_DRV%\ /CheckIntegrity >> "%ILOG%" 2>&1
) else (
    set "ESD_IDX=5"
    set "ESD_FOUND="
    set "CUR_IDX="
    for /f "tokens=1,* delims=:" %%A in ('dism /Get-WimInfo /WimFile:"%SRC_DIR%\win11-24h2-arm64-pl.esd" 2^>nul') do (
        set "K=%%A"
        set "V=%%B"
        echo "!K!" | findstr /I /C:"Index" /C:"Indeks" >nul && set "CUR_IDX=!V!"
        if "!ESD_FOUND!"=="" (
            echo "!V!" | findstr /I /C:"Windows 11 Pro" >nul && (
                echo "!V!" | findstr /I /C:"Education" /C:"Edukacja" /C:"Workstations" /C:"stacji" /C:"roboczych" /C:"Enterprise" /C:" N" >nul || (
                    for /f "tokens=1" %%N in ("!CUR_IDX!") do (
                        set "ESD_IDX=%%N"
                        set "ESD_FOUND=1"
                    )
                )
            )
        )
    )
    echo [2/6] Selected ESD index=!ESD_IDX! >> "%ILOG%"
    dism /Apply-Image /ImageFile:"%SRC_DIR%\win11-24h2-arm64-pl.esd" /Index:!ESD_IDX! /ApplyDir:%WIN_DRV%\ /CheckIntegrity >> "%ILOG%" 2>&1
)
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: DISM Apply-Image failed (rc=!ERRORLEVEL!) >> "%ILOG%"
    goto :fail
)

:inject_drivers
echo [3/6] Injecting signed Magi ARM64 drivers from %BUNDLE_DIR%\drivers ... >> "%ILOG%"
echo [3/6] Injecting signed Magi ARM64 drivers...
dism /Image:%WIN_DRV%\ /Add-Driver /Driver:"%BUNDLE_DIR%\drivers" /Recurse >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo WARN: DISM Add-Driver returned non-zero; retrying with /ForceUnsigned... >> "%ILOG%"
    dism /Image:%WIN_DRV%\ /Add-Driver /Driver:"%BUNDLE_DIR%\drivers" /Recurse /ForceUnsigned >> "%ILOG%" 2>&1
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: DISM Add-Driver failed even with /ForceUnsigned (rc=!ERRORLEVEL!) >> "%ILOG%"
        goto :fail
    )
)

echo [4/6] Staging Magi UMD, Vulkan ICD, Dual-Boot Switcher, USB Bridge, GPU Diag, Firmware & Unattend... >> "%ILOG%"
xcopy /Y /I /E "%BUNDLE_DIR%\system32\*" "%WIN_DRV%\Windows\System32\" >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: Failed to stage system32 payload (rc=!ERRORLEVEL!) >> "%ILOG%"
    goto :fail
)
if not exist "%WIN_DRV%\Windows\Panther" mkdir "%WIN_DRV%\Windows\Panther"
copy /Y "%BUNDLE_DIR%\panther\Unattend.xml" "%WIN_DRV%\Windows\Panther\Unattend.xml" >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: Failed to stage Unattend.xml (rc=!ERRORLEVEL!) >> "%ILOG%"
    goto :fail
)
if exist "%BUNDLE_DIR%\MagiFw" (
    if not exist "%WIN_DRV%\Windows\System32\drivers\MagiFw" mkdir "%WIN_DRV%\Windows\System32\drivers\MagiFw"
    xcopy /Y /I /E "%BUNDLE_DIR%\MagiFw\*" "%WIN_DRV%\Windows\System32\drivers\MagiFw\" >> "%ILOG%" 2>&1
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: Failed to stage MagiFw payload (rc=!ERRORLEVEL!) >> "%ILOG%"
        goto :fail
    )
)

echo [5/6] Configuring UEFI BCD on %ESP_DRV% (testsigning on, nointegritychecks on)... >> "%ILOG%"
bcdboot %WIN_DRV%\Windows /s %ESP_DRV% /f UEFI >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: bcdboot failed (rc=!ERRORLEVEL!) >> "%ILOG%"
    goto :fail
)
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {default} testsigning on >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: bcdedit testsigning on failed (rc=!ERRORLEVEL!) >> "%ILOG%"
    goto :fail
)
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {default} nointegritychecks on >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: bcdedit nointegritychecks on failed (rc=!ERRORLEVEL!) >> "%ILOG%"
    goto :fail
)
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {default} bootstatuspolicy IgnoreAllFailures >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: bcdedit bootstatuspolicy failed (rc=!ERRORLEVEL!) >> "%ILOG%"
    goto :fail
)
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {bootmgr} timeout 0 >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: bcdedit timeout failed (rc=!ERRORLEVEL!) >> "%ILOG%"
    goto :fail
)

if /I "%SRC_DRV%"=="W:" if not "%MAGI_SRC_PART%"=="" if exist "%ESP_DRV%\magi_reclaim_src.flag" (
    echo [5b/6] Reclaiming verified temporary staging partition %MAGI_SRC_PART% (W:) into %MAGI_WIN11_PART% (C:) on disk %MAGI_EMMC_DISK%... >> "%ILOG%"
    echo select disk %MAGI_EMMC_DISK% > X:\dp_ext.txt
    echo select partition %MAGI_SRC_PART% >> X:\dp_ext.txt
    echo delete partition override >> X:\dp_ext.txt
    echo select partition %MAGI_WIN11_PART% >> X:\dp_ext.txt
    echo extend >> X:\dp_ext.txt
    diskpart /s X:\dp_ext.txt >> "%ILOG%" 2>&1
)

echo [6/6] COMPLETE! Full Windows 11 24H2 Pro ARM64 (PL) installed! Rebooting... >> "%ILOG%"
copy /Y "%ILOG%" "%ESP_DRV%\magi_install_log.txt" >nul 2>&1
if exist "X:\magi\system32\magi_gpu_diag.exe" "X:\magi\system32\magi_gpu_diag.exe" --ramoops-file "%ILOG%"
type "%ILOG%"
wpeutil reboot
exit /b 0

:fail
if not "%ESP_DRV%"=="" copy /Y "%ILOG%" "%ESP_DRV%\magi_install_log.txt" >nul 2>&1
if exist "X:\magi\system32\magi_gpu_diag.exe" "X:\magi\system32\magi_gpu_diag.exe" --ramoops-file "%ILOG%"
type "%ILOG%"
exit /b 1
