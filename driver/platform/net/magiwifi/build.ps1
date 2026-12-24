# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$Kits       = "",
    [string]$KitVersion = "10.0.26100.0",
    [string]$LlvmBin    = "",
    [string]$OutDir     = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..\..")).Path
. (Join-Path $RepoRoot "tools\common\magi_root.ps1")
$WorkspaceRoot = Get-MagiWorkspaceRoot -RepoRoot $RepoRoot
if ([string]::IsNullOrWhiteSpace($Kits))   { $Kits   = Join-Path $WorkspaceRoot "toolchain\nuget" }
if ([string]::IsNullOrWhiteSpace($OutDir)) { $OutDir = Join-Path $WorkspaceRoot "build\wifi-arm64" }

$clangCl = ""
if (-not [string]::IsNullOrWhiteSpace($LlvmBin)) {
    $clangCl = Join-Path $LlvmBin "clang-cl.exe"
} elseif (-not [string]::IsNullOrWhiteSpace($env:MAGI_CLANG_CL) -and (Test-Path $env:MAGI_CLANG_CL)) {
    $clangCl = $env:MAGI_CLANG_CL
    $LlvmBin = Split-Path -Path $clangCl -Parent
} elseif (-not [string]::IsNullOrWhiteSpace($env:MAGI_LLVM_BIN) -and (Test-Path (Join-Path $env:MAGI_LLVM_BIN "clang-cl.exe"))) {
    $LlvmBin = $env:MAGI_LLVM_BIN
    $clangCl = Join-Path $LlvmBin "clang-cl.exe"
} else {
    $cmd = Get-Command clang-cl.exe -ErrorAction SilentlyContinue
    if ($cmd) {
        $clangCl = $cmd.Source
        $LlvmBin = Split-Path -Path $clangCl -Parent
    } else {
        # Documented local toolchain fallbacks when MAGI_CLANG_CL / PATH are unset.
        $candidates = @(
            (Join-Path $WorkspaceRoot "toolchain\llvm\bin"),
            (Join-Path $env:ProgramFiles "LLVM\bin"),
            "P:\BC-250\toolchain\llvm-23.1.4-win64\bin"
        )
        foreach ($cand in $candidates) {
            if (-not [string]::IsNullOrWhiteSpace($cand) -and (Test-Path (Join-Path $cand "clang-cl.exe"))) {
                $LlvmBin = $cand
                $clangCl = Join-Path $cand "clang-cl.exe"
                break
            }
        }
    }
}
if ([string]::IsNullOrWhiteSpace($clangCl) -or -not (Test-Path $clangCl)) {
    throw "clang-cl.exe not found; set MAGI_CLANG_CL, add LLVM bin to PATH, or pass -LlvmBin"
}

$wdkRoot    = Join-Path $Kits "microsoft.windows.wdk.arm64\c"
$sdkRoot    = Join-Path $Kits "microsoft.windows.sdk.cpp\c"
$linkerInfo = Get-MagiKernelLinker -LlvmBin $LlvmBin
$linkerExe  = $linkerInfo.Path

$objDir = Join-Path $OutDir "obj"
$pkgDir = Join-Path $OutDir "package"
if (Test-Path $objDir) { Remove-Item -Recurse -Force $objDir }
New-Item -ItemType Directory -Force -Path $objDir, $pkgDir | Out-Null

$ccFlags = @(
    "--target=aarch64-pc-windows-msvc",
    "/nologo", "/c", "/O2", "/W4", "/WX", "/GS", "/kernel", "/TC",
    "-Wno-invalid-token-paste",
    "/D_ARM64_=1", "/DARM64=1", "/D_WIN64=1",
    "/DKMDF_VERSION_MAJOR=1", "/DKMDF_VERSION_MINOR=33",
    "/DNET_VERSION_MAJOR=2", "/DNET_VERSION_MINOR=5",
    "/DWIFI_VERSION_MAJOR=1", "/DWIFI_VERSION_MINOR=2",
    "/DNTDDI_VERSION=0x0A000010", "/D_WIN32_WINNT=0x0A00",
    "/imsvc", "$wdkRoot\Include\wdf\kmdf\1.33",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km\netcx\kmdf\adapter\2.5",
    "/imsvc", "$sdkRoot\Include\$KitVersion\shared\netcx\shared\1.0",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km\wificx\1.2",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km\crt",
    "/imsvc", "$wdkRoot\Include\$KitVersion\shared",
    "/imsvc", "$sdkRoot\Include\$KitVersion\shared",
    "/I$PSScriptRoot"
)

$sources = @("magiwifi.c", "magiwifi_proto.c")
$objs = @()
Write-Host "==> Compiling magiwifi.sys (ARM64 WiFiCx 1.2 + NetAdapterCx 2.5 SWT6621S SDIO Wi-Fi)"
foreach ($src in $sources) {
    $objPath = Join-Path $objDir ([IO.Path]::ChangeExtension($src, ".obj"))
    & $clangCl @ccFlags "/Fo$objPath" (Join-Path $PSScriptRoot $src)
    if ($LASTEXITCODE -ne 0) { throw "Compile failed: $src" }
    $objs += $objPath
}

$sysOut     = Join-Path $pkgDir "magiwifi.sys"
$libDir     = "$wdkRoot\Lib\$KitVersion\km\arm64"
$kmdfLib    = "$wdkRoot\Lib\wdf\kmdf\ARM64\1.33"
$netcxLib   = "$wdkRoot\Lib\$KitVersion\km\arm64\netcx\kmdf\adapter\2.5"
$wificxLib  = "$wdkRoot\Lib\$KitVersion\km\arm64\wificx\1.2"

Write-Host "==> Linking $sysOut ($linkerExe)"
$linkArgs = @(
    "/NOLOGO", "/MACHINE:ARM64", "/DRIVER", "/SUBSYSTEM:NATIVE,10.00", "/ENTRY:FxDriverEntry",
    "/NODEFAULTLIB", "/RELEASE", "/OPT:REF", "/OPT:ICF", "/NXCOMPAT", "/DYNAMICBASE", "/HIGHENTROPYVA", "/INTEGRITYCHECK", "/Brepro",
    "/ALIGN:0x1000",
    "/LIBPATH:$libDir", "/LIBPATH:$kmdfLib", "/LIBPATH:$netcxLib", "/LIBPATH:$wificxLib",
    "/OUT:$sysOut"
)
if ($linkerInfo.IsMsvc) { $linkArgs += "/BASE:0x1C0000000" }
$linkArgs += $objs
$linkArgs += @(
    "wificxstub.lib",
    "netadaptercxstub.lib",
    "WdfDriverEntry.lib",
    "WdfLdr.lib",
    "ntoskrnl.lib",
    "hal.lib",
    "bufferoverflowfastfailk.lib",
    "libcntpr.lib"
)
& $linkerExe @linkArgs
if ($LASTEXITCODE -ne 0) { throw "Link failed: magiwifi.sys" }

Copy-Item (Join-Path $PSScriptRoot "magiwifi.inf") (Join-Path $pkgDir "magiwifi.inf") -Force
$hash = (Get-FileHash -Algorithm SHA256 -Path $sysOut).Hash
Write-Host "OK: $sysOut (SHA256=$hash)"
