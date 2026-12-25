# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$LlvmBin = "P:\BC-250\toolchain\llvm-23.1.4-win64\bin",
    [string]$DtbPath = "E:\Android\doogee-u10\unpacked\resource_entries\rk-kernel.dtb",
    [switch]$QemuTest
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path
$OutDir   = Join-Path $RepoRoot "build\e01b-probe"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$clang   = Join-Path $LlvmBin "clang.exe"
$lld     = Join-Path $LlvmBin "ld.lld.exe"
$objcopy = Join-Path $LlvmBin "llvm-objcopy.exe"

function Build-Probe([string]$Tag, [string[]]$ExtraDefs) {
    $startObj = Join-Path $OutDir "start_$Tag.o"
    $probeObj = Join-Path $OutDir "probe_$Tag.o"
    $elf      = Join-Path $OutDir "e01b_$Tag.elf"
    $img      = Join-Path $OutDir "Image-$Tag"

    $common = @(
        "--target=aarch64-none-elf",
        "-mcpu=cortex-a53",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-fPIE",
        "-mstrict-align",
        "-mgeneral-regs-only",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror"
    ) + $ExtraDefs

    & $clang @common -c (Join-Path $PSScriptRoot "start.S") -o $startObj
    if ($LASTEXITCODE -ne 0) { throw "Failed to assemble start.S ($Tag)" }

    & $clang @common -std=c11 -c (Join-Path $PSScriptRoot "probe.c") -o $probeObj
    if ($LASTEXITCODE -ne 0) { throw "Failed to compile probe.c ($Tag)" }

    & $lld -T (Join-Path $PSScriptRoot "linker.ld") -nostdlib --no-dynamic-linker $startObj $probeObj -o $elf
    if ($LASTEXITCODE -ne 0) { throw "Failed to link $elf" }

    & $objcopy -O binary $elf $img
    if ($LASTEXITCODE -ne 0) { throw "Failed to objcopy $img" }

    $bytes = [System.IO.File]::ReadAllBytes($img)
    $magic = [System.Text.Encoding]::ASCII.GetString($bytes, 0x38, 4)
    if ($magic -ne "ARMd") { throw "Missing ARM64 Image magic in $img (got $magic)" }
    Write-Host ("OK: {0} ({1} bytes, magic=ARMd)" -f $img, $bytes.Length)
    return $img
}

$qemuImg   = Build-Probe -Tag "qemu"   -ExtraDefs @("-DE01B_QEMU_VIRT=1")
$rk3562Img = Build-Probe -Tag "rk3562" -ExtraDefs @()

if (Test-Path $DtbPath) {
    $bootImg = Join-Path $OutDir "e01b_rk3562_boot.img"
    & python (Join-Path $RepoRoot "tools\boot-kit\pack_boot_img.py") `
        --payload $rk3562Img `
        --dtb $DtbPath `
        --out $bootImg `
        --header-version 2 `
        --kernel-addr 0x00400000 `
        --dtb-addr 0x08300000 `
        --board-name "magi-e01b-probe" `
        --cmdline "magi.probe=e01b"
    if ($LASTEXITCODE -ne 0) { throw "pack_boot_img failed" }
}

if ($QemuTest) {
    $qemu = "C:\Users\desktop\scoop\apps\qemu\current\qemu-system-aarch64.exe"
    $log  = Join-Path $OutDir "qemu-e01b-probe.log"
    if (Test-Path $log) { Remove-Item -Force $log }
    Write-Host "==> Booting Image-qemu live inside QEMU AArch64 (Cortex-A53)..."
    $proc = Start-Process -FilePath $qemu -ArgumentList @(
        "-M", "virt", "-cpu", "cortex-a53", "-m", "512",
        "-display", "none", "-kernel", $qemuImg,
        "-serial", "file:$log", "-monitor", "none"
    ) -NoNewWindow -PassThru
    if (-not $proc.WaitForExit(20000)) {
        try { $proc.Kill() } catch {}
        throw "QEMU e01b probe timed out"
    }
    $txt = Get-Content -Path $log -Raw
    Write-Host $txt
    if (-not ($txt -match "MAGI_E01B_PROBE_PASS")) {
        throw "QEMU e01b probe did not print MAGI_E01B_PROBE_PASS"
    }
    Write-Host "OK: QEMU bare-metal AArch64 E01b probe PASSED!"
}
