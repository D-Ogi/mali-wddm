@echo off
REM SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
REM Automated On-Device WinPE ARM64 Installer for Full Windows 11 24H2 Pro PL on DOOGEE U10 (RK3562)
REM Runs inside Magi WinPE 24H2 ARM64 with rk3562emmc.sys loaded on internal eMMC (Disk 0).

setlocal enabledelayedexpansion
set "ILOG=X:\magi_install_log.txt"
set "OFFSOFT_LOADED="
set "WIN_DRV="
set "ESP_DRV="
echo ======================================================================== > "%ILOG%"
echo  MAGI WINDOWS 11 24H2 PRO ARM64 (PL) DUAL-BOOT INSTALLER - DOOGEE U10 >> "%ILOG%"
echo ======================================================================== >> "%ILOG%"
type "%ILOG%"

REM Discover internal eMMC disk index and GPT partition numbers by verified GPT Name + Type GUID + size.
set "MAGI_EMMC_DISK="
set "MAGI_ESP_PART="
set "MAGI_WIN11_PART="
set "MAGI_SRC_PART="
set "MAGI_SRC_ADJACENT="
if not exist "X:\magi\system32\magi_gpu_diag.exe" (
    echo ERROR: X:\magi\system32\magi_gpu_diag.exe missing; refusing to guess partition numbers. >> "%ILOG%"
    goto :fail
)
"X:\magi\system32\magi_gpu_diag.exe" --gpt-env > X:\magi_gpt_parts.cmd
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: Failed to resolve verified GPT partitions on PhysicalDrive0..7 rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)
call X:\magi_gpt_parts.cmd
echo [0/6] Verified GPT disk=%MAGI_EMMC_DISK% ESP=%MAGI_ESP_PART% WIN11=%MAGI_WIN11_PART% SRC=%MAGI_SRC_PART% ADJ=%MAGI_SRC_ADJACENT% >> "%ILOG%"
if "%MAGI_EMMC_DISK%"=="" (
    echo ERROR: Verified internal eMMC disk not found. >> "%ILOG%"
    goto :fail
)
if "%MAGI_ESP_PART%"=="" (
    echo ERROR: Verified EFI System Partition 'cache' not found in GPT. >> "%ILOG%"
    goto :fail
)
if "%MAGI_WIN11_PART%"=="" (
    echo ERROR: Verified Basic Data partition 'win11' of at least 30 GiB not found in GPT. >> "%ILOG%"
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
    echo ERROR: Failed to assign S: to verified eMMC ESP Disk %MAGI_EMMC_DISK% Partition %MAGI_ESP_PART% rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)
REM Always target the verified internal eMMC ESP S:; never fall back to a USB stick bootmgfw.efi.
set "ESP_DRV=S:"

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
        echo ERROR: Failed to assign W: to verified eMMC win11_src Disk %MAGI_EMMC_DISK% Partition %MAGI_SRC_PART% rc=!ERRORLEVEL!. >> "%ILOG%"
        goto :fail
    )
)

echo list vol > X:\dp_lvol.txt
diskpart /s X:\dp_lvol.txt >> "%ILOG%" 2>&1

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
        echo ERROR: Failed to relocate install media from C: to M: rc=!ERRORLEVEL!. >> "%ILOG%"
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

REM Unconditionally release any pre-existing C: letter (including RAW volumes where if exist C:\ is FALSE).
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
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: Failed to assign C: in update_drivers_only mode rc=!ERRORLEVEL!; refusing destructive format. >> "%ILOG%"
        goto :fail
    )
    if exist "C:\Windows\System32\ntoskrnl.exe" (
        set "WIN_DRV=C:"
        goto :inject_drivers
    )
    echo ERROR: C:\Windows\System32\ntoskrnl.exe not found in update_drivers_only mode; refusing destructive format. >> "%ILOG%"
    goto :fail
)

if "%SRC_DIR%"=="" (
    echo ERROR: Neither \magi-install\install.swm nor win11-24h2-arm64-pl.esd found. >> "%ILOG%"
    goto :fail
)

