# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$Kits       = "",
    [string]$KitVersion = "10.0.26100.0",
    [string]$LlvmBin    = "P:\BC-250\toolchain\llvm-23.1.4-win64\bin",
    [string]$OutDir     = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
. (Join-Path $RepoRoot "tools\common\magi_root.ps1")
$WorkspaceRoot = Get-MagiWorkspaceRoot -RepoRoot $RepoRoot
if ([string]::IsNullOrWhiteSpace($Kits))   { $Kits   = Join-Path $WorkspaceRoot "toolchain\nuget" }
if ([string]::IsNullOrWhiteSpace($OutDir)) { $OutDir = Join-Path $WorkspaceRoot "build\gpu-diag-arm64" }

$sdkRoot = Join-Path $Kits "microsoft.windows.sdk.cpp\c"
$sdkArm  = Join-Path $Kits "microsoft.windows.sdk.cpp.arm64\c"
$clangCl = Join-Path $LlvmBin "clang-cl.exe"
$lldLink = Join-Path $LlvmBin "lld-link.exe"

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$ccFlags = @(
    "--target=aarch64-pc-windows-msvc",
    "/nologo", "/c", "/O2", "/W4", "/WX", "/GS-", "/TC", "-fno-builtin",
    "/D_ARM64_=1", "/DARM64=1", "/D_WIN64=1",
    "/DNTDDI_VERSION=0x0A00000C", "/D_WIN32_WINNT=0x0A00",
    "/imsvc", "$sdkRoot\Include\$KitVersion\um",
    "/imsvc", "$sdkRoot\Include\$KitVersion\shared",
    "/imsvc", "$sdkRoot\Include\$KitVersion\ucrt",
    "/I$(Join-Path $RepoRoot 'driver\contract')"
)

$crtSrc = Join-Path $OutDir "crt_diag.c"
@"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
extern int main(void);
void *memset(void *dst, int val, size_t n) {
    unsigned char *p = (unsigned char *)dst;
    while (n--) *p++ = (unsigned char)val;
    return dst;
}
void mainCRTStartup(void);
static void (*volatile g_magi_reloc_anchor)(void) = mainCRTStartup;
void mainCRTStartup(void) {
    if (!g_magi_reloc_anchor) ExitProcess(1u);
    ExitProcess((UINT)main());
}
"@ | Set-Content -Encoding ASCII -Path $crtSrc

$exeOut = Join-Path $OutDir "magi_gpu_diag.exe"
$mingwGcc = "P:\BC-250\toolchain\llvm-mingw-20261020-ucrt-x86_64\bin\aarch64-w64-mingw32-gcc.exe"
if (Test-Path $mingwGcc) {
    Write-Host "==> Compiling & linking magi_gpu_diag.exe (ARM64 llvm-mingw UCRT)"
    & $mingwGcc -O2 -Wall -Wextra -Werror `
        "-I$(Join-Path $RepoRoot 'driver\contract')" `
        (Join-Path $PSScriptRoot "magi_gpu_diag.c") `
        -o $exeOut -lkernel32 -ladvapi32
    if ($LASTEXITCODE -ne 0) { throw "llvm-mingw build failed: magi_gpu_diag.exe" }
    $hash = (Get-FileHash -Algorithm SHA256 -Path $exeOut).Hash
    Write-Host "OK: $exeOut (SHA256=$hash)"
    exit 0
}

Write-Host "==> Compiling magi_gpu_diag.exe (ARM64 WDDM GPU Diagnostics)"
$obj1 = Join-Path $OutDir "magi_gpu_diag.obj"
$obj2 = Join-Path $OutDir "crt_diag.obj"
& $clangCl @ccFlags "/Fo$obj1" (Join-Path $PSScriptRoot "magi_gpu_diag.c")
if ($LASTEXITCODE -ne 0) { throw "Compile failed: magi_gpu_diag.c" }
& $clangCl @ccFlags "/Fo$obj2" $crtSrc
if ($LASTEXITCODE -ne 0) { throw "Compile failed: crt_diag.c" }

$umLib = "$sdkArm\Lib\$KitVersion\um\arm64"
if (-not (Test-Path $umLib)) { $umLib = "$sdkRoot\Lib\$KitVersion\um\arm64" }
$exeOut = Join-Path $OutDir "magi_gpu_diag.exe"

Write-Host "==> Linking $exeOut"
& $lldLink `
    /NOLOGO /MACHINE:ARM64 /SUBSYSTEM:CONSOLE,10.00 /ENTRY:mainCRTStartup `
    /NODEFAULTLIB /OPT:REF /OPT:ICF /NXCOMPAT /DYNAMICBASE /Brepro `
    "/LIBPATH:$umLib" "/OUT:$exeOut" $obj1 $obj2 kernel32.lib
if ($LASTEXITCODE -ne 0) { throw "Link failed: magi_gpu_diag.exe" }

$hash = (Get-FileHash -Algorithm SHA256 -Path $exeOut).Hash
Write-Host "OK: $exeOut (SHA256=$hash)"
