/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * ArmVirtMemInfoLib for Rockchip RK3562 (DOOGEE U10).
 *
 * Uses live silicon memory layout measured in E01b (M22):
 *   MEM0: 0x00200000 .. 0x08400000 (130 MiB, excludes ATF BL31 < 0x00200000)
 *   OP-TEE carveout: 0x08400000 .. 0x08E00000 (10 MiB, intentionally unmapped)
 *   MEM1: 0x08E00000 .. 0xFC000000 (3890 MiB, includes live drm-logo at 0xF9E00000)
 *   MMIO low:  0xFE500000 .. 0xFF900000 (USB xHCI, GIC-400, CRU, I2C0, UART0, Mali, VOP, eMMC, SD)
 *   OTP guard: 0xFF930000 intentionally unmapped (CLAUDE.md rule 7)
 *   MMIO high: 0xFFA00000 .. 0xFFC00000 (I2C2 touch, MIPI-DSI)
 */

#include <Uefi.h>
#include <Pi/PiMultiPhase.h>
#include <Library/ArmLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Rk3562Platform.h>

#define MAX_RK3562_MMU_DESCRIPTORS  12

RETURN_STATUS
EFIAPI
Rk3562VirtMemInfoLibConstructor (
  VOID
  )
{
  UINT64  Size;
  VOID    *Hob;

  Size = PcdGet64 (PcdSystemMemorySize);
  Hob  = BuildGuidDataHob (&gArmVirtSystemMemorySizeGuid, &Size, sizeof (Size));
  ASSERT (Hob != NULL);
  return RETURN_SUCCESS;
}

VOID
ArmVirtGetMemoryMap (
  OUT ARM_MEMORY_REGION_DESCRIPTOR  **VirtualMemoryMap
  )
{
  ARM_MEMORY_REGION_DESCRIPTOR  *Map;
  VOID                          *MemorySizeHob;
  UINTN                         Idx;

  ASSERT (VirtualMemoryMap != NULL);

  MemorySizeHob = GetFirstGuidHob (&gArmVirtSystemMemorySizeGuid);
  if (MemorySizeHob == NULL) {
    *VirtualMemoryMap = NULL;
    return;
  }

  Map = AllocatePool (sizeof (ARM_MEMORY_REGION_DESCRIPTOR) * MAX_RK3562_MMU_DESCRIPTORS);
  if (Map == NULL) {
    *VirtualMemoryMap = NULL;
    return;
  }

  ZeroMem (Map, sizeof (ARM_MEMORY_REGION_DESCRIPTOR) * MAX_RK3562_MMU_DESCRIPTORS);
  Idx = 0;

  /* 0. Linux ramoops/pstore persistent log window (0x00110000 .. 0x001F0000, Non-Secure DRAM
   *    above ATF BL31, verified in rk-kernel.dtb /reserved-memory/ramoops@110000). */
  Map[Idx].PhysicalBase = 0x00110000ULL;
  Map[Idx].VirtualBase  = 0x00110000ULL;
  Map[Idx].Length       = 0x000E0000ULL;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_UNCACHED_UNBUFFERED;
  Idx++;

  /* 1. Low DRAM bank (MEM0 from live FDT: 0x00200000 .. 0x08400000). */
  Map[Idx].PhysicalBase = PcdGet64 (PcdSystemMemoryBase);
  Map[Idx].VirtualBase  = Map[Idx].PhysicalBase;
  Map[Idx].Length       = *(UINT64 *)GET_GUID_HOB_DATA (MemorySizeHob);
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK;
  Idx++;

  /* 2a. High DRAM bank below live drm-logo (0x08E00000 .. 0xF9E00000). */
  Map[Idx].PhysicalBase = 0x08E00000ULL;
  Map[Idx].VirtualBase  = 0x08E00000ULL;
  Map[Idx].Length       = RK3562_DRM_LOGO_LIVE_BASE - 0x08E00000ULL;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK;
  Idx++;

  /* 2b. Live MIPI-DSI scanout framebuffer (0xF9E00000 .. 0xFA5D0000) as Normal Non-Cacheable
   *     so both UEFI GOP and Windows bootmgfw/winload writes are immediately visible to VOP DMA. */
  Map[Idx].PhysicalBase = RK3562_DRM_LOGO_LIVE_BASE;
  Map[Idx].VirtualBase  = RK3562_DRM_LOGO_LIVE_BASE;
  Map[Idx].Length       = RK3562_DRM_LOGO_LIVE_SIZE;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_UNCACHED_UNBUFFERED;
  Idx++;

  /* 2c. High DRAM bank above live drm-logo (0xFA5D0000 .. 0xFC000000). */
  Map[Idx].PhysicalBase = RK3562_DRM_LOGO_LIVE_BASE + RK3562_DRM_LOGO_LIVE_SIZE;
  Map[Idx].VirtualBase  = RK3562_DRM_LOGO_LIVE_BASE + RK3562_DRM_LOGO_LIVE_SIZE;
  Map[Idx].Length       = 0xFC000000ULL - (RK3562_DRM_LOGO_LIVE_BASE + RK3562_DRM_LOGO_LIVE_SIZE);
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK;
  Idx++;

  /* 3. Core peripheral MMIO (USB DWC3, GIC-400, CRU, I2C0, UART0, PMU, Mali-G52, VOP, eMMC, SD).
   *    Ends strictly before OTP/eFuse at 0xFF930000. */
  Map[Idx].PhysicalBase = 0xFE500000ULL;
  Map[Idx].VirtualBase  = 0xFE500000ULL;
  Map[Idx].Length       = 0x01400000ULL;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  /* 4. Upper peripheral MMIO (I2C2 touch, MIPI-DSI). */
  Map[Idx].PhysicalBase = 0xFFA00000ULL;
  Map[Idx].VirtualBase  = 0xFFA00000ULL;
  Map[Idx].Length       = 0x00200000ULL;
  Map[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  /* Entry [Idx] remains zero-filled terminator. */
  *VirtualMemoryMap = Map;
}