echo [1b/6] Formatting verified target win11 partition Disk %MAGI_EMMC_DISK% Partition %MAGI_WIN11_PART% as C: NTFS... >> "%ILOG%"
echo [1b/6] Formatting verified target win11 partition Disk %MAGI_EMMC_DISK% Partition %MAGI_WIN11_PART% as C: NTFS...
echo select disk %MAGI_EMMC_DISK% > X:\dp_assign.txt
echo select partition %MAGI_WIN11_PART% >> X:\dp_assign.txt
echo remove noerr >> X:\dp_assign.txt
echo assign letter=C >> X:\dp_assign.txt
diskpart /s X:\dp_assign.txt >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: Failed to assign C: to Disk %MAGI_EMMC_DISK% Partition %MAGI_WIN11_PART% rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)
set "WIN_DRV=C:"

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
        echo ERROR: Failed to format win11 partition as NTFS rc=!ERRORLEVEL!. >> "%ILOG%"
        goto :fail
    )
)
fsutil fsinfo volumeinfo C:\ >> "%ILOG%" 2>&1

echo [1/6] ESP=%ESP_DRV%  Target=%WIN_DRV%  Source=%SRC_DIR% mode=%SRC_MODE%  Bundle=%BUNDLE_DIR% >> "%ILOG%"
echo [1/6] ESP=%ESP_DRV%  Target=%WIN_DRV%  Source=%SRC_DIR% mode=%SRC_MODE%  Bundle=%BUNDLE_DIR%

if not exist "%WIN_DRV%\_dism_scratch" mkdir "%WIN_DRV%\_dism_scratch"

echo [2/6] Applying Windows 11 24H2 Pro ARM64 pl-PL to %WIN_DRV%\ ... >> "%ILOG%"
echo [2/6] Applying Windows 11 24H2 Pro ARM64 pl-PL to %WIN_DRV%\ ...
if /I "%SRC_MODE%"=="SWM" (
    dism /Apply-Image /ImageFile:"%SRC_DIR%\install.swm" /SWMFile:"%SRC_DIR%\install*.swm" /Index:1 /ApplyDir:%WIN_DRV%\ /ScratchDir:%WIN_DRV%\_dism_scratch /CheckIntegrity >> "%ILOG%" 2>&1
) else (
    dism /Get-WimInfo /WimFile:"%SRC_DIR%\win11-24h2-arm64-pl.esd" > X:\wiminfo.txt 2>&1
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: DISM Get-WimInfo failed rc=!ERRORLEVEL!. >> "%ILOG%"
        type X:\wiminfo.txt >> "%ILOG%" 2>&1
        goto :fail
    )
    set "ESD_IDX="
    set "ESD_FOUND="
    call :parse_wim_file "X:\wiminfo.txt"
    if not defined ESD_FOUND (
        echo ERROR: Could not locate Windows 11 Pro index in ESD metadata. >> "%ILOG%"
        type X:\wiminfo.txt >> "%ILOG%" 2>&1
        goto :fail
    )
    echo [2/6] Selected ESD index=!ESD_IDX! >> "%ILOG%"
    dism /Apply-Image /ImageFile:"%SRC_DIR%\win11-24h2-arm64-pl.esd" /Index:!ESD_IDX! /ApplyDir:%WIN_DRV%\ /ScratchDir:%WIN_DRV%\_dism_scratch /CheckIntegrity >> "%ILOG%" 2>&1
)
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: DISM Apply-Image failed rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)

:inject_drivers
echo [3/6] Injecting signed Magi ARM64 drivers from %BUNDLE_DIR%\drivers ... >> "%ILOG%"
echo [3/6] Injecting signed Magi ARM64 drivers...
if not exist "%WIN_DRV%\_dism_scratch" mkdir "%WIN_DRV%\_dism_scratch"
dism /Image:%WIN_DRV%\ /ScratchDir:%WIN_DRV%\_dism_scratch /Add-Driver /Driver:"%BUNDLE_DIR%\drivers" /Recurse >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo WARN: DISM Add-Driver returned non-zero; retrying with /ForceUnsigned... >> "%ILOG%"
    dism /Image:%WIN_DRV%\ /ScratchDir:%WIN_DRV%\_dism_scratch /Add-Driver /Driver:"%BUNDLE_DIR%\drivers" /Recurse /ForceUnsigned >> "%ILOG%" 2>&1
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: DISM Add-Driver failed even with /ForceUnsigned rc=!ERRORLEVEL!. >> "%ILOG%"
        goto :fail
    )
)
if exist "%WIN_DRV%\_dism_scratch" rmdir /s /q "%WIN_DRV%\_dism_scratch" >nul 2>&1

