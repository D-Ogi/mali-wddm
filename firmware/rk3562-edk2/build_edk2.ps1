# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$Edk2Dir = "P:\edk2-ws\edk2",
    [string]$LlvmBin = "P:\BC-250\toolchain\llvm-23.1.4-win64\bin",
    [string]$IaslDir = "P:\BC-250\toolchain\acpica-iasl-20260930",
    [string]$DtbPath = "E:\Android\doogee-u10\unpacked\resource_entries\rk-kernel.dtb",
    [ValidateSet("RELEASE", "DEBUG")]
    [string]$Target  = "RELEASE"
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
. (Join-Path $RepoRoot "tools\common\magi_root.ps1")
$WorkspaceRoot = Get-MagiWorkspaceRoot -RepoRoot $RepoRoot
$AcpiDir  = Join-Path $WorkspaceRoot "build\acpi-rk3562"
$OutDir   = Join-Path $WorkspaceRoot "build\edk2-rk3562"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

if (-not (Test-Path (Join-Path $Edk2Dir "edksetup.bat"))) {
    throw "EDK II tree not found at $Edk2Dir"
}

Write-Host "==> 1. Generating and verifying RK3562 ACPI 6.5 tables..."
& python (Join-Path $RepoRoot "tools\acpi\build_acpi_tables.py") --out $AcpiDir --verify
if ($LASTEXITCODE -ne 0) { throw "ACPI build/verify failed" }

Write-Host "==> 2. Building Rk3562Pkg (AARCH64, CLANGDWARF, $Target)..."
$acpiSlash  = $AcpiDir -replace "\\", "/"
$pkgPath    = "$Edk2Dir;$(Join-Path $RepoRoot 'firmware\rk3562-edk2')"
$clangBin   = $LlvmBin.TrimEnd("\") + "\"
$iaslPrefix = $IaslDir.TrimEnd("\") + "\"

$cmd = @"
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set "WORKSPACE=$Edk2Dir"
set "PACKAGES_PATH=$pkgPath"
set "EDK_TOOLS_PATH=$Edk2Dir\BaseTools"
set "EDK_TOOLS_BIN=$Edk2Dir\BaseTools\Bin\Win32"
set "PYTHON_COMMAND=python"
set "CLANGDWARF_BIN=$clangBin"
set "IASL_PREFIX=$iaslPrefix"
cd /d "$Edk2Dir"
call edksetup.bat >nul
build -a AARCH64 -t CLANGDWARF -b $Target -n $env:NUMBER_OF_PROCESSORS -p Rk3562Pkg/Rk3562Pkg.dsc -D MAGI_ACPI_DIR=$acpiSlash
"@

$tmpBat = Join-Path $OutDir "run_edk2_build.cmd"
Set-Content -Path $tmpBat -Value $cmd -Encoding ascii
& cmd.exe /c $tmpBat
if ($LASTEXITCODE -ne 0) { throw "EDK II build failed ($LASTEXITCODE)" }

$fdSrc = Join-Path $Edk2Dir "Build\Rk3562Pkg\${Target}_CLANGDWARF\FV\RK3562_EFI.fd"
if (-not (Test-Path $fdSrc)) { throw "Expected FD not found at $fdSrc" }

$fdDst = Join-Path $OutDir "RK3562_EFI.fd"
Copy-Item $fdSrc $fdDst -Force

$bytes = [System.IO.File]::ReadAllBytes($fdDst)
$magic = [System.Text.Encoding]::ASCII.GetString($bytes, 0x38, 4)
if ($magic -ne "ARMd") { throw "RK3562_EFI.fd missing ARM64 Image magic (got $magic)" }
Write-Host ("OK: {0} ({1} bytes, magic=ARMd)" -f $fdDst, $bytes.Length)

if (Test-Path $DtbPath) {
    $bootImg = Join-Path $OutDir "rk3562_uefi_boot.img"
    & python (Join-Path $RepoRoot "tools\boot-kit\pack_boot_img.py") `
        --payload $fdDst `
        --rsce-dtb $DtbPath `
        --out $bootImg `
        --header-version 2 `
        --kernel-addr 0x00400000 `
        --dtb-addr 0x08300000 `
        --board-name "magi-rk3562-efi" `
        --cmdline "magi.stage=edk2"
    if ($LASTEXITCODE -ne 0) { throw "pack_boot_img failed" }
}
