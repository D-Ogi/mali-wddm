# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Stage and Authenticode test-sign the complete Magi ARM64 driver & dual-boot bundle
# into $WorkspaceRoot\build\win11-bundle (outside git) for offline Windows 11 24H2 deployment.

[CmdletBinding()]
param(
    [string]$OutDir = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
. (Join-Path $RepoRoot "tools\common\magi_root.ps1")
$WorkspaceRoot = Get-MagiWorkspaceRoot -RepoRoot $RepoRoot

if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $WorkspaceRoot "build\win11-bundle"
}
$BuildRoot  = Join-Path $WorkspaceRoot "build"
$ScratchDir = Join-Path $WorkspaceRoot "scratch"
New-Item -ItemType Directory -Force -Path $OutDir, $ScratchDir | Out-Null

# Locate signtool.exe and Inf2Cat.exe from NuGet SDK/WDK or installed Windows Kits
$signTool = Get-ChildItem -Path (Join-Path $WorkspaceRoot "toolchain"), "P:\BC-250\toolchain", "C:\Program Files (x86)\Windows Kits" `
    -Filter "signtool.exe" -Recurse -ErrorAction SilentlyContinue |
    Where-Object { $_.FullName -match "\\x64\\signtool\.exe$" } |
    Select-Object -First 1 -ExpandProperty FullName

$inf2Cat = Get-ChildItem -Path (Join-Path $WorkspaceRoot "toolchain"), "P:\BC-250\toolchain", "C:\Program Files (x86)\Windows Kits" `
    -Filter "Inf2Cat.exe" -Recurse -ErrorAction SilentlyContinue |
    Select-Object -First 1 -ExpandProperty FullName

if (-not $signTool) {
    throw "signtool.exe (x64) not found in toolchain or Windows Kits"
}
if (-not $inf2Cat) {
    throw "Inf2Cat.exe not found in toolchain or Windows Kits"
}
Write-Host "==> Using signtool: $signTool"
Write-Host "==> Using Inf2Cat:  $inf2Cat"

# Create or reuse local test-signing code-signing certificate in P:\Magi\scratch (NEVER tracked in git!)
$pfxPath = Join-Path $ScratchDir "MagiTestSign.pfx"
$cerPath = Join-Path $ScratchDir "MagiTestSign.cer"
$pfxPass = ConvertTo-SecureString -String "MagiLocalTestSignOnly" -Force -AsPlainText

if (-not (Test-Path $pfxPath) -or -not (Test-Path $cerPath)) {
    Write-Host "==> Creating local ARM64 test-signing certificate in $ScratchDir"
    $cert = New-SelfSignedCertificate `
        -Type CodeSigningCert `
        -Subject "CN=Magi ARM64 Local Test Signing" `
        -KeyAlgorithm RSA `
        -KeyLength 2048 `
        -HashAlgorithm SHA256 `
        -NotBefore (Get-Date "2000-01-01") `
        -NotAfter (Get-Date "2040-01-01") `
        -CertStoreLocation "Cert:\CurrentUser\My"
    Export-PfxCertificate -Cert $cert -FilePath $pfxPath -Password $pfxPass | Out-Null
    Export-Certificate -Cert $cert -FilePath $cerPath | Out-Null
    Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -ErrorAction SilentlyContinue
}

# Stage clean driver directories
$drvOut = Join-Path $OutDir "drivers"
$sys32  = Join-Path $OutDir "system32"
$panth  = Join-Path $OutDir "panther"
if (Test-Path $OutDir) { Remove-Item -Recurse -Force $OutDir }
New-Item -ItemType Directory -Force -Path `
    "$drvOut\rk3562emmc", "$drvOut\magikmd", "$drvOut\magitouch", `
    "$drvOut\magisdio", "$drvOut\magiwifi", "$drvOut\magibt", "$drvOut\magiusbrole", "$drvOut\magiusbfn", $sys32, $panth | Out-Null

# 1. Boot-start eMMC storage driver
Copy-Item "$BuildRoot\storage-arm64\package\*" "$drvOut\rk3562emmc\" -Force

# 2. Full WDDM GPU driver + UMD + Vulkan ICDs (Magi stub + Mesa PanVK Bifrost v7)
Copy-Item "$BuildRoot\kmd-arm64-release\package\*" "$drvOut\magikmd\" -Force
Copy-Item "$BuildRoot\umd-arm64\magiumd.dll" "$drvOut\magikmd\" -Force
Copy-Item "$BuildRoot\umd-arm64\magiumd.dll" "$sys32\" -Force
Copy-Item "$BuildRoot\icd-arm64\magi_vk_icd.dll" "$sys32\" -Force
Copy-Item "$BuildRoot\icd-arm64\magi_vk_icd.json" "$sys32\" -Force

$panvkDll = Join-Path $BuildRoot "panvk-arm64\src\panfrost\vulkan\vulkan_panfrost.dll"
if (Test-Path $panvkDll) {
    Copy-Item $panvkDll "$sys32\vulkan_panfrost.dll" -Force
    $panvkIcdJson = @'
{
    "file_format_version": "1.0.1",
    "ICD": {
        "library_path": "C:\\Windows\\System32\\vulkan_panfrost.dll",
        "api_version": "1.3.363",
        "library_arch": "64"
    }
}
'@
    [System.IO.File]::WriteAllText("$sys32\panfrost_icd.aarch64.json", $panvkIcdJson, (New-Object System.Text.UTF8Encoding($false)))
}
$panvkSmoke = Join-Path $BuildRoot "panvk-arm64\magi_vk_smoke.exe"
if (Test-Path $panvkSmoke) {
    Copy-Item $panvkSmoke "$sys32\magi_vk_smoke.exe" -Force
}