echo [4/6] Staging Magi UMD, Vulkan ICD, Dual-Boot Switcher, USB Bridge, GPU Diag, Firmware and Unattend... >> "%ILOG%"
xcopy /Y /I /E "%BUNDLE_DIR%\system32\*" "%WIN_DRV%\Windows\System32\" >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: Failed to stage system32 payload rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)
if not exist "%WIN_DRV%\Windows\Panther" mkdir "%WIN_DRV%\Windows\Panther"
copy /Y "%BUNDLE_DIR%\panther\Unattend.xml" "%WIN_DRV%\Windows\Panther\Unattend.xml" >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: Failed to stage Unattend.xml rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)
if exist "%BUNDLE_DIR%\MagiFw" (
    if not exist "%WIN_DRV%\Windows\System32\drivers\MagiFw" mkdir "%WIN_DRV%\Windows\System32\drivers\MagiFw"
    xcopy /Y /I /E "%BUNDLE_DIR%\MagiFw\*" "%WIN_DRV%\Windows\System32\drivers\MagiFw\" >> "%ILOG%" 2>&1
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: Failed to stage MagiFw payload rc=!ERRORLEVEL!. >> "%ILOG%"
        goto :fail
    )
)

echo [4b/6] Injecting MagiTestSign.cer into offline %WIN_DRV%\Windows\System32\config\SOFTWARE hive... >> "%ILOG%"
if exist "%BUNDLE_DIR%\system32\MagiTestSign.cer" (
    if exist "X:\magi\system32\magi_gpu_diag.exe" (
        "X:\magi\system32\magi_gpu_diag.exe" --install-cert "%BUNDLE_DIR%\system32\MagiTestSign.cer" >> "%ILOG%" 2>&1
        if !ERRORLEVEL! NEQ 0 (
            echo ERROR: magi_gpu_diag --install-cert failed rc=!ERRORLEVEL!. >> "%ILOG%"
            goto :fail
        )
    )
    reg unload HKLM\OFFSOFT >nul 2>&1
    reg load HKLM\OFFSOFT "%WIN_DRV%\Windows\System32\config\SOFTWARE" >> "%ILOG%" 2>&1
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: Failed to load offline SOFTWARE hive rc=!ERRORLEVEL!. >> "%ILOG%"
        goto :fail
    )
    set "OFFSOFT_LOADED=1"
    set "CERT_COPIED=0"
    set "CERT_ERR=0"
    call :copy_offline_certs
    reg unload HKLM\OFFSOFT >> "%ILOG%" 2>&1
    if !ERRORLEVEL! NEQ 0 (
        echo ERROR: Failed to unload offline SOFTWARE hive rc=!ERRORLEVEL!. >> "%ILOG%"
        goto :fail
    )
    set "OFFSOFT_LOADED="
    if "!CERT_ERR!" NEQ "0" (
        echo ERROR: Failed to copy test-signing certificate into offline SOFTWARE hive. >> "%ILOG%"
        goto :fail
    )
    if "!CERT_COPIED!"=="0" (
        echo ERROR: No TrustedPublisher certificate thumbprint found in WinPE store to copy offline. >> "%ILOG%"
        goto :fail
    )
    echo [4b/6] Offline certificate injection OK copied=!CERT_COPIED!. >> "%ILOG%"
) else (
    echo WARN: %BUNDLE_DIR%\system32\MagiTestSign.cer not found; skipping offline cert injection. >> "%ILOG%"
)

echo [5/6] Configuring UEFI BCD on %ESP_DRV% testsigning=on nointegritychecks=on... >> "%ILOG%"
if exist "%ESP_DRV%\sources\boot.wim" (
    echo [5/6] Removing temporary WinPE %ESP_DRV%\sources\boot.wim to free ESP space for bcdboot... >> "%ILOG%"
    del /F /Q "%ESP_DRV%\sources\boot.wim" >> "%ILOG%" 2>&1
    rmdir /S /Q "%ESP_DRV%\sources" >> "%ILOG%" 2>&1
)
if exist "%ESP_DRV%\EFI\Microsoft\Boot\BCD" del /F /A /Q "%ESP_DRV%\EFI\Microsoft\Boot\BCD" >nul 2>&1
if exist "%ESP_DRV%\EFI\Microsoft" rmdir /S /Q "%ESP_DRV%\EFI\Microsoft" >nul 2>&1
bcdboot %WIN_DRV%\Windows /s %ESP_DRV% /f UEFI >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: bcdboot failed rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {default} testsigning on >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: bcdedit testsigning on failed rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {default} nointegritychecks on >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: bcdedit nointegritychecks on failed rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {default} bootstatuspolicy IgnoreAllFailures >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: bcdedit bootstatuspolicy failed rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)
bcdedit /store %ESP_DRV%\EFI\Microsoft\Boot\BCD /set {bootmgr} timeout 0 >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo ERROR: bcdedit timeout failed rc=!ERRORLEVEL!. >> "%ILOG%"
    goto :fail
)

