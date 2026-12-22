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

        /* Arm Mali-G52 r1p0 Bifrost GPU (0xff320000, 16 KB, SPI 75/77/76 -> GSIV 107/109/108) */
        Device (GPU0)
        {
            Name (_HID, "MALI0052")
            Name (_CID, "RK3562GPU")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFF320000, 0x00004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 107, 109, 108 }
            })
        }

        /* Synopsys DWC3 USB DRD / xHCI controller (0xfe500000, 4 MB, SPI 149 -> GSIV 181) */
        Device (USB0)
        {
            Name (_HID, "RKCP0D10")
            Name (_CID, "PNP0D10")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFE500000, 0x00400000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 181 }
            })
        }

        /* Synopsys DWCMSHC SDHCI eMMC controller (0xff870000, 64 KB, SPI 63 -> GSIV 95) */
        Device (MMC0)
        {
            Name (_HID, "RKCP0D40")
            Name (_CID, "PNP0D40")
            Name (_UID, 0)
            Name (_CCA, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFF870000, 0x00010000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 95 }
            })
        }

        /* Debug UART0 (DW-APB-UART 16550 MMIO32, 0xff210000, SPI 30 -> GSIV 62) */
        Device (URT0)
        {
            Name (_HID, "RKCP0501")
            Name (_CID, "PNP0501")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFF210000, 0x00000100)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 62 }
            })
        }

        /* I2C0 bus hosting RK817 PMIC (0x20) and HUSB320 Type-C (0x21) */
        Device (I2C0)
        {
            Name (_HID, "RKCP0200")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFF200000, 0x00001000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 44 }
            })
        }

        /* I2C2 bus hosting Silead GSL3673 touchscreen (0x40) */
        Device (I2C2)
        {
            Name (_HID, "RKCP0200")
            Name (_UID, 2)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFFA10000, 0x00001000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 46 }
            })
        }
    }
}
