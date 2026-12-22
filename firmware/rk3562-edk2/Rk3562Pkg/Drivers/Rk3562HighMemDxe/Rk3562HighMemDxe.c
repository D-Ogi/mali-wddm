/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Rk3562HighMemDxe: publishes MEM1 (0x08E00000 .. 0xFC000000, verified in E01b M22) to UEFI GCD
 * while strictly carving out and reserving the live /reserved-memory/drm-logo@0 scanout framebuffer
 * (0xF9E00000 .. 0xFA5D0000, M21) so neither UEFI nor Windows ever overwrites the active display.
 */

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/HobLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/Cpu.h>
#include <Guid/Fdt.h>
#include <Guid/FdtHob.h>
#include <Guid/PlatformHasAcpi.h>
#include <libfdt.h>
#include <Rk3562Platform.h>

STATIC
VOID
AddRamRange (
  IN EFI_CPU_ARCH_PROTOCOL  *Cpu,
  IN UINT64                 Base,
  IN UINT64                 Size,
  IN BOOLEAN                ReservePages
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Desc;
  EFI_PHYSICAL_ADDRESS             Addr;
  UINT64                           Attr;

  if (Size == 0) {
    return;
  }

  Attr = ReservePages ? EFI_MEMORY_WC : EFI_MEMORY_WB;

  Status = gDS->GetMemorySpaceDescriptor (Base, &Desc);
  if (!EFI_ERROR (Status) && (Desc.GcdMemoryType == EfiGcdMemoryTypeNonExistent)) {
    Status = gDS->AddMemorySpace (EfiGcdMemoryTypeSystemMemory, Base, Size, EFI_MEMORY_WB | EFI_MEMORY_WC);
    if (!EFI_ERROR (Status)) {
      gDS->SetMemorySpaceAttributes (Base, Size, Attr);
      Cpu->SetMemoryAttributes (Cpu, Base, Size, Attr);
    }
  }

  if (ReservePages) {
    Addr = Base;
    gBS->AllocatePages (AllocateAddress, EfiReservedMemoryType, EFI_SIZE_TO_PAGES (Size), &Addr);
  }
}

EFI_STATUS
EFIAPI
Rk3562HighMemInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS             Status;
  EFI_CPU_ARCH_PROTOCOL  *Cpu;
  VOID                   *Fdt;
  VOID                   *Hob;
  UINT64                 LogoBase;
  UINT64                 LogoSize;
  UINT64                 Mem1Base;
  UINT64                 Mem1End;
  UINT64                 LogoEnd;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  LogoBase = RK3562_DRM_LOGO_LIVE_BASE;
  LogoSize = RK3562_DRM_LOGO_LIVE_SIZE;

  Fdt = NULL;
  if (EFI_ERROR (EfiGetSystemConfigurationTable (&gFdtTableGuid, &Fdt)) || (Fdt == NULL)) {
    Hob = GetFirstGuidHob (&gFdtHobGuid);
    if (Hob != NULL) {
      Fdt = (VOID *)(UINTN)(*(UINT64 *)GET_GUID_HOB_DATA (Hob));
    }
  }

  if ((Fdt != NULL) && (fdt_check_header (Fdt) == 0)) {
    INT32         Node = fdt_path_offset (Fdt, RK3562_FDT_DRM_LOGO_PATH);
    INT32         Len  = 0;
    CONST UINT64  *Reg;
    if (Node >= 0) {
      Reg = (CONST UINT64 *)fdt_getprop (Fdt, Node, "reg", &Len);
      if ((Reg != NULL) && (Len >= (INT32)(2 * sizeof (UINT64)))) {
        UINT64  B = SwapBytes64 (Reg[0]);
        UINT64  S = SwapBytes64 (Reg[1]);
        if ((B != 0) && (S != 0)) {
          LogoBase = B;
          LogoSize = S;
        }
      }
    }
  }

  /* Page-align the drm-logo reservation window. */
  LogoBase = LogoBase & ~(UINT64)EFI_PAGE_MASK;
  LogoSize = EFI_PAGES_TO_SIZE (EFI_SIZE_TO_PAGES (LogoSize));
  LogoEnd  = LogoBase + LogoSize;

  Mem1Base = 0x08E00000ULL;
  Mem1End  = 0xFC000000ULL;

  if ((LogoBase >= Mem1Base) && (LogoEnd <= Mem1End)) {
    /* Split MEM1 cleanly around the live framebuffer and reserve drm-logo immediately. */
    AddRamRange (Cpu, Mem1Base, LogoBase - Mem1Base, FALSE);
    AddRamRange (Cpu, LogoBase, LogoSize, TRUE);
    AddRamRange (Cpu, LogoEnd, Mem1End - LogoEnd, FALSE);
  } else {
    AddRamRange (Cpu, Mem1Base, Mem1End - Mem1Base, FALSE);
  }

  /* Signal PlatformHasAcpi so AcpiTableDxe and Rk3562AcpiDxe dispatch unconditionally. */
  {
    EFI_HANDLE  AcpiHandle = NULL;
    gBS->InstallProtocolInterface (
           &AcpiHandle,
           &gEdkiiPlatformHasAcpiGuid,
           EFI_NATIVE_INTERFACE,
           NULL
           );
  }

  return EFI_SUCCESS;
}