if not exist "X:\magi\update_drivers_only.flag" if /I "%SRC_DRV%"=="W:" if not "%MAGI_SRC_PART%"=="" if exist "%ESP_DRV%\magi_reclaim_src.flag" (
    set /a "NEXT_WIN11_PART=MAGI_WIN11_PART+1"
    set "RECLAIM_OK=0"
    if !MAGI_SRC_PART! EQU !NEXT_WIN11_PART! if "!MAGI_SRC_ADJACENT!"=="1" set "RECLAIM_OK=1"
    if "!RECLAIM_OK!"=="1" (
        echo [5b/6] Reclaiming verified temporary staging partition %MAGI_SRC_PART% W: into %MAGI_WIN11_PART% C: on disk %MAGI_EMMC_DISK%... >> "%ILOG%"
        echo select disk %MAGI_EMMC_DISK% > X:\dp_ext.txt
        echo select partition %MAGI_SRC_PART% >> X:\dp_ext.txt
        echo delete partition override >> X:\dp_ext.txt
        echo select volume C >> X:\dp_ext.txt
        echo extend >> X:\dp_ext.txt
        diskpart /s X:\dp_ext.txt >> "%ILOG%" 2>&1
        if !ERRORLEVEL! NEQ 0 (
            echo WARN: Failed to reclaim staging partition %MAGI_SRC_PART% rc=!ERRORLEVEL!. >> "%ILOG%"
        )
    ) else (
        echo WARN: Skipping staging reclaim because SRC partition %MAGI_SRC_PART% is not physically adjacent after WIN11 partition %MAGI_WIN11_PART%. >> "%ILOG%"
    )
)

echo [6/6] COMPLETE. Full Windows 11 24H2 Pro ARM64 (PL) installed. Rebooting... >> "%ILOG%"
copy /Y "%ILOG%" "%ESP_DRV%\magi_install_log.txt" >nul 2>&1
if exist "X:\magi\system32\magi_gpu_diag.exe" "X:\magi\system32\magi_gpu_diag.exe" --ramoops-file "%ILOG%"
type "%ILOG%"
wpeutil reboot
exit /b 0

:fail
if defined OFFSOFT_LOADED (
    reg unload HKLM\OFFSOFT >> "%ILOG%" 2>&1
    set "OFFSOFT_LOADED="
)
if not "%WIN_DRV%"=="" if exist "%WIN_DRV%\_dism_scratch" rmdir /s /q "%WIN_DRV%\_dism_scratch" >nul 2>&1
if not "%ESP_DRV%"=="" copy /Y "%ILOG%" "%ESP_DRV%\magi_install_log.txt" >nul 2>&1
if exist "X:\magi\system32\magi_gpu_diag.exe" "X:\magi\system32\magi_gpu_diag.exe" --ramoops-file "%ILOG%"
type "%ILOG%"
exit /b 1

:parse_wim_file
setlocal disabledelayedexpansion
set "P_FILE=%~1"
set "P_CUR="
set "P_IDX="
set "P_FOUND="
for /f "usebackq tokens=1,* delims=:" %%A in ("%P_FILE%") do (
    set "WIM_K=%%A"
    set "WIM_V=%%B"
    call :parse_wim_line
)
endlocal & set "ESD_IDX=%P_IDX%" & set "ESD_FOUND=%P_FOUND%"
exit /b 0

