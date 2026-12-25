# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [switch]$WithQemu,
    [string]$LlvmBin = "P:\BC-250\toolchain\llvm-23.1.4-win64\bin"
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
. (Join-Path $RepoRoot "tools\common\magi_root.ps1")
$WorkspaceRoot = Get-MagiWorkspaceRoot -RepoRoot $RepoRoot
$BuildDir = Join-Path $WorkspaceRoot "build\host-tests"
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

Write-Host "==> 1. Python unit tests (regcalc, facts, acpi, boot-kit, win11-deploy)"
foreach ($dir in @("tools\regcalc", "tools\facts", "tools\acpi", "tools\boot-kit", "tools\win11-deploy", "tools\quality")) {
    & python -m unittest discover -s (Join-Path $RepoRoot $dir)
    if ($LASTEXITCODE -ne 0) { throw "Python unit tests failed in $dir" }
}

Write-Host "==> 2. Generated header and facts freshness gates"
& python (Join-Path $RepoRoot "tools\regcalc\regcalc.py") emit-header --check
if ($LASTEXITCODE -ne 0) { throw "mali_regs.generated.h is stale" }
& python (Join-Path $RepoRoot "tools\facts\gen_facts.py") --check
if ($LASTEXITCODE -ne 0) { throw "facts pages are stale" }

Write-Host "==> 3. ACPI 6.5 table generation and ACPICA iasl round-trip verification"
& python (Join-Path $RepoRoot "tools\acpi\build_acpi_tables.py") `
    --board (Join-Path $RepoRoot "firmware\rk3562-edk2\AcpiTables\board_rk3562.json") `
    --out (Join-Path $WorkspaceRoot "build\acpi-rk3562") `
    --verify
if ($LASTEXITCODE -ne 0) { throw "RK3562 ACPI verification failed" }

& python (Join-Path $RepoRoot "tools\acpi\build_acpi_tables.py") `
    --board (Join-Path $RepoRoot "firmware\rk3562-edk2\AcpiTables\board_rk3566_template.json") `
    --out (Join-Path $WorkspaceRoot "build\acpi-rk3566") `
    --verify
if ($LASTEXITCODE -ne 0) { throw "RK3566 template ACPI verification failed" }

