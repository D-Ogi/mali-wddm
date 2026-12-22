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
