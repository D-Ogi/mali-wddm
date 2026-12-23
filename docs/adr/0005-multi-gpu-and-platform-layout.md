# ADR 0005: Nagi-aligned multi-GPU boundaries and platform driver layout

Status: Accepted, 2026-12-22.

## Context

Magi (`mali-wddm`) is forked from Nagi (`D-Ogi/amdgpu-wddm`) to bring Windows 11 ARM64 WDDM
and platform support to ARM Mali SoCs (starting with Rockchip RK3562 / Mali-G52 in DOOGEE U10
and scaling to RK3566, RK3588, and Allwinner A53/G31 devices).

Unlike desktop PCIe GPUs where storage, input, networking, and Bluetooth already have inbox PCIe
or USB drivers, ARM64 tablets and SBCs also need dedicated Windows kernel drivers for soldered
eMMC, I2C touchscreens, SDIO Wi-Fi, Bluetooth HCI, and A/B dual-boot management.

At the same time, Nagi (`amdgpu-wddm`) has accepted a multi-GPU kernel architecture
(ADR 0021 and ADR 0022, commit `31f857b3e`): one kernel driver binary with six clean owners
below the Windows boundary (Order, Graphics core, Address space, Queue, Display, Inventory),
plain-C library edges with prefixed symbols and per-adapter host callbacks, fail-closed
3-step admission (identity/resources, read-only inventory, block match before first write),
and per-PDO adapter ownership with zero global singletons.

## Decision

1. **Workspace vs repository separation (Nagi `BC250_ROOT` pattern):**
   - The parent workspace (`$env:MAGI_ROOT`, e.g. `P:\Magi\`) holds toolchains (`toolchain/`),
     build outputs (`build/`), OS images and extracted vendor blobs (`images/`), and scratch files
     (`scratch/`).
   - The tracked repository (`P:\Magi\mali-wddm\`) remains lean and clean, mirroring
     `P:\BC-250\bc250-win\`.

2. **Nagi-compatible GPU WDDM core layout (`driver/`):**
   - `driver/common/board/`: positive fail-closed board identity (`board_identity.{h,c}`).
   - `driver/contract/`: versioned KMD <-> UMD/ICD binary ABI.
   - `driver/kmd/`: shared WDDM 2.0+ core, per-PDO adapter ownership (`adapter_owner.{h,c}`),
     per-IP Mali GPU/MMU/JM/VOP2 blocks, and fail-closed board hooks.
   - `driver/umd/`: WDDM D3D10/11 UMD shells and router (`magiumd.dll`).
   - `driver/icd/`: hosted Vulkan 1.3 ICD (`magi_vk_icd.dll`, targeting Mesa PanVK).
   - `driver/shim/` and `driver/mali-import/`: board envelopes and MIT upstream header imports.

3. **Scalable non-GPU platform drivers (`driver/platform/`):**
   - `driver/platform/storage/rk3562emmc/`: boot-start internal eMMC Storport (`ACPI\RKCP0D40`).
   - `driver/platform/input/magitouch/`: KMDF + VHF 10-finger multi-touch (`ACPI\RKCP3673`).
   - `driver/platform/net/magiwifi/`: NDIS 6.80 SDIO Wi-Fi (`ACPI\RKCP6621`).
   - `driver/platform/bt/magibt/`: KMDF BTHX Bluetooth HCI (`ACPI\RKCP662B`).
   - `driver/platform/dualboot/`: `MagiBootSwitch.exe` and AOSP BCB v1 library.

## Consequences

- Upstream Nagi WDDM, quality-gate, contract, and multi-GPU improvements transfer cleanly to
  Magi without structural conflicts.
- Additional SoC drivers (audio, USB, PMIC, sensors) and additional Mali GPUs (Midgard, Bifrost,
  Valhall, CSF) plug in cleanly without polluting the shared WDDM core.
- Unknown boards fail closed to zero board-specific MMIO writes before hardware access.