& python (Join-Path $RepoRoot "tools\acpi\build_acpi_tables.py") `
    --board (Join-Path $RepoRoot "firmware\rk3562-edk2\AcpiTables\board_allwinner_a53_g31_template.json") `
    --out (Join-Path $WorkspaceRoot "build\acpi-allwinner-a53") `
    --verify
if ($LASTEXITCODE -ne 0) { throw "Allwinner A53 G31 template ACPI verification failed" }

Write-Host "==> 4. Pure-C11 host unit tests (driver/kmd, driver/contract, magi-stage)"
$gcc = Get-Command gcc -ErrorAction SilentlyContinue
if (-not $gcc) { throw "No host C compiler (gcc) found in PATH" }

$tests = @(
    @{
        Name = "mali_gpu_id_test"
        Src  = @(
            "driver\kmd\mali_gpu_id.c",
            "driver\kmd\mali_profile.c",
            "driver\kmd\test\mali_gpu_id_test.c"
        )
    },
    @{
        Name = "mali_lpae_test"
        Src  = @(
            "driver\kmd\mali_lpae.c",
            "driver\kmd\test\mali_lpae_test.c"
        )
    },
    @{
        Name = "magi_contract_test"
        Src  = @(
            "driver\contract\test\magi_contract_test.c"
        )
    },
    @{
        Name = "acpi_check_test"
        Src  = @(
            "tools\efi\magi-stage\src\acpi_check.c",
            "tools\efi\magi-stage\test\acpi_check_test.c"
        )
    },
    @{
        Name = "board_identity_test"
        Src  = @(
            "driver\common\board\board_identity.c",
            "driver\common\board\test\board_identity_test.c"
        )
    },
    @{
        Name = "adapter_owner_test"
        Src  = @(
            "driver\kmd\adapter_owner.c",
            "driver\kmd\test\adapter_owner_test.c"
        )
    },
    @{
        Name = "mali_scmi_test"
        Src  = @(
            "driver\kmd\mali_scmi_proto.c",
            "driver\kmd\test\mali_scmi_test.c"
        )
    },
    @{
        Name = "mali_bifrost_jc_test"
        Src  = @(
            "driver\mali-import\mali_bifrost_jc.c",
            "driver\mali-import\test\mali_bifrost_jc_test.c"
        )
    },
    @{
        Name = "pan_kmod_wddm2_test"
        Src  = @(
            "driver\icd\pan_kmod_wddm2.c",
            "driver\icd\test\pan_kmod_wddm2_test.c"
        )
    },
    @{
        Name = "rk3562emmc_test"
        Src  = @(
            "driver\platform\storage\rk3562emmc\rk3562emmc_scsi.c",
            "driver\platform\storage\rk3562emmc\test\rk3562emmc_test.c"
        )
    },
    @{
        Name = "magitouch_test"
        Src  = @(
            "driver\platform\input\magitouch\magitouch_hid.c",
            "driver\platform\input\magitouch\test\magitouch_test.c"
        )
    },
    @{
        Name = "magibt_test"
        Src  = @(
            "driver\platform\bt\magibt\magibt_hci.c",
            "driver\platform\bt\magibt\test\magibt_test.c"
        )
    },
    @{
        Name = "magisdio_test"
        Src  = @(
            "driver\platform\bus\magisdio\magisdio_proto.c",
            "driver\platform\bus\magisdio\test\magisdio_test.c"
        )
    },
    @{
        Name = "magiwifi_test"
        Src  = @(
            "driver\platform\net\magiwifi\magiwifi_proto.c",
            "driver\platform\net\magiwifi\test\magiwifi_test.c"
        )
    },
    @{
        Name = "magiusbrole_test"
        Src  = @(
            "driver\platform\usb\magiusbrole\magiusbrole_logic.c",
            "driver\platform\usb\magiusbrole\test\magiusbrole_test.c"
        )
    },
    @{
        Name = "android_bcb_test"
        Src  = @(
            "driver\platform\dualboot\android_bcb.c",
            "driver\platform\dualboot\test\android_bcb_test.c"
        )
    }
)

foreach ($t in $tests) {
    $outExe = Join-Path $BuildDir "$($t.Name).exe"
    [string[]]$srcPaths = @($t.Src | ForEach-Object { Join-Path $RepoRoot $_ })
    & $gcc.Source -std=c11 -Wall -Wextra -Werror -pedantic @srcPaths -o $outExe
    if ($LASTEXITCODE -ne 0) { throw "Compilation failed for $($t.Name)" }
    & $outExe
    if ($LASTEXITCODE -ne 0) { throw "Test failed: $($t.Name)" }
}

$clangCl = Join-Path $LlvmBin "clang-cl.exe"
$wdkHdr  = Join-Path $WorkspaceRoot "toolchain\nuget\microsoft.windows.wdk.arm64\c\Include\10.0.26100.0\km\dispmprt.h"

if (Test-Path $clangCl) {
    Write-Host "==> 5. ARM64 UEFI stage cross-build (magi-stage.efi)"
    & pwsh -NoProfile -File (Join-Path $RepoRoot "tools\efi\magi-stage\build.ps1") -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "magi-stage.efi cross-build failed" }
} else {
    Write-Host "==> 5. Skipping magi-stage.efi cross-build (LLVM not found at $LlvmBin)"
}

if ((Test-Path $clangCl) -and (Test-Path $wdkHdr)) {
    Write-Host "==> 6. ARM64 WDDM/Platform Driver & Tool cross-builds + PE/HVCI/flavour gate"
    & pwsh -NoProfile -File (Join-Path $RepoRoot "driver\kmd\build.ps1") -Flavour release -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "magikmd.sys release build failed" }
    & pwsh -NoProfile -File (Join-Path $RepoRoot "driver\kmd\build.ps1") -Flavour lab -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "magikmd.sys lab build failed" }
    & pwsh -NoProfile -File (Join-Path $RepoRoot "driver\umd\build.ps1") -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "magiumd.dll build failed" }
    & pwsh -NoProfile -File (Join-Path $RepoRoot "driver\icd\build.ps1") -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "magi_vk_icd.dll build failed" }
    & pwsh -NoProfile -File (Join-Path $RepoRoot "driver\platform\storage\rk3562emmc\build.ps1") -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "rk3562emmc.sys build failed" }
    & pwsh -NoProfile -File (Join-Path $RepoRoot "driver\platform\input\magitouch\build.ps1") -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "magitouch.sys build failed" }
    & pwsh -NoProfile -File (Join-Path $RepoRoot "driver\platform\bus\magisdio\build_magisdio.ps1") -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "magisdio.sys build failed" }
    & pwsh -NoProfile -File (Join-Path $RepoRoot "driver\platform\bt\magibt\build.ps1") -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "magibt.sys build failed" }
    & pwsh -NoProfile -File (Join-Path $RepoRoot "driver\platform\net\magiwifi\build.ps1") -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "magiwifi.sys build failed" }
    & pwsh -NoProfile -File (Join-Path $RepoRoot "driver\platform\dualboot\build.ps1") -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "MagiBootSwitch.exe build failed" }
    & pwsh -NoProfile -File (Join-Path $RepoRoot "tools\gpu-diag\build.ps1") -LlvmBin $LlvmBin
    if ($LASTEXITCODE -ne 0) { throw "magi_gpu_diag.exe build failed" }
} else {
    Write-Host "==> 6. Skipping ARM64 driver cross-builds (run tools/toolchain/setup_arm64_wdk.ps1)"
}

if ($WithQemu) {
    Write-Host "==> 7. Live QEMU AArch64 Cortex-A53 EDK II boot verification"
    & pwsh -NoProfile -File (Join-Path $RepoRoot "tools\efi\magi-stage\run_qemu.ps1")
    if ($LASTEXITCODE -ne 0) { throw "QEMU AArch64 EDK II verification failed" }
}

Write-Host "==> 8a. Batch (.cmd/.bat) syntax & quoting lint gate"
& python (Join-Path $RepoRoot "tools\quality\lint_cmd.py")

Write-Host "==> Checking SPDX licence tags and NOTICE invariants"
python "$RepoRoot\tools\quality\licence_tags.py"
if ($LASTEXITCODE -ne 0) { throw "licence_tags.py failed" }
if ($LASTEXITCODE -ne 0) { throw "Batch (.cmd/.bat) syntax lint failed" }

Write-Host "==> 8. Prose hygiene check (zero em dashes in tracked sources)"
& python -c @"
import pathlib, sys
root = pathlib.Path(r'$RepoRoot')
bad = []
for p in root.rglob('*'):
    if any(part in {'.git', 'build', 'toolchain', '__pycache__'} for part in p.parts) or not p.is_file():
        continue
    if p.suffix in {'.md', '.c', '.h', '.py', '.ps1', '.yaml', '.yml', '.asl', '.inf', '.dec', '.dsc', '.fdf'}:
        txt = p.read_text(encoding='utf-8', errors='ignore')
        if '\u2014' in txt:
            bad.append(str(p.relative_to(root)))
if bad:
    print('Found em dashes in:', bad, file=sys.stderr)
    sys.exit(1)
print('OK: zero em dashes in repository sources.')
"@
if ($LASTEXITCODE -ne 0) { throw "Prose hygiene check failed" }

Write-Host "==> ALL MAGI QUALITY GATES PASSED"
