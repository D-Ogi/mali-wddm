# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$Kits       = "",
    [string]$KitVersion = "10.0.26100.0",
    [string]$LlvmBin    = "P:\BC-250\toolchain\llvm-23.1.4-win64\bin",
    [string]$OutDir     = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..\..")).Path
. (Join-Path $RepoRoot "tools\common\magi_root.ps1")
$WorkspaceRoot = Get-MagiWorkspaceRoot -RepoRoot $RepoRoot
if ([string]::IsNullOrWhiteSpace($Kits))   { $Kits   = Join-Path $WorkspaceRoot "toolchain\nuget" }
if ([string]::IsNullOrWhiteSpace($OutDir)) { $OutDir = Join-Path $WorkspaceRoot "build\touch-arm64" }

$wdkRoot    = Join-Path $Kits "microsoft.windows.wdk.arm64\c"
$sdkRoot    = Join-Path $Kits "microsoft.windows.sdk.cpp\c"
$clangCl    = Join-Path $LlvmBin "clang-cl.exe"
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
    "/DNTDDI_VERSION=0x0A00000C", "/D_WIN32_WINNT=0x0A00",
    "/imsvc", "$wdkRoot\Include\wdf\kmdf\1.33",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km\crt",
    "/imsvc", "$wdkRoot\Include\$KitVersion\shared",
    "/imsvc", "$sdkRoot\Include\$KitVersion\shared",
    "/imsvc", "$sdkRoot\Include\$KitVersion\um",
    "/I$PSScriptRoot"
)

$sources = @("magitouch.c", "magitouch_hid.c")
$objs = @()
Write-Host "==> Compiling magitouch.sys (ARM64 KMDF 1.33 + VHF Multi-Touch)"
foreach ($src in $sources) {
    $objPath = Join-Path $objDir ([IO.Path]::ChangeExtension($src, ".obj"))
    & $clangCl @ccFlags "/Fo$objPath" (Join-Path $PSScriptRoot $src)
    if ($LASTEXITCODE -ne 0) { throw "Compile failed: $src" }
    $objs += $objPath
}

$sysOut  = Join-Path $pkgDir "magitouch.sys"
$libDir  = "$wdkRoot\Lib\$KitVersion\km\arm64"
$kmdfLib = "$wdkRoot\Lib\wdf\kmdf\ARM64\1.33"

Write-Host "==> Linking $sysOut ($linkerExe)"
$linkArgs = @(
    "/NOLOGO", "/MACHINE:ARM64", "/DRIVER", "/SUBSYSTEM:NATIVE,10.00", "/ENTRY:FxDriverEntry",
    "/NODEFAULTLIB", "/RELEASE", "/OPT:REF", "/OPT:ICF", "/NXCOMPAT", "/DYNAMICBASE", "/HIGHENTROPYVA", "/INTEGRITYCHECK", "/Brepro",
    "/LIBPATH:$libDir", "/LIBPATH:$kmdfLib", "/OUT:$sysOut"
)
if ($linkerInfo.IsMsvc) { $linkArgs += "/BASE:0x1C0000000" } else { $linkArgs += "/ALIGN:0x1000" }
$linkArgs += $objs
$linkArgs += @("WdfDriverEntry.lib", "WdfLdr.lib", "vhfkm.lib", "ntoskrnl.lib", "hal.lib", "bufferoverflowfastfailk.lib", "libcntpr.lib")
& $linkerExe @linkArgs
if ($LASTEXITCODE -ne 0) { throw "Link failed: magitouch.sys" }

Copy-Item (Join-Path $PSScriptRoot "magitouch.inf") (Join-Path $pkgDir "magitouch.inf") -Force
$hash = (Get-FileHash -Algorithm SHA256 -Path $sysOut).Hash
Write-Host "OK: $sysOut (SHA256=$hash)"