# 3. Touch, Shared SDIO Bus, Wi-Fi, Bluetooth, USB Role-Switch drivers
Copy-Item "$BuildRoot\touch-arm64\package\*"   "$drvOut\magitouch\" -Force
Copy-Item "$BuildRoot\sdio-arm64\package\*"    "$drvOut\magisdio\" -Force
Copy-Item "$BuildRoot\wifi-arm64\package\*"    "$drvOut\magiwifi\" -Force
Copy-Item "$BuildRoot\bt-arm64\package\*"      "$drvOut\magibt\" -Force
Copy-Item "$BuildRoot\usbrole-arm64\package\*"    "$drvOut\magiusbrole\" -Force
Copy-Item "$BuildRoot\usbrole-arm64\package-fn\*" "$drvOut\magiusbfn\" -Force

# 4. Dual-boot switcher, GPU diagnostics CLI, test-signing cert, offline Unattend.xml, and local vendor firmware blobs
Copy-Item "$BuildRoot\dualboot-arm64\MagiBootSwitch.exe" "$sys32\" -Force
if (Test-Path "$BuildRoot\gpu-diag-arm64\magi_gpu_diag.exe") {
    Copy-Item "$BuildRoot\gpu-diag-arm64\magi_gpu_diag.exe" "$sys32\" -Force
}
if (Test-Path "$BuildRoot\usb-bridge-arm64\magi_usb_bridge.exe") {
    Copy-Item "$BuildRoot\usb-bridge-arm64\magi_usb_bridge.exe" "$sys32\" -Force
}
$usbReg = Join-Path $RepoRoot "tools\usb-bridge\magi_usbfn.reg"
if (Test-Path $usbReg) {
    Copy-Item $usbReg "$sys32\magi_usbfn.reg" -Force
}
Copy-Item $cerPath "$sys32\MagiTestSign.cer" -Force
Copy-Item (Join-Path $PSScriptRoot "Unattend.xml") "$panth\Unattend.xml" -Force

$liveFwDir = Join-Path $WorkspaceRoot "images\u10-vendor-dump\live-fw"
if (Test-Path $liveFwDir) {
    $fwOut = Join-Path $OutDir "MagiFw"
    New-Item -ItemType Directory -Force -Path $fwOut | Out-Null
    Copy-Item "$liveFwDir\*" "$fwOut\" -Force
}

# 1. Authenticode SHA-256 embedded-sign all staged .sys, .dll, and .exe binaries FIRST
# (WDK rule: sign payload binaries before Inf2Cat so catalog hashes cover final signed images).
$binTargets = Get-ChildItem -Path $OutDir -Recurse -Include "*.sys","*.dll","*.exe"
Write-Host "==> Authenticode SHA-256 embedded-signing $($binTargets.Count) ARM64 binaries..."
foreach ($f in $binTargets) {
    & $signTool sign /fd SHA256 /f $pfxPath /p "MagiLocalTestSignOnly" /ph $f.FullName | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "signtool failed on $($f.FullName)" }
}

# 2. Generate .cat catalogs via WDK Inf2Cat.exe over the embedded-signed driver packages
foreach ($pkg in @("rk3562emmc", "magikmd", "magitouch", "magisdio", "magiwifi", "magibt", "magiusbrole", "magiusbfn")) {
    $pkgPath = Join-Path $drvOut $pkg
    Write-Host "==> Running Inf2Cat on $pkg..."
    $osArg = "/os:10_VB_ARM64,10_GE_ARM64"
    & $inf2Cat "/driver:$pkgPath" $osArg "/uselocaltime"
    if ($LASTEXITCODE -ne 0) {
        Write-Host "    Inf2Cat rejected 10_GE_ARM64; retrying with /os:10_VB_ARM64..."
        & $inf2Cat "/driver:$pkgPath" "/os:10_VB_ARM64" "/uselocaltime"
        if ($LASTEXITCODE -ne 0) { throw "Inf2Cat failed on $pkg" }
    }
}

# 3. Authenticode SHA-256 sign all generated .cat catalogs LAST
$catTargets = Get-ChildItem -Path $OutDir -Recurse -Include "*.cat"
Write-Host "==> Authenticode SHA-256 signing $($catTargets.Count) catalog files..."
foreach ($f in $catTargets) {
    & $signTool sign /fd SHA256 /f $pfxPath /p "MagiLocalTestSignOnly" $f.FullName | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "signtool failed on $($f.FullName)" }
}

Write-Host "OK: Staged & test-signed complete Magi Windows 11 ARM64 bundle in $OutDir"
Get-ChildItem -Path $OutDir -Recurse -File | ForEach-Object {
    $rel = $_.FullName.Substring($OutDir.Length + 1)
    Write-Host ("  {0,-42} {1,8} B" -f $rel, $_.Length)
}
