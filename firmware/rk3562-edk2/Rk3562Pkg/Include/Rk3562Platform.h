/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * RK3562 / DOOGEE U10 hardware constants measured in E00 and E01a.
 * All physical bases match firmware/rk3562-edk2/AcpiTables/board_rk3562.json.
 */

#ifndef RK3562_PLATFORM_H_
#define RK3562_PLATFORM_H_

/* DRAM layout verified live in E01b (e01b-live-values.txt):
 *   MEM0: 0x00200000 .. 0x08400000 (size 0x08200000)
 *   OP-TEE carveout: 0x08400000 .. 0x08E00000 (size 0x00A00000)
 *   MEM1: 0x08E00000 .. 0xFC000000 (size 0xF3200000)
 *   Live drm-logo framebuffer: 0xF9E00000 .. 0xFA5D0000 (size 0x007D0000, BGRA8 800x1280)
 */
#define RK3562_DRAM_BASE               0x00000000ULL
#define RK3562_ATF_BL31_BASE           0x00040000ULL
#define RK3562_ATF_BL31_SIZE           0x001C0000ULL
#define RK3562_OPTEE_BASE              0x08400000ULL
#define RK3562_OPTEE_SIZE              0x00A00000ULL
#define RK3562_DRM_LOGO_LIVE_BASE      0xF9E00000ULL
#define RK3562_DRM_LOGO_LIVE_SIZE      0x007D0000ULL
#define RK3562_UEFI_FD_BASE            0x10000000ULL
#define RK3562_UEFI_FD_SIZE            0x00400000ULL
#define RK3562_RAMOOPS_RT_STATUS_ADDR  0x00190004ULL

/* Primary peripheral MMIO windows (E00 M1-M6) */
#define RK3562_USB_XHCI_BASE           0xFE500000ULL
#define RK3562_USB_XHCI_SIZE           0x00400000ULL

#define RK3562_GICD_BASE               0xFE901000ULL
#define RK3562_GICC_BASE               0xFE902000ULL
#define RK3562_GIC_MMIO_BASE           0xFE900000ULL
#define RK3562_GIC_MMIO_SIZE           0x00010000ULL

#define RK3562_CRU_BASE                0xFF100000ULL
#define RK3562_CRU_SIZE                0x00020000ULL
#define RK3562_PERI_CRU_BASE           0xFF130000ULL
#define RK3562_PERI_CRU_SIZE           0x00010000ULL

#define RK3562_I2C0_PMIC_BASE          0xFF200000ULL
#define RK3562_UART0_BASE              0xFF210000ULL
#define RK3562_PMU_PD_BASE             0xFF258000ULL
#define RK3562_MALI_GPU_BASE           0xFF320000ULL
#define RK3562_MALI_GPU_SIZE           0x00004000ULL
#define RK3562_VOP_BASE                0xFF400000ULL
#define RK3562_EMMC_SDHCI_BASE         0xFF870000ULL
#define RK3562_EMMC_SDHCI_SIZE         0x00010000ULL

/*
 * SAFETY BOUNDARY: OTP / eFuse registers sit at 0xFF930000.
 * Rk3562Lib MUST NOT map 0xFF930000 into the default UEFI MMU table.
 */
#define RK3562_OTP_FORBIDDEN_BASE      0xFF930000ULL
#define RK3562_OTP_FORBIDDEN_SIZE      0x00010000ULL

#define RK3562_I2C2_TOUCH_BASE         0xFFA10000ULL
#define RK3562_DSI_BASE                0xFFB10000ULL

/* Display panel parameters (DOOGEE U10 MIPI-DSI, E00 M3) */
#define RK3562_PANEL_WIDTH             800U
#define RK3562_PANEL_HEIGHT            1280U
#define RK3562_PANEL_BPP               4U

/* FDT path patched by stock U-Boot before booti (E00 M11) */
#define RK3562_FDT_DRM_LOGO_PATH       "/reserved-memory/drm-logo@0"

#endif /* RK3562_PLATFORM_H_ */
