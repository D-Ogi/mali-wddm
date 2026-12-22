# Adding a New Mali-G52 / Bifrost ARM64 Tablet or SBC

Magi (`mali-wddm`) is structured so the Windows 11 ARM64 kernel driver (`magikmd.sys`), the
UEFI staging application (`magi-stage.efi`), and the ACPI 6.5 table generator
(`tools/acpi/build_acpi_tables.py`) are shared across Rockchip RK3562 (DOOGEE U10), RK3566,
RK3568, and sibling Arm Mali Bifrost (Mali-G52 / G31 / G72) devices.

Only the board-specific physical memory map, interrupt GSIVs, display geometry, and boot chainload
header differ from board to board.

## 1. Capture Read-Only Board Evidence First

Before writing any ACPI table or firmware constant, record a read-only capture under
`evidence/firmware/` or `evidence/linux/` (see [01-evidence-rules.md](01-evidence-rules.md)):

- Extract the stock DTB (from firmware dump or `/sys/firmware/fdt` when readable).
- Record exact MMIO physical bases, sizes, and GIC interrupt numbers (`SPI` -> `GSIV = SPI + 32`,
  `PPI` -> `GSIV = PPI + 16`) for:
  - GIC Distributor (`GICD`), CPU interface (`GICC` for GICv2) or Redistributor (`GICR` for GICv3),
    and VGIC maintenance PPI.
  - ARMv8 Generic Timer PPIs (Secure EL1, Non-Secure EL1, Virtual, Hypervisor).
  - PSCI method (`smc` vs `hvc`) and ATF/OP-TEE reserved RAM carveouts.
  - Primary debug UART (`DW-APB-UART` 16550 MMIO32 or PL011).
  - Mali GPU node (`arm,mali-bifrost` / `arm,mali-midgard`), its 16 KB MMIO base, its 3 IRQs
    (GPU, MMU, JOB), and its live `GPU_ID` register value (for example `0x74021000` on DOOGEE U10).
  - Storage controller (eMMC SDHCI / UFS) and USB xHCI controller.
  - Panel resolution and firmware framebuffer handoff node (for example `/reserved-memory/drm-logo@0`).
- Verify A/B partition slots or SD/USB boot recovery before touching persistent storage.

## 2. Create a Board JSON Descriptor

Copy an existing descriptor under `firmware/rk3562-edk2/AcpiTables/`:

- GICv2 SoC (Cortex-A53 + GIC-400, such as RK3562): start from
  `firmware/rk3562-edk2/AcpiTables/board_rk3562.json`.
- GICv3 SoC (Cortex-A55 + GIC-600, such as RK3566 / RK3568): start from
  `firmware/rk3562-edk2/AcpiTables/board_rk3566_template.json`.

Fill in your measured `cpus`, `gic`, `timer`, `psci`, `uart0`, `gpu`, `usb_xhci`, `emmc_sdhci`,
and `display` entries, and point `provenance` to your immutable `evidence/` file.

Generate and ACPICA-verify the ACPI 6.5 tables:

```powershell
python tools/acpi/build_acpi_tables.py `
  --board firmware/rk3562-edk2/AcpiTables/board_<your_board>.json `
  --out build/acpi-<your_board> `
  --verify
```

All 6 tables (`FADT.aml`, `MADT.aml`, `GTDT.aml`, `SPCR.aml`, `PPTT.aml`, `DSDT.aml`) must pass
8-bit checksum validation and `iasl -d` round-trip disassembly with zero errors.

## 3. Match the GPU ACPI `_HID` to `magikmd.inf`

`driver/kmd/magikmd.inf` binds to generic Arm Mali ACPI Hardware IDs:

| GPU Family | ACPI `_HID` | Supported by `mali_gpu_id.c` |
|---|---|---|
| Mali-G52 / G52r1 (Bifrost) | `ACPI\MALI0052` | Yes (`0x7212`, `0x7402`) |
| Mali-G31 (Bifrost) | `ACPI\MALI0031` | Yes (`0x7093`) |
| Mali-G72 (Bifrost) | `ACPI\MALI0072` | Yes (`0x6221`) |
| RK3562 board-explicit fallback | `ACPI\RK3562GPU` | Yes |

Because `magikmd.sys` reads the GPU MMIO window from PnP `TranslatedResourceList` (supplied by
ACPI `_CRS`) and decodes `GPU_ID` dynamically at runtime, a single compiled ARM64 `magikmd.sys`
binary works across every board exposing a valid `_HID` and `_CRS`.

If a new Bifrost or Valhall product ID is not yet listed in `driver/kmd/mali_gpu_id.c`, add a
positive-control unit test in `driver/kmd/test/mali_gpu_id_test.c` using your measured `GPU_ID`
first. Unknown IDs fail closed by design.

## 4. Choose the UEFI Boot Entry Path

- **Boards whose stock U-Boot lacks `bootefi` (like DOOGEE U10 RK3562):**
  Wrap your board's EDK II FD image with the 64-byte AArch64 Linux `Image` header and pack it
  into an Android `boot_b` image (keeping slot A Android intact):

  ```powershell
  python tools/boot-kit/pack_boot_img.py `
    --payload build/edk2/<BOARD>_EFI.fd `
    --out build/boot_b_<board>.img `
    --header-version 2
  ```

- **Boards that already have upstream EDK II (`edk2-rk3588`, `edk2-rk356x`, or U-Boot `bootefi`):**
  Place `build/efi-arm64/magi-stage.efi` at `\EFI\BOOT\BOOTAA64.EFI` and your compiled `.aml`
  tables under `\MAGI\ACPI\` on a FAT32 EFI System Partition to verify `CurrentEL`, `MIDR_EL1`,
  UEFI GOP handoff, and ACPI checksums before launching Windows Boot Manager (`bootmgfw.efi`).

## 5. Hardware Safety Rules for Every New Board

- Never write to OTP / eFuse ranges. Keep OTP unmapped in `ArmPlatformGetVirtualMemoryMap`.
- Never alter PMIC battery-charging registers from experimental UEFI or Windows code.
- Always test via RAM boot (`fastboot boot`), SD card, or inactive slot B (`boot_b`) with a full
  flash backup before touching primary partitions.
