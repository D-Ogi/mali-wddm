# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
<#
.SYNOPSIS
    Downloads and extracts the official Microsoft WDK ARM64 and Windows SDK CPP
    NuGet packages for cross-compiling magikmd.sys on a Windows x64 workstation.
#>
[CmdletBinding()]
param(
    [string]$OutDir = "",
    [string]$Version = "10.0.26100.6584",
    [string]$LocalCacheDir = "P:\BC-250\toolchain\nuget"
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
if (-not $OutDir) {
    $OutDir = Join-Path $RepoRoot "toolchain\nuget"
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
Add-Type -AssemblyName System.IO.Compression.FileSystem

$Packages = @(
    "microsoft.windows.wdk.arm64",
    "microsoft.windows.sdk.cpp.arm64",
    "microsoft.windows.sdk.cpp"
)

foreach ($pkg in $Packages) {
    $dst = Join-Path $OutDir $pkg
    if (Test-Path (Join-Path $dst "c")) {
        Write-Host "  [ok] $pkg already extracted at $dst"
        continue
    }

    $cached = Join-Path $LocalCacheDir "$pkg.$Version.nupkg"
    $nupkg = Join-Path $OutDir "$pkg.$Version.nupkg"
    if ($LocalCacheDir -and (Test-Path $cached)) {
        Write-Host "  [cache] Reusing $cached"
        $nupkg = $cached
    } elseif (-not (Test-Path $nupkg)) {
        $url = "https://api.nuget.org/v3-flatcontainer/$pkg/$Version/$pkg.$Version.nupkg"
        Write-Host "  [download] $url"
        Invoke-WebRequest -Uri $url -OutFile $nupkg -UseBasicParsing
    }

    Write-Host "  [extract] $pkg -> $dst"
    New-Item -ItemType Directory -Force -Path $dst | Out-Null
    [System.IO.Compression.ZipFile]::ExtractToDirectory($nupkg, $dst, $true)
}

$displib = Join-Path $OutDir "microsoft.windows.wdk.arm64\c\Lib\10.0.26100.0\km\arm64\displib.lib"
$ntoskrnl = Join-Path $OutDir "microsoft.windows.wdk.arm64\c\Lib\10.0.26100.0\km\arm64\ntoskrnl.lib"
if (-not (Test-Path $displib) -or -not (Test-Path $ntoskrnl)) {
    throw "WDK ARM64 verification failed: missing displib.lib or ntoskrnl.lib under $OutDir"
}

Write-Host "OK: ARM64 WDK $Version ready in $OutDir"
