/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Differentiated System Description Table (DSDT) for Rockchip RK3562 (DOOGEE U10, Unit A).
 * Every MMIO base address and GSIV interrupt matches E00 stock rk-kernel.dtb evidence.
 */

DefinitionBlock ("DSDT.aml", "DSDT", 2, "MAGI  ", "RK3562U ", 0x00000001)
{
    Scope (\_SB)
    {
        /* 4x Arm Cortex-A53 processor devices matching MADT UIDs 0..3 */
        Device (CPU0)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (CPU1)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 1)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (CPU2)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 2)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (CPU3)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        /* Arm Mali-G52 r1p0 Bifrost GPU (0xff320000, 16 KB) + VOP2 display (0xff400000, 8 KB)
         * + PMU pd_gpu (0xff258000, 4 KB), SPI 75/77/76/135 -> GSIV 107/109/108/167 */
        Device (GPU0)
        {
            Name (_HID, "MALI0052")
            Name (_CID, "RKCP3562")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFF320000, 0x00004000)
                Memory32Fixed (ReadWrite, 0xFF400000, 0x00002000)
                Memory32Fixed (ReadWrite, 0xFF258000, 0x00001000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 107, 109, 108, 167 }
            })
        }

        /* Synopsys DWC3 USB DRD controller (0xfe500000, 4 MB, SPI 149 -> GSIV 181).
         * Binds magiusbrole.sys (UrsCx 1.0) exclusively on ACPI\RKCP0D10 (no _CID PNP0CA1
         * so inbox urssynopsys.inf cannot outrank test-signed magiusbrole.inf). UrsCx spawns
         * ACPI\PNP0D15 for Host (inbox USBXHCI.SYS) and URS\RKCP0D10&FUNCTION for Device
         * (magiusbfn.inf delegating to inbox ufxsynopsys.sys). */
        Device (USB0)
        {
            Name (_HID, "RKCP0D10")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFE500000, 0x00400000)
            })

            Device (XHC0)
            {
                Name (_ADR, 0)
                Name (_CCA, 0)
                Name (_CRS, ResourceTemplate ()
                {
                    Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 181 }
                })
            }

            Device (UFN0)
            {
                Name (_ADR, 1)
                Name (_CCA, 0)
                Name (_CRS, ResourceTemplate ()
                {
                    Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 181 }
                })
            }
        }

        /* Synopsys DWCMSHC SDHCI eMMC controller (0xff870000, 64 KB) + RK3562 PERI_CRU (0xff130000, 64 KB)
         * + dedicated ramoops telemetry slice (0x00180000, 16 KB), SPI 63 -> GSIV 95. */
        Device (MMC0)
        {
            Name (_HID, "RKCP0D40")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFF870000, 0x00010000)
                Memory32Fixed (ReadWrite, 0xFF130000, 0x00010000)
                Memory32Fixed (ReadWrite, 0x00180000, 0x00004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 95 }
            })
        }

        /* SeekWave SKW6621S Wi-Fi 6 on Synopsys DW-MSHC SDIO (0xff890000, 64 KB, SPI 57 -> GSIV 89). */
        Device (WIF0)
        {
            Name (_HID, "RKCP6621")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFF890000, 0x00010000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 89 }
            })
        }

        /* SeekWave SKW6621S Bluetooth HCI: serial@ff670000 is disabled in DOOGEE U10 rk-kernel.dtb
         * (SeekWave SWT6621S routes both Wi-Fi and BT over SDIO WIF0 0xFF890000). Keep disabled
         * (_STA = 0) so Windows never probes clock-gated UART1 registers. */
        Device (BTH0)
        {
            Name (_HID, "RKCP662B")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x00) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFF670000, 0x00000100)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 63 }
            })
        }

        /* Silead GSL3673 800x1280 multi-touch controller on RK3562 I2C2 (0xffa10000, 4 KB, SPI 14 -> GSIV 46). */
        Device (TS00)
        {
            Name (_HID, "RKCP3673")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFFA10000, 0x00001000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 46 }
            })
        }

        /* Debug UART0 (DW-APB-UART 32-bit MMIO, 0xff210000, SPI 30 -> GSIV 62). */
        Device (URT0)
        {
            Name (_HID, "RKCP0501")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFF210000, 0x00000100)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 62 }
            })
        }

        /* I2C0 bus hosting RK817 PMIC (0x20) and HUSB320 Type-C (0x21). Keep disabled
         * (_STA = 0) while magiusbrole.sys directly owns RK817 OTG_SWITCH + HUSB320 CC
         * so no second Windows driver concurrently accesses 0xFF200000 without arbitration. */
        Device (I2C0)
        {
            Name (_HID, "RKCP0200")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x00) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFF200000, 0x00001000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 44 }
            })
        }
    }
}
