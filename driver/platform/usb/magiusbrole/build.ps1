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
if ([string]::IsNullOrWhiteSpace($OutDir)) { $OutDir = Join-Path $WorkspaceRoot "build\usbrole-arm64" }

$wdkRoot    = Join-Path $Kits "microsoft.windows.wdk.arm64\c"
$sdkRoot    = Join-Path $Kits "microsoft.windows.sdk.cpp\c"
$clangCl    = Join-Path $LlvmBin "clang-cl.exe"
$linkerInfo = Get-MagiKernelLinker -LlvmBin $LlvmBin
$linkerExe  = $linkerInfo.Path

$objDir   = Join-Path $OutDir "obj"
$pkgDir   = Join-Path $OutDir "package"
$fnPkgDir = Join-Path $OutDir "package-fn"
foreach ($d in @($objDir, $pkgDir, $fnPkgDir)) {
    if (Test-Path $d) { Remove-Item -Recurse -Force $d }
}
New-Item -ItemType Directory -Force -Path $objDir, $pkgDir, $fnPkgDir | Out-Null

$ccFlags = @(
    "--target=aarch64-pc-windows-msvc",
    "/nologo", "/c", "/O2", "/W4", "/WX", "/GS", "/kernel", "/TC",
    "-Wno-invalid-token-paste",
    "/D_ARM64_=1", "/DARM64=1", "/D_WIN64=1",
    "/DKMDF_VERSION_MAJOR=1", "/DKMDF_VERSION_MINOR=33",
    "/DNTDDI_VERSION=0x0A00000C", "/D_WIN32_WINNT=0x0A00",
    "/imsvc", "$wdkRoot\Include\wdf\kmdf\1.33",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km\urs\1.0",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km\crt",
    "/imsvc", "$wdkRoot\Include\$KitVersion\shared",
    "/imsvc", "$sdkRoot\Include\$KitVersion\shared",
    "/imsvc", "$sdkRoot\Include\$KitVersion\um",
    "/I$PSScriptRoot"
)

$sources = @("magiusbrole.c", "magiusbrole_logic.c")
$objs = @()
Write-Host "==> Compiling magiusbrole.sys (ARM64 KMDF 1.33 + UrsCx 1.0 USB Role-Switch)"
foreach ($src in $sources) {
    $objPath = Join-Path $objDir ([IO.Path]::ChangeExtension($src, ".obj"))
    & $clangCl @ccFlags "/Fo$objPath" (Join-Path $PSScriptRoot $src)
    if ($LASTEXITCODE -ne 0) { throw "Compile failed: $src" }
    $objs += $objPath
}

$sysOut  = Join-Path $pkgDir "magiusbrole.sys"
$libDir  = "$wdkRoot\Lib\$KitVersion\km\arm64"
$ursLib  = "$wdkRoot\Lib\$KitVersion\km\ARM64\urs\1.0"
$kmdfLib = "$wdkRoot\Lib\wdf\kmdf\ARM64\1.33"

Write-Host "==> Linking $sysOut ($linkerExe)"
$linkArgs = @(
    "/NOLOGO", "/MACHINE:ARM64", "/DRIVER", "/SUBSYSTEM:NATIVE,10.00", "/ENTRY:FxDriverEntry",
    "/NODEFAULTLIB", "/RELEASE", "/OPT:REF", "/OPT:ICF",
    "/HIGHENTROPYVA", "/DYNAMICBASE", "/NXCOMPAT", "/INTEGRITYCHECK", "/Brepro",
    "/LIBPATH:$libDir", "/LIBPATH:$ursLib", "/LIBPATH:$kmdfLib", "/OUT:$sysOut"
)
if ($linkerInfo.IsMsvc) { $linkArgs += "/BASE:0x1C0000000" } else { $linkArgs += "/ALIGN:0x1000" }
$linkArgs += $objs
$linkArgs += @("WdfDriverEntry.lib", "WdfLdr.lib", "UrsCxStub.lib", "ntoskrnl.lib", "hal.lib", "bufferoverflowfastfailk.lib", "libcntpr.lib")
& $linkerExe @linkArgs
if ($LASTEXITCODE -ne 0) { throw "Link failed: magiusbrole.sys" }

Copy-Item (Join-Path $PSScriptRoot "magiusbrole.inf") (Join-Path $pkgDir "magiusbrole.inf") -Force
Copy-Item (Join-Path $PSScriptRoot "magiusbfn.inf") (Join-Path $fnPkgDir "magiusbfn.inf") -Force
$hash = (Get-FileHash -Algorithm SHA256 -Path $sysOut).Hash
Write-Host "OK: $sysOut (SHA256=$hash)"
