# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
<#
.SYNOPSIS
Zero-photo automated RAM-boot + ramoops/pstore UEFI log reader for DOOGEE U10 (RK3562).

.DESCRIPTION
1. Reboots Unit A from Android ADB to fastboot (or uses an active fastboot session).
2. RAM-boots rk3562_uefi_boot.img via `fastboot boot` (zero eMMC writes).
3. When UEFI warm-reboots back into Android (after capturing eMMC/ACPI/GOP telemetry into
   /reserved-memory/ramoops@110000), waits for ADB and pulls /sys/fs/pstore/console-ramoops-0
   and pmsg-ramoops-0 over the existing USB-C cable.
#>
[CmdletBinding()]
param(
    [string]$BootImg = "P:\Magi\build\edk2-rk3562\rk3562_uefi_boot.img",
    [string]$PlatformTools = "E:\Android\sdk\platform-tools",
    [int]$WaitAndroidSec = 75
)

$ErrorActionPreference = "Stop"
$adb = Join-Path $PlatformTools "adb.exe"
$fb  = Join-Path $PlatformTools "fastboot.exe"

$fbDev = & $fb devices
if (-not $fbDev) {
    $adbDev = & $adb devices
    if ($adbDev -match '\tdevice') {
        Write-Host "==> Rebooting Unit A from Android ADB into fastboot..."
        & $adb reboot bootloader
        for ($i = 0; $i -lt 30; $i++) {
            Start-Sleep -Seconds 1
            $fbDev = & $fb devices
            if ($fbDev) { break }
        }
    }
}

if (-not $fbDev) {
    throw "No fastboot or ADB device found. Hold Power ~8s once to return to Android/fastboot."
}

Write-Host "==> RAM-booting $BootImg..."
& $fb boot $BootImg
if ($LASTEXITCODE -ne 0) { throw "fastboot boot failed" }

Write-Host "==> Waiting up to ${WaitAndroidSec}s for UEFI warm-reboot back to fastboot or Android ADB..."
$adbReady = $false
for ($i = 0; $i -lt $WaitAndroidSec; $i += 2) {
    Start-Sleep -Seconds 2
    $fbBack = & $fb devices
    if ($fbBack) {
        # Verify fastboot is genuinely answering (not a stale USB handle before DCTL disconnect).
        & $fb getvar product 2>&1 | Out-Null
        if ($LASTEXITCODE -eq 0) {
            Write-Host "==> UEFI warm-rebooted cleanly to fastboot after ${i}s; issuing fastboot reboot to Android..."
            & $fb reboot | Out-Null
            continue
        }
    }
    $d = & $adb devices
    if ($d -match '\tdevice') {
        $adbReady = $true
        Write-Host "==> Android ADB back online after ${i}s!"
        break
    }
}

if (-not $adbReady) {
    Write-Host "NOTE: Device did not warm-reboot to Android within ${WaitAndroidSec}s (likely booted ESP / stayed in UEFI Shell)."
    exit 0
}

Write-Host "==> Reading UEFI persistent log from /sys/fs/pstore/..."
& $adb shell "ls -la /sys/fs/pstore/ 2>&1"
Write-Host "--- console-ramoops-0 ---"
& $adb shell "cat /sys/fs/pstore/console-ramoops-0 2>&1"
Write-Host "--- pmsg-ramoops-0 ---"
& $adb shell "cat /sys/fs/pstore/pmsg-ramoops-0 2>&1"
