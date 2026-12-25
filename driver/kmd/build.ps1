# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [ValidateSet("release", "lab")]
    [string]$Flavour    = "release",
    [string]$Kits       = "",
    [string]$KitVersion = "10.0.26100.0",
    [string]$LlvmBin    = "P:\BC-250\toolchain\llvm-23.1.4-win64\bin",
    [string]$OutDir     = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
. (Join-Path $RepoRoot "tools\common\magi_root.ps1")
$WorkspaceRoot = Get-MagiWorkspaceRoot -RepoRoot $RepoRoot

if ([string]::IsNullOrWhiteSpace($Kits)) {
    $Kits = Join-Path $WorkspaceRoot "toolchain\nuget"
}
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $WorkspaceRoot "build\kmd-arm64-$Flavour"
}

$wdkRoot    = Join-Path $Kits "microsoft.windows.wdk.arm64\c"
$sdkRoot    = Join-Path $Kits "microsoft.windows.sdk.cpp\c"
$clangCl    = Join-Path $LlvmBin "clang-cl.exe"
$linkerInfo = Get-MagiKernelLinker -LlvmBin $LlvmBin
$linkerExe  = $linkerInfo.Path
$verifyPe   = Join-Path $RepoRoot "tools\quality\verify_kmd_pe.py"

foreach ($req in @($clangCl, $linkerExe, "$wdkRoot\Include\$KitVersion\km\dispmprt.h", "$wdkRoot\Lib\$KitVersion\km\arm64\displib.lib")) {
    if (-not (Test-Path $req)) {
        throw "Required ARM64 WDK/LLVM build component missing: $req (run tools/toolchain/setup_arm64_wdk.ps1)"
    }
}

$objDir = Join-Path $OutDir "obj"
$pkgDir = Join-Path $OutDir "package"
if (Test-Path $objDir) { Remove-Item -Recurse -Force $objDir }
New-Item -ItemType Directory -Force -Path $objDir, $pkgDir | Out-Null

# Keep generated register header fresh before compiling.
& python (Join-Path $RepoRoot "tools\regcalc\regcalc.py") emit-header --check
if ($LASTEXITCODE -ne 0) { throw "driver/kmd/mali_regs.generated.h is stale" }

$sources = @(
    "entry.c",
    "adapter_owner.c",
    "..\common\board\board_identity.c",
    "display_gop.c",
    "mali_mmio.c",
    "mali_power.c",
    "mali_scmi_proto.c",
    "mali_mmu.c",
    "mali_jm.c",
    "vop_display.c",
    "wddm_full.c",
    "mali_gpu_id.c",
    "mali_profile.c",
    "mali_lpae.c",
    "..\mali-import\mali_bifrost_jc.c"
)

$ccFlags = @(
    "--target=aarch64-pc-windows-msvc",
    "/nologo",
    "/c",
    "/O2",
    "/W4",
    "/WX",
    "/GS",
    "/kernel",
    "/TC",
    "-Wno-invalid-token-paste",
    "/D_ARM64_=1",
    "/DARM64=1",
    "/D_WIN64=1",
    "/DNTDDI_VERSION=0x0A00000C",
    "/D_WIN32_WINNT=0x0A00",
    "/DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM2_1",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km",
    "/imsvc", "$wdkRoot\Include\$KitVersion\km\crt",
    "/imsvc", "$wdkRoot\Include\$KitVersion\shared",
    "/imsvc", "$sdkRoot\Include\$KitVersion\shared",
    "/imsvc", "$sdkRoot\Include\$KitVersion\um",
    "/I$PSScriptRoot",
    "/I$(Join-Path $RepoRoot 'driver\contract')"
)

if ($Flavour -eq "lab") {
    $ccFlags += "/DMAGI_WDDM_LAB_FLAVOUR=1"
}

Write-Host "==> Compiling magikmd.sys (ARM64, flavour=$Flavour, WDK=$KitVersion)"
$objs = @()
foreach ($src in $sources) {
    $srcPath = Join-Path $PSScriptRoot $src
    $objPath = Join-Path $objDir (([IO.Path]::GetFileNameWithoutExtension($src)) + ".obj")
    & $clangCl @ccFlags "/Fo$objPath" $srcPath
    if ($LASTEXITCODE -ne 0) { throw "Compile failed: $src" }
    $objs += $objPath
}

$sysOut = Join-Path $pkgDir "magikmd.sys"
$libDir = "$wdkRoot\Lib\$KitVersion\km\arm64"

Write-Host "==> Linking $sysOut ($linkerExe)"
$linkArgs = @(
    "/NOLOGO", "/MACHINE:ARM64", "/DRIVER", "/SUBSYSTEM:NATIVE,10.00", "/ENTRY:GsDriverEntry",
    "/NODEFAULTLIB", "/RELEASE", "/OPT:REF", "/OPT:ICF", "/NXCOMPAT", "/DYNAMICBASE", "/INTEGRITYCHECK", "/Brepro",
    "/LIBPATH:$libDir", "/OUT:$sysOut"
)
if ($linkerInfo.IsMsvc) { $linkArgs += "/BASE:0x1C0000000" } else { $linkArgs += "/ALIGN:0x1000" }
$linkArgs += $objs
$linkArgs += @("displib.lib", "ntoskrnl.lib", "hal.lib", "bufferoverflowfastfailk.lib", "libcntpr.lib", "ntstrsafe.lib")
& $linkerExe @linkArgs
if ($LASTEXITCODE -ne 0) { throw "Link failed for $sysOut" }

Copy-Item (Join-Path $PSScriptRoot "magikmd.inf") (Join-Path $pkgDir "magikmd.inf") -Force

Write-Host "==> Verifying ARM64 PE / HVCI / flavour gate"
& python $verifyPe --sys $sysOut --flavour $Flavour
if ($LASTEXITCODE -ne 0) { throw "PE/flavour verification failed for $sysOut" }

$hash = (Get-FileHash -Algorithm SHA256 -Path $sysOut).Hash
Write-Host "OK: $sysOut (SHA256=$hash)"
