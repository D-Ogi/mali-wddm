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
if ([string]::IsNullOrWhiteSpace($OutDir)) { $OutDir = Join-Path $WorkspaceRoot "build\umd-arm64" }

$wdkRoot = Join-Path $Kits "microsoft.windows.wdk.arm64\c"
$sdkRoot = Join-Path $Kits "microsoft.windows.sdk.cpp\c"
$sdkArm  = Join-Path $Kits "microsoft.windows.sdk.cpp.arm64\c"
$clangCl = Join-Path $LlvmBin "clang-cl.exe"
$lldLink = Join-Path $LlvmBin "lld-link.exe"

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$objPath = Join-Path $OutDir "magiumd.obj"
$dllOut  = Join-Path $OutDir "magiumd.dll"

$ccFlags = @(
    "--target=aarch64-pc-windows-msvc",
    "/nologo", "/c", "/O2", "/W4", "/WX", "/GS-", "/TC", "-fno-builtin",
    "/D_ARM64_=1", "/DARM64=1", "/D_WIN64=1",
    "/DNTDDI_VERSION=0x0A00000C", "/D_WIN32_WINNT=0x0A00",
    "/imsvc", "$sdkRoot\Include\$KitVersion\um",
    "/imsvc", "$sdkRoot\Include\$KitVersion\shared",
    "/imsvc", "$sdkRoot\Include\$KitVersion\ucrt",
    "/imsvc", "$wdkRoot\Include\$KitVersion\um",
    "/imsvc", "$wdkRoot\Include\$KitVersion\shared",
    "/I$(Join-Path $RepoRoot 'driver\contract')"
)

Write-Host "==> Compiling magiumd.dll (ARM64 WDDM UMD)"
& $clangCl @ccFlags "/Fo$objPath" (Join-Path $PSScriptRoot "magiumd.c")
if ($LASTEXITCODE -ne 0) { throw "Compile failed: magiumd.c" }

$umLib = "$sdkArm\Lib\$KitVersion\um\arm64"
if (-not (Test-Path $umLib)) { $umLib = "$sdkRoot\Lib\$KitVersion\um\arm64" }

Write-Host "==> Linking $dllOut"
& $lldLink `
    /NOLOGO /MACHINE:ARM64 /DLL /SUBSYSTEM:WINDOWS,10.00 /ENTRY:DllMain `
    /NODEFAULTLIB /OPT:REF /OPT:ICF /NXCOMPAT /DYNAMICBASE /Brepro `
    "/DEF:$(Join-Path $PSScriptRoot 'magiumd.def')" `
    "/LIBPATH:$umLib" "/OUT:$dllOut" $objPath kernel32.lib ntdll.lib
if ($LASTEXITCODE -ne 0) { throw "Link failed: magiumd.dll" }

$hash = (Get-FileHash -Algorithm SHA256 -Path $dllOut).Hash
Write-Host "OK: $dllOut (SHA256=$hash)"
