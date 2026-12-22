/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * ArmPlatformLib implementation for Rockchip RK3562 (DOOGEE U10).
 *
 * Maps normal DRAM (excluding ATF BL31 and OP-TEE secure carveouts) plus verified device MMIO
 * windows. Intentionally excludes 0xFF930000 (OTP/eFuse) from the MMU table as a hardware safety
 * invariant (CLAUDE.md rule 7).
 */

#include <Library/ArmLib.h>
#include <Library/ArmPlatformLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Rk3562Platform.h>

#define RK3562_MAX_MMU_REGIONS 12

EFI_BOOT_MODE
ArmPlatformGetBootMode (
  VOID
  )
{
  return BOOT_WITH_FULL_CONFIGURATION;
}

RETURN_STATUS
ArmPlatformInitialize (
  IN UINTN  MpId
  )
{
  (VOID)MpId;
  return RETURN_SUCCESS;
}

VOID
ArmPlatformGetVirtualMemoryMap (
  OUT ARM_MEMORY_REGION_DESCRIPTOR  **VirtualMemoryMap
  )
{
  ARM_MEMORY_REGION_DESCRIPTOR  *Map;
  UINTN                         Idx;

  ASSERT (VirtualMemoryMap != NULL);

  Map = (ARM_MEMORY_REGION_DESCRIPTOR *)AllocatePages (
          EFI_SIZE_TO_PAGES (sizeof (ARM_MEMORY_REGION_DESCRIPTOR) * RK3562_MAX_MMU_REGIONS)
          );
  if (Map == NULL) {
    *VirtualMemoryMap = NULL;
    return;
  }

  ZeroMem (Map, sizeof (ARM_MEMORY_REGION_DESCRIPTOR) * RK3562_MAX_MMU_REGIONS);
  Idx = 0;

  /* 1. Low DRAM between ATF BL31 end (0x00200000) and OP-TEE base (0x08400000). */
  Map[Idx].PhysicalBase = 0x00200000ULL;
  Map[Idx].VirtualBase  = 0x00200000ULL;
  Map[Idx].Length       = RK3562_OPTEE_BASE - 0x00200000ULL;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK;
  Idx++;

  /* 2. Main DRAM above OP-TEE carveout (0x0A400000 .. 0xFC000000). */
  Map[Idx].PhysicalBase = RK3562_OPTEE_BASE + RK3562_OPTEE_SIZE;
  Map[Idx].VirtualBase  = RK3562_OPTEE_BASE + RK3562_OPTEE_SIZE;
  Map[Idx].Length       = 0xFC000000ULL - (RK3562_OPTEE_BASE + RK3562_OPTEE_SIZE);
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK;
  Idx++;

  /* 3. USB DWC3 xHCI (0xFE500000, 4 MB). */
  Map[Idx].PhysicalBase = RK3562_USB_XHCI_BASE;
  Map[Idx].VirtualBase  = RK3562_USB_XHCI_BASE;
  Map[Idx].Length       = RK3562_USB_XHCI_SIZE;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  /* 4. GIC-400 Distributor + CPU/Hyp/Virt interfaces (0xFE900000, 64 KB). */
  Map[Idx].PhysicalBase = RK3562_GIC_MMIO_BASE;
  Map[Idx].VirtualBase  = RK3562_GIC_MMIO_BASE;
  Map[Idx].Length       = RK3562_GIC_MMIO_SIZE;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  /* 5. CRU, I2C0, UART0, PMU, Mali-G52 GPU, VOP (0xFF100000 .. 0xFF500000). */
  Map[Idx].PhysicalBase = 0xFF100000ULL;
  Map[Idx].VirtualBase  = 0xFF100000ULL;
  Map[Idx].Length       = 0x00400000ULL;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  /* 6. eMMC SDHCI + SDIO Wi-Fi host controllers (0xFF870000 .. 0xFF8C0000).
   *    Ends strictly before 0xFF930000 (OTP/eFuse forbidden zone). */
  Map[Idx].PhysicalBase = RK3562_EMMC_SDHCI_BASE;
  Map[Idx].VirtualBase  = RK3562_EMMC_SDHCI_BASE;
  Map[Idx].Length       = 0x00050000ULL;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  /* 7. I2C2 touch + MIPI-DSI controller (0xFFA00000 .. 0xFFC00000). */
  Map[Idx].PhysicalBase = 0xFFA00000ULL;
  Map[Idx].VirtualBase  = 0xFFA00000ULL;
  Map[Idx].Length       = 0x00200000ULL;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  /* Terminator entry (all zeros). */
  *VirtualMemoryMap = Map;
}
