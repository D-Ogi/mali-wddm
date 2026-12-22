[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$BuildDir = Join-Path $RepoRoot "build\host-tests"
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

Write-Host "==> 1. Python unit tests (tools/regcalc, tools/facts)"
& python -m unittest discover -s (Join-Path $RepoRoot "tools\regcalc")
if ($LASTEXITCODE -ne 0) { throw "regcalc unit tests failed" }
& python -m unittest discover -s (Join-Path $RepoRoot "tools\facts")
if ($LASTEXITCODE -ne 0) { throw "facts unit tests failed" }

Write-Host "==> 2. Generated header and facts freshness gates"
& python (Join-Path $RepoRoot "tools\regcalc\regcalc.py") emit-header --check
if ($LASTEXITCODE -ne 0) { throw "mali_regs.generated.h is stale" }
& python (Join-Path $RepoRoot "tools\facts\gen_facts.py") --check
if ($LASTEXITCODE -ne 0) { throw "facts pages are stale" }

Write-Host "==> 3. Pure-C host unit tests (driver/kmd, driver/contract)"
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

Write-Host "==> ALL MAGI HOST QUALITY GATES PASSED"
