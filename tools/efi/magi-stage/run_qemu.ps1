# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$QemuExe = "C:\Users\desktop\scoop\apps\qemu\current\qemu-system-aarch64.exe",
    [string]$Edk2Fd  = "C:\Users\desktop\scoop\apps\qemu\current\share\edk2-aarch64-code.fd",
    [string]$LogOut  = "",
    [int]$TimeoutSec = 45
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path

if (-not (Test-Path $QemuExe)) { throw "qemu-system-aarch64.exe not found at $QemuExe" }
if (-not (Test-Path $Edk2Fd))  { throw "edk2-aarch64-code.fd not found at $Edk2Fd" }

# 1. Ensure magi-stage.efi and RK3562 ACPI tables are freshly built.
& pwsh -NoProfile -File (Join-Path $PSScriptRoot "build.ps1")
if ($LASTEXITCODE -ne 0) { throw "magi-stage.efi build failed" }

$acpiOut = Join-Path $RepoRoot "build\acpi-rk3562"
& python (Join-Path $RepoRoot "tools\acpi\build_acpi_tables.py") --out $acpiOut --verify
if ($LASTEXITCODE -ne 0) { throw "ACPI build/verify failed" }

# 2. Populate a fresh virtual ESP FAT tree for QEMU vvfat.
$espRoot  = Join-Path $RepoRoot "build\qemu-esp"
$efiBoot  = Join-Path $espRoot "EFI\BOOT"
$magiAcpi = Join-Path $espRoot "MAGI\ACPI"
if (Test-Path $espRoot) { Remove-Item -Recurse -Force $espRoot }
New-Item -ItemType Directory -Force -Path $efiBoot, $magiAcpi | Out-Null

Copy-Item (Join-Path $RepoRoot "build\efi-arm64\magi-stage.efi") (Join-Path $efiBoot "BOOTAA64.EFI")
foreach ($tbl in @("FADT.aml", "MADT.aml", "GTDT.aml", "SPCR.aml", "PPTT.aml", "DSDT.aml")) {
    Copy-Item (Join-Path $acpiOut $tbl) (Join-Path $magiAcpi $tbl)
}

# 3. Boot AArch64 Cortex-A53 VM with real EDK II UEFI firmware and ramfb GOP.
$serialLog = if ([string]::IsNullOrWhiteSpace($LogOut)) {
    Join-Path $RepoRoot "build\efi-arm64\qemu-aarch64-boot.log"
} else {
    $LogOut
}
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $serialLog) | Out-Null
if (Test-Path $serialLog) { Remove-Item -Force $serialLog }

$qemuArgs = @(
    "-M", "virt",
    "-cpu", "cortex-a53",
    "-smp", "4",
    "-m", "1024",
    "-display", "none",
    "-device", "ramfb",
    "-drive", "if=pflash,format=raw,readonly=on,file=$Edk2Fd",
    "-drive", "if=none,id=esp0,format=raw,file=fat:rw:$espRoot",
    "-device", "virtio-blk-pci,drive=esp0",
    "-serial", "file:$serialLog",
    "-monitor", "none"
)

Write-Host "==> Booting magi-stage.efi live inside QEMU AArch64 (Cortex-A53 + EDK II)..."
$proc = Start-Process -FilePath $QemuExe -ArgumentList $qemuArgs -NoNewWindow -PassThru
$exited = $proc.WaitForExit($TimeoutSec * 1000)
if (-not $exited) {
    try { $proc.Kill() } catch {}
    throw "QEMU timed out after ${TimeoutSec}s (partial log at $serialLog)"
}

$logText = Get-Content -Path $serialLog -Raw -ErrorAction SilentlyContinue
Write-Host $logText

if (-not ($logText -match "MAGI_STAGE_SELFTEST_PASS")) {
    throw "QEMU boot did not report MAGI_STAGE_SELFTEST_PASS (exit=$($proc.ExitCode))"
}
Write-Host "OK: QEMU AArch64 EDK II live boot passed! Log: $serialLog"
