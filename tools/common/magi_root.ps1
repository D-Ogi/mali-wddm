# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Resolve the Magi workspace root (matching Nagi's BC250_ROOT separation):
#   1. $env:MAGI_ROOT if set
#   2. Parent directory of the git repo if it holds toolchain\ or build\ (e.g. P:\Magi\)
#   3. Repo root fallback (used in ephemeral GitHub Actions runners)

function Get-MagiWorkspaceRoot {
    param(
        [Parameter(Mandatory = $true)]
        [string]$RepoRoot
    )

    if (-not [string]::IsNullOrWhiteSpace($env:MAGI_ROOT)) {
        return $env:MAGI_ROOT
    }

    $parent = Split-Path -Path $RepoRoot -Parent
    if (-not [string]::IsNullOrWhiteSpace($parent)) {
        if ((Test-Path (Join-Path $parent "toolchain")) -or (Test-Path (Join-Path $parent "images"))) {
            return $parent
        }
    }

    return $RepoRoot
}

function Get-MagiKernelLinker {
    param(
        [string]$LlvmBin = "P:\BC-250\toolchain\llvm-23.1.4-win64\bin"
    )

    # Prefer Microsoft link.exe for Windows ARM64 kernel drivers (.sys):
    # MSVC link.exe /DRIVER emits clean DllCharacteristics (0x0160, no TERMINAL_SERVER_AWARE),
    # sets IMAGE_SCN_MEM_NOT_PAGED on kernel sections, and aligns IAT/INIT for nt!MmLoadSystemImage.
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * -property installationPath 2>$null
        if (-not [string]::IsNullOrWhiteSpace($vsPath)) {
            $msvcDir = Join-Path $vsPath "VC\Tools\MSVC"
            if (Test-Path $msvcDir) {
                $latest = Get-ChildItem $msvcDir -Directory | Sort-Object Name | Select-Object -Last 1
                if ($latest) {
                    $cand = Join-Path $latest.FullName "bin\Hostx64\x64\link.exe"
                    if (Test-Path $cand) {
                        return [pscustomobject]@{ Path = $cand; IsMsvc = $true }
                    }
                }
            }
        }
    }

    return [pscustomobject]@{ Path = (Join-Path $LlvmBin "lld-link.exe"); IsMsvc = $false }
}
