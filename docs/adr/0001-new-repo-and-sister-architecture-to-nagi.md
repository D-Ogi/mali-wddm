# ADR 0001 - New repository and sister architecture to Nagi

- **Status:** Accepted
- **Date:** 2026-12-22

## Context

Nagi (`D-Ogi/amdgpu-wddm`) established a proven methodology for bringing up an open Windows 11 WDDM
driver on non-standard hardware: machine-checked facts, immutable raw evidence, register lookup
tools without literal offsets, display-only miniport before full WDDM, clean KMD/UMD contracts, and
host-executable pure-C unit tests.

Extending Windows 11 WDDM support to Arm Mali GPUs (starting with Mali-G52 Bifrost on Rockchip
RK3562) shares those engineering principles and WDDM structural patterns, but differs in CPU
architecture (ARM64 vs x86-64), boot stack (U-Boot/DTB -> EDK II/ACPI vs AMI UEFI), GPU vendor
(Arm Mali vs AMD), and upstream license constraints.

## Decision

Create a dedicated sister repository **Magi (`mali-wddm`)** rather than bolting Arm Mali and EDK II
bring-up onto `amdgpu-wddm`. Mirror Nagi's repository conventions (`CLAUDE.md`, `docs/facts/`,
`evidence/`, `experiments/`, `tools/regcalc/`, `driver/{kmd,contract,shim,umd}`, and
`tools/quality/quick.ps1`) so work and tooling remain familiar across both projects.

## Consequences

- `amdgpu-wddm` stays focused on AMD GPUs and Windows 11 x64 HLK certification without Arm churn.
- `mali-wddm` starts cleanly with zero technical debt and a dedicated license boundary for Arm Mali.
