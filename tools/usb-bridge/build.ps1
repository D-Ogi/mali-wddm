# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Build Magi ARM64 USB-C Bridge (magi_usb_bridge.exe) using llvm-mingw ARM64 UCRT
# (full CRT startup + LoadConfig + .reloc so Windows 11 24H2 ARM64 never returns 0xC000007B).
[CmdletBinding()]
param(
    [string]$MingwBin   = "P:\BC-250\toolchain\llvm-mingw-20261020-ucrt-x86_64\bin",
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
if ([string]::IsNullOrWhiteSpace($OutDir)) { $OutDir = Join-Path $WorkspaceRoot "build\usb-bridge-arm64" }

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$exeOut = Join-Path $OutDir "magi_usb_bridge.exe"
$mingwGcc = Join-Path $MingwBin "aarch64-w64-mingw32-gcc.exe"

if (Test-Path $mingwGcc) {
    Write-Host "==> Compiling magi_usb_bridge.exe (ARM64 llvm-mingw UCRT)"
    & $mingwGcc -O2 -Wall -Wextra -Werror `
        "-I$PSScriptRoot" `
        (Join-Path $PSScriptRoot "magi_usb_bridge.c") `
        -lkernel32 -ladvapi32 -lcfgmgr32 -lws2_32 -lbcrypt -lshell32 `
        -o $exeOut
    if ($LASTEXITCODE -ne 0) { throw "Build failed: magi_usb_bridge.exe" }
    $hash = (Get-FileHash -Algorithm SHA256 -Path $exeOut).Hash
    Write-Host "OK: $exeOut (SHA256=$hash)"
    exit 0
}

$sdkRoot = Join-Path $Kits "microsoft.windows.sdk.cpp\c"
$sdkArm  = Join-Path $Kits "microsoft.windows.sdk.cpp.arm64\c"
$clangCl = Join-Path $LlvmBin "clang-cl.exe"
$lldLink = Join-Path $LlvmBin "lld-link.exe"

$ccFlags = @(
    "--target=aarch64-pc-windows-msvc",
    "/nologo", "/c", "/O2", "/W4", "/WX", "/GS-", "/TC", "-fno-builtin",
    "/D_ARM64_=1", "/DARM64=1", "/D_WIN64=1",
    "/DNTDDI_VERSION=0x0A00000C", "/D_WIN32_WINNT=0x0A00",
    "/imsvc", "$sdkRoot\Include\$KitVersion\um",
    "/imsvc", "$sdkRoot\Include\$KitVersion\shared",
    "/imsvc", "$sdkRoot\Include\$KitVersion\ucrt",
    "/I$PSScriptRoot"
)

$crtSrc = Join-Path $OutDir "crt_bridge.c"
@"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
extern int magi_bridge_main(void);
void *memset(void *dst, int val, size_t n) {
    unsigned char *p = (unsigned char *)dst;
    while (n--) *p++ = (unsigned char)val;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}
void mainCRTStartup(void);
static void (*volatile g_magi_reloc_anchor)(void) = mainCRTStartup;
void mainCRTStartup(void) {
    if (!g_magi_reloc_anchor) ExitProcess(1u);
    ExitProcess((UINT)magi_bridge_main());
}
"@ | Set-Content -Encoding ASCII -Path $crtSrc

Write-Host "==> Compiling magi_usb_bridge.exe (ARM64 clang-cl fallback)"
$obj1 = Join-Path $OutDir "magi_usb_bridge.obj"
$obj2 = Join-Path $OutDir "crt_bridge.obj"
& $clangCl @ccFlags "/Fo$obj1" (Join-Path $PSScriptRoot "magi_usb_bridge.c")
if ($LASTEXITCODE -ne 0) { throw "Compile failed: magi_usb_bridge.c" }
& $clangCl @ccFlags "/Fo$obj2" $crtSrc
if ($LASTEXITCODE -ne 0) { throw "Compile failed: crt_bridge.c" }

$umLib = "$sdkArm\Lib\$KitVersion\um\arm64"
if (-not (Test-Path $umLib)) { $umLib = "$sdkRoot\Lib\$KitVersion\um\arm64" }

Write-Host "==> Linking $exeOut"
& $lldLink `
    /NOLOGO /MACHINE:ARM64 /SUBSYSTEM:CONSOLE,10.00 /ENTRY:mainCRTStartup `
    /NODEFAULTLIB /OPT:REF /OPT:ICF /NXCOMPAT /DYNAMICBASE /Brepro `
    "/LIBPATH:$umLib" "/OUT:$exeOut" $obj1 $obj2 `
    kernel32.lib advapi32.lib cfgmgr32.lib ws2_32.lib bcrypt.lib shell32.lib
if ($LASTEXITCODE -ne 0) { throw "Link failed: magi_usb_bridge.exe" }

$hash = (Get-FileHash -Algorithm SHA256 -Path $exeOut).Hash
Write-Host "OK: $exeOut (SHA256=$hash)"
