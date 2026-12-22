# RK3562 / Mali-G52 EDK II Firmware Package and ACPI Tables

This directory holds the TianoCore EDK II platform package (`Rk3562Pkg`) and board-parameterized
ACPI 6.5 table sources used to boot Windows 11 ARM64 on Rockchip RK3562 (DOOGEE U10) and sibling
Mali-G52 tablets/SBCs.

## Boot Chain Architecture (Stock U-Boot `booti` Chainload)

Stock DOOGEE U10 firmware (measured in `E00` and `E01a`) does not include `CONFIG_CMD_BOOTEFI`
(`M10`), but does include `booti` and full A/B eMMC partitions (`M15`). The target bring-up chain
preserves slot A Android completely untouched:

1. Rockchip BootROM -> `MiniLoaderAll` -> ATF BL31 (`0x00040000`) -> OP-TEE (`0x08400000`) ->
   stock U-Boot (`0x00200000`).
2. Stock U-Boot initializes MIPI-DSI (`800x1280 @ 60 Hz`), patches `/reserved-memory/drm-logo@0`
   in the FDT (`M11`), and loads the `boot_b` Android boot image via `booti`.
3. `Rk3562Pkg.fdf` prefixes the UEFI FD with a 64-byte AArch64 Linux `Image` header (`ARM\x64`
   magic at offset `0x38`), so stock `booti` jumps directly into EDK II SEC/PEI/DXE.
4. `FdtDrmLogoGopDxe` inherits the live linear framebuffer from U-Boot's FDT and exposes UEFI
   `EFI_GRAPHICS_OUTPUT_PROTOCOL` (`800x1280`, BGRA8).
5. `Rk3562AcpiDxe` installs the ACPICA-verified ACPI 6.5 tables (`FADT`, `MADT`, `GTDT`, `SPCR`,
   `PPTT`, `DSDT`) describing the GIC, ARMv8 generic timer, PSCI 1.0 (SMC), UART0, USB xHCI,
   eMMC SDHCI, and Mali-G52 GPU (`ACPI\MALI0052`).
6. Windows Boot Manager (`\EFI\BOOT\BOOTAA64.EFI` / `bootmgfw.efi`) boots Windows 11 ARM64, and
   `magikmd.sys` inherits the UEFI GOP framebuffer via `DxgkCbAcquirePostDisplayOwnership`.

## Building and Verifying ACPI Tables on the Host

```powershell
python tools/acpi/build_acpi_tables.py --verify
```

To target another board (for example RK3566 or RK3568), pass `--board`:

```powershell
python tools/acpi/build_acpi_tables.py --board firmware/rk3562-edk2/AcpiTables/board_rk3566_template.json --out build/acpi-rk3566 --verify
```

## Packing a Slot B (`boot_b`) Chainload Image

```powershell
python tools/boot-kit/pack_boot_img.py --payload build/edk2/RK3562_EFI.fd --out build/boot_b_uefi.img --header-version 2
```

## Safety Boundary

- `Rk3562Lib` intentionally leaves the OTP/eFuse MMIO window (`0xff930000`) unmapped.
- Never flash `uboot_a`, `boot_a`, `system_a`, or `MiniLoaderAll` during UEFI experiments.
- See [docs/adding-a-board.md](../../docs/adding-a-board.md) for porting to sibling Mali-G52 boards.
