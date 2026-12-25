# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$Kits       = "",
    [string]$KitVersion = "10.0.26100.0",
    [string]$LlvmBin    = "P:\BC-250\toolchain\llvm-23.1.4-win64\bin",
    [string]$OutDir     = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path
. (Join-Path $RepoRoot "tools\common\magi_root.ps1")
$WorkspaceRoot = Get-MagiWorkspaceRoot -RepoRoot $RepoRoot
if ([string]::IsNullOrWhiteSpace($Kits))   { $Kits   = Join-Path $WorkspaceRoot "toolchain\nuget" }
if ([string]::IsNullOrWhiteSpace($OutDir)) { $OutDir = Join-Path $WorkspaceRoot "build\dualboot-arm64" }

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
    "/I$PSScriptRoot"
)

$exeOut = Join-Path $OutDir "MagiBootSwitch.exe"
$rcSrc  = Join-Path $PSScriptRoot "MagiBootSwitch.rc"
$mingwBin = "P:\BC-250\toolchain\llvm-mingw-20261020-ucrt-x86_64\bin"
$mingwGcc = Join-Path $mingwBin "aarch64-w64-mingw32-gcc.exe"
$mingwWindres = Join-Path $mingwBin "aarch64-w64-mingw32-windres.exe"
if (Test-Path $mingwGcc) {
    $resObj = Join-Path $OutDir "MagiBootSwitch_res.o"
    Write-Host "==> Compiling MagiBootSwitch.rc (UAC requireAdministrator manifest)"
    & $mingwWindres "-I$PSScriptRoot" -i $rcSrc -O coff -o $resObj
    if ($LASTEXITCODE -ne 0) { throw "windres failed: MagiBootSwitch.rc" }

    Write-Host "==> Compiling & linking MagiBootSwitch.exe (ARM64 llvm-mingw UCRT)"
    & $mingwGcc -O2 -Wall -Wextra -Werror `
        "-I$PSScriptRoot" `
        (Join-Path $PSScriptRoot "MagiBootSwitch.c") `
        (Join-Path $PSScriptRoot "android_bcb.c") `
        $resObj `
        -o $exeOut -lkernel32 -luser32 -ladvapi32
    if ($LASTEXITCODE -ne 0) { throw "llvm-mingw build failed: MagiBootSwitch.exe" }
    $hash = (Get-FileHash -Algorithm SHA256 -Path $exeOut).Hash
    Write-Host "OK: $exeOut (SHA256=$hash)"
    exit 0
}

$objs = @()
Write-Host "==> Compiling MagiBootSwitch.exe (ARM64 Windows Dual-Boot Switcher)"
foreach ($src in @("MagiBootSwitch.c", "android_bcb.c")) {
    $obj = Join-Path $OutDir ([IO.Path]::ChangeExtension($src, ".obj"))
    & $clangCl @ccFlags "/Fo$obj" (Join-Path $PSScriptRoot $src)
    if ($LASTEXITCODE -ne 0) { throw "Compile failed: $src" }
    $objs += $obj
}

$umLib = "$sdkArm\Lib\$KitVersion\um\arm64"
if (-not (Test-Path $umLib)) { $umLib = "$sdkRoot\Lib\$KitVersion\um\arm64" }
$exeOut = Join-Path $OutDir "MagiBootSwitch.exe"

# Provide minimal freestanding CRT entry + memset/memcpy so zero UCRT/VCRUNTIME DLL needed!
$crtSrc = Join-Path $OutDir "crt_min.c"
@"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
#include <stdint.h>

extern int main(int argc, char **argv);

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
    LPSTR cmd = GetCommandLineA();
    char *argv[16];
    int argc = 0;
    static char buf[512];
    size_t i = 0;
    while (cmd && cmd[i] && i + 1 < sizeof(buf)) { buf[i] = cmd[i]; i++; }
    buf[i] = '\0';
    char *p = buf;
    while (*p && argc < 16) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (*p == '"') {
            p++;
            argv[argc++] = p;
            while (*p && *p != '"') p++;
            if (*p == '"') *p++ = '\0';
        } else {
            argv[argc++] = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (*p) *p++ = '\0';
        }
    }
    ExitProcess((UINT)main(argc, argv));
}
"@ | Set-Content -Encoding ASCII -Path $crtSrc

$crtObj = Join-Path $OutDir "crt_min.obj"
& $clangCl @ccFlags "/Fo$crtObj" $crtSrc
if ($LASTEXITCODE -ne 0) { throw "Compile failed: crt_min.c" }
$objs += $crtObj

$llvmRc = Join-Path $LlvmBin "llvm-rc.exe"
if (-not (Test-Path $llvmRc)) { throw "Required resource compiler not found: $llvmRc" }
$resOut = Join-Path $OutDir "MagiBootSwitch.res"
& $llvmRc "/I$PSScriptRoot" "/FO$resOut" $rcSrc
if ($LASTEXITCODE -ne 0) { throw "llvm-rc failed: MagiBootSwitch.rc" }
$objs += $resOut

Write-Host "==> Linking $exeOut"
& $lldLink `
    /NOLOGO /MACHINE:ARM64 /SUBSYSTEM:CONSOLE,10.00 /ENTRY:mainCRTStartup `
    /NODEFAULTLIB /OPT:REF /OPT:ICF /NXCOMPAT /DYNAMICBASE /Brepro `
    "/LIBPATH:$umLib" "/OUT:$exeOut" @objs kernel32.lib user32.lib advapi32.lib
if ($LASTEXITCODE -ne 0) { throw "Link failed: MagiBootSwitch.exe" }

$hash = (Get-FileHash -Algorithm SHA256 -Path $exeOut).Hash
Write-Host "OK: $exeOut (SHA256=$hash)"
