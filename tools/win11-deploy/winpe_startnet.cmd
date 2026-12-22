@echo off
REM SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
REM Magi WinPE 24H2 ARM64 Bring-Up & Automated Driver Test / Win11 Installer

set "LOG=X:\magi_live_log.txt"
echo === MAGI WINPE 24H2 ARM64 LIVE BRING-UP === > "%LOG%"
echo === MAGI WINPE 24H2 ARM64 LIVE BRING-UP ===

wpeinit >> "%LOG%" 2>&1

if exist "X:\magi\system32\MagiTestSign.cer" (
    echo [1] Trusting MagiTestSign.cer...
    certutil -addstore -f Root "X:\magi\system32\MagiTestSign.cer" >> "%LOG%" 2>&1
    certutil -addstore -f TrustedPublisher "X:\magi\system32\MagiTestSign.cer" >> "%LOG%" 2>&1
)

if exist "X:\magi\MagiFw" (
    if not exist "X:\Windows\System32\drivers\MagiFw" mkdir "X:\Windows\System32\drivers\MagiFw"
    xcopy /Y /I "X:\magi\MagiFw\*" "X:\Windows\System32\drivers\MagiFw\" >> "%LOG%" 2>&1
)

echo [2] Loading Magi ARM64 drivers (eMMC, Touch, WDDM GPU, Wi-Fi, BT)...
for %%I in (
    "X:\magi\drivers\rk3562emmc\rk3562emmc.inf"
    "X:\magi\drivers\magitouch\magitouch.inf"
    "X:\magi\drivers\magikmd\magikmd.inf"
    "X:\magi\drivers\magiwifi\magiwifi.inf"
    "X:\magi\drivers\magibt\magibt.inf"
) do (
    if exist %%I (
        echo   drvload %%~nxI
        echo --- drvload %%~nxI --- >> "%LOG%"
        drvload %%I >> "%LOG%" 2>&1
    )
)

echo [3] Checking Disk 0 (internal 128 GB eMMC via rk3562emmc.sys)...
echo list disk > X:\dp.txt
echo list vol >> X:\dp.txt
echo --- diskpart --- >> "%LOG%"
diskpart /s X:\dp.txt >> "%LOG%" 2>&1
type X:\dp.txt >nul

echo [4] Running Magi WDDM GPU Diagnostics + Stage M5 Mali-G52 Hardware Selftest...
echo --- magi_gpu_diag --- >> "%LOG%"
if exist "X:\magi\system32\magi_gpu_diag.exe" (
    "X:\magi\system32\magi_gpu_diag.exe" >> "%LOG%" 2>&1
)

echo [5] Checking PnP device status...
echo --- pnputil problem devices --- >> "%LOG%"
pnputil /enum-devices /problem >> "%LOG%" 2>&1

REM Persist live log to FAT32 ESP if mounted by rk3562emmc.sys
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
    if exist "%%D:\EFI\Microsoft\Boot\bootmgfw.efi" (
        copy /Y "%LOG%" "%%D:\magi_live_log.txt" >nul 2>&1
        echo Saved live log to %%D:\magi_live_log.txt
    )
)

type "%LOG%"

REM If full Windows 11 24H2 Pro PL ESD is staged on win11 NTFS partition, run installer!
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
    if exist "%%D:\magi-install\win11-24h2-arm64-pl.esd" (
        echo Found Windows 11 24H2 Pro ESD on %%D:\magi-install -> starting installation!
        call "X:\magi\winpe_install_win11.cmd"
    )
)
