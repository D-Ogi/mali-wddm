# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$LlvmBin = "P:\BC-250\toolchain\llvm-23.1.4-win64\bin",
    [string]$OutDir  = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path
. (Join-Path $RepoRoot "tools\common\magi_root.ps1")
$WorkspaceRoot = Get-MagiWorkspaceRoot -RepoRoot $RepoRoot
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $WorkspaceRoot "build\efi-arm64"
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$clang   = Join-Path $LlvmBin "clang.exe"
$lldLink = Join-Path $LlvmBin "lld-link.exe"
if (-not (Test-Path $clang))   { throw "clang.exe not found at $clang" }
if (-not (Test-Path $lldLink)) { throw "lld-link.exe not found at $lldLink" }

$srcDir  = Join-Path $PSScriptRoot "src"
$mainObj = Join-Path $OutDir "main.obj"
$acpiObj = Join-Path $OutDir "acpi_check.obj"
$outEfi  = Join-Path $OutDir "magi-stage.efi"

$ccFlags = @(
    "--target=aarch64-unknown-windows",
    "-ffreestanding",
    "-fno-builtin",
    "-fno-stack-protector",
    "-mno-stack-arg-probe",
    "-mno-outline-atomics",
    "-fshort-wchar",
    "-O2",
    "-std=c11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-I", $srcDir,
    "-c"
)

Write-Host "==> Compiling magi-stage.efi (AArch64 PE32+ EFI_APPLICATION)"
& $clang @ccFlags (Join-Path $srcDir "acpi_check.c") -o $acpiObj
if ($LASTEXITCODE -ne 0) { throw "Failed to compile acpi_check.c" }

& $clang @ccFlags (Join-Path $srcDir "main.c") -o $mainObj
if ($LASTEXITCODE -ne 0) { throw "Failed to compile main.c" }

& $lldLink `
    /MACHINE:ARM64 `
    /SUBSYSTEM:EFI_APPLICATION `
    /ENTRY:efi_main `
    /NODEFAULTLIB `
    /OPT:REF `
    /OPT:ICF `
    "/OUT:$outEfi" `
    $mainObj $acpiObj
if ($LASTEXITCODE -ne 0) { throw "Failed to link magi-stage.efi" }

$bytes = [System.IO.File]::ReadAllBytes($outEfi)
$peOff = [BitConverter]::ToInt32($bytes, 0x3C)
$mach  = [BitConverter]::ToUInt16($bytes, $peOff + 4)
$subsys = [BitConverter]::ToUInt16($bytes, $peOff + 24 + 68)
if ($mach -ne 0xAA64 -or $subsys -ne 10) {
    throw ("Unexpected PE header: machine=0x{0:X4} subsystem={1}" -f $mach, $subsys)
}
Write-Host ("OK: {0} ({1} bytes, machine=0x{2:X4} ARM64, subsystem={3} EFI_APPLICATION)" -f $outEfi, $bytes.Length, $mach, $subsys)