:parse_wim_line
setlocal enabledelayedexpansion
if not defined WIM_K endlocal & exit /b 0
set "K_VAL=!WIM_K:"=!"
if not defined K_VAL endlocal & exit /b 0
set "V_VAL="
if defined WIM_V set "V_VAL=!WIM_V:"=!"
set "K_I1=!K_VAL:Index=!"
set "K_I2=!K_VAL:Indeks=!"
if /I not "!K_I1!"=="!K_VAL!" goto :pwl_set_idx
if /I not "!K_I2!"=="!K_VAL!" goto :pwl_set_idx
if not defined V_VAL endlocal & exit /b 0
if defined P_FOUND endlocal & exit /b 0
if not defined P_CUR endlocal & exit /b 0
set "K_N1=!K_VAL:Name=!"
set "K_N2=!K_VAL:Nazwa=!"
if /I "!K_N1!"=="!K_VAL!" if /I "!K_N2!"=="!K_VAL!" endlocal & exit /b 0
set "V_PRO=!V_VAL:Windows 11 Pro=!"
if /I "!V_PRO!"=="!V_VAL!" endlocal & exit /b 0
set "V_PAD= !V_VAL! "
if /I not "!V_PAD:Education=!"=="!V_PAD!" endlocal & exit /b 0
if /I not "!V_PAD:Edukacja=!"=="!V_PAD!" endlocal & exit /b 0
if /I not "!V_PAD:Workstations=!"=="!V_PAD!" endlocal & exit /b 0
if /I not "!V_PAD:stacji=!"=="!V_PAD!" endlocal & exit /b 0
if /I not "!V_PAD:roboczych=!"=="!V_PAD!" endlocal & exit /b 0
if /I not "!V_PAD:Enterprise=!"=="!V_PAD!" endlocal & exit /b 0
if /I not "!V_PAD: N =!"=="!V_PAD!" endlocal & exit /b 0
set "RES_IDX=!P_CUR!"
endlocal & set "P_IDX=%RES_IDX%" & set "P_FOUND=1" & exit /b 0

:pwl_set_idx
if not defined V_VAL endlocal & set "P_CUR=" & exit /b 0
if not "!V_VAL!"=="!WIM_V!" endlocal & set "P_CUR=" & exit /b 0
set "NEW_IDX="
for /f "eol=0 tokens=2,*" %%N in ("1 !V_VAL!") do (
    setlocal disabledelayedexpansion
    for /f "eol=0 tokens=2" %%X in ("1 %%O") do (
        endlocal
        endlocal
        set "P_CUR="
        exit /b 0
    )
    for /f "eol=0 delims=0123456789" %%D in ("1%%N") do (
        endlocal
        endlocal
        set "P_CUR="
        exit /b 0
    )
    set "HAS_NZ="
    for /f "eol=A delims=0" %%Z in ("%%N") do set "HAS_NZ=1"
    if not defined HAS_NZ (
        endlocal
        endlocal
        set "P_CUR="
        exit /b 0
    )
    endlocal
    set "NEW_IDX=%%N"
)
if not defined NEW_IDX endlocal & set "P_CUR=" & exit /b 0
endlocal & set "P_CUR=%NEW_IDX%" & exit /b 0

:copy_offline_certs
setlocal disabledelayedexpansion
set "C_COPIED=0"
set "C_ERR=0"
for /f "delims=" %%K in ('reg query "HKLM\SOFTWARE\Microsoft\SystemCertificates\TrustedPublisher\Certificates" 2^>nul ^| find /I "\Certificates\"') do (
    set "CERT_TP_RAW=%%~nxK"
    call :copy_offline_cert
)
endlocal & set "CERT_COPIED=%C_COPIED%" & set "CERT_ERR=%C_ERR%"
exit /b 0

:copy_offline_cert
setlocal enabledelayedexpansion
if not defined CERT_TP_RAW endlocal & exit /b 0
set "TP_CHK=!CERT_TP_RAW:"=!"
if not "!TP_CHK!"=="!CERT_TP_RAW!" endlocal & exit /b 0
for /f "eol=0 delims=" %%T in ("A!CERT_TP_RAW!") do (
    setlocal disabledelayedexpansion
    for /f "eol=0 delims=0123456789ABCDEFabcdef" %%H in ("%%T") do (
        endlocal
        endlocal
        exit /b 0
    )
    endlocal
)
set "CERT_TP=!CERT_TP_RAW!"
reg query "HKLM\SOFTWARE\Microsoft\SystemCertificates\ROOT\Certificates\!CERT_TP!" >nul 2>&1
if !ERRORLEVEL! NEQ 0 endlocal & exit /b 0
set "C_OK=1"
reg copy "HKLM\SOFTWARE\Microsoft\SystemCertificates\ROOT\Certificates\!CERT_TP!" "HKLM\OFFSOFT\Microsoft\SystemCertificates\ROOT\Certificates\!CERT_TP!" /s /f >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 set "C_OK=0"
reg copy "HKLM\SOFTWARE\Microsoft\SystemCertificates\TrustedPublisher\Certificates\!CERT_TP!" "HKLM\OFFSOFT\Microsoft\SystemCertificates\TrustedPublisher\Certificates\!CERT_TP!" /s /f >> "%ILOG%" 2>&1
if !ERRORLEVEL! NEQ 0 set "C_OK=0"
if "!C_OK!"=="1" (
    endlocal & set /a "C_COPIED+=1" & exit /b 0
)
endlocal & set "C_ERR=1" & exit /b 0
