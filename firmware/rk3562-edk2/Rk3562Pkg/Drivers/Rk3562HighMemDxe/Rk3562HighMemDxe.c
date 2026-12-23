/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Rk3562HighMemDxe: publishes MEM1 (0x08E00000 .. 0xFC000000, verified in E01b M22) to UEFI GCD
 * while strictly carving out and reserving the live /reserved-memory/drm-logo@0 scanout framebuffer
 * (0xF9E00000 .. 0xFA5D0000, M21) so neither UEFI nor Windows ever overwrites the active display.
 */

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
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
BOOLEAN
IsRangeAlreadyReserved (
  IN UINT64  Base,
  IN UINT64  Size
  )
{
  EFI_STATUS             Status;
  UINTN                  MapSize;
  UINTN                  MapKey;
  UINTN                  DescSize;
  UINT32                 DescVer;
  EFI_MEMORY_DESCRIPTOR  *Map;
  UINT8                  *Ptr;
  UINT8                  *End;
  UINT64                 NeedEnd;
  UINT64                 Cursor;
  BOOLEAN                Progress;
  BOOLEAN                Covered;

  if (Size == 0) {
    return TRUE;
  }
  if (Size > (MAX_UINT64 - Base)) {
    return FALSE;
  }

  NeedEnd = Base + Size;
  MapSize = 0;
  Status  = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVer);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    return FALSE;
  }

  MapSize += 4 * DescSize;
  Map      = NULL;
  Status   = gBS->AllocatePool (EfiBootServicesData, MapSize, (VOID **)&Map);
  if (EFI_ERROR (Status) || (Map == NULL)) {
    return FALSE;
  }

  Covered = FALSE;
  Status  = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
  if (!EFI_ERROR (Status) && (DescSize >= sizeof (EFI_MEMORY_DESCRIPTOR))) {
    Cursor = Base;
    do {
      Progress = FALSE;
      Ptr      = (UINT8 *)Map;
      End      = Ptr + MapSize;
      while ((UINTN)(End - Ptr) >= DescSize) {
        EFI_MEMORY_DESCRIPTOR  *D = (EFI_MEMORY_DESCRIPTOR *)Ptr;
        UINT64                 DEnd;
        if ((D->Type == EfiReservedMemoryType) &&
            (D->NumberOfPages <= ((MAX_UINT64 - D->PhysicalStart) >> EFI_PAGE_SHIFT))) {
          DEnd = D->PhysicalStart + EFI_PAGES_TO_SIZE ((UINTN)D->NumberOfPages);
          if ((D->PhysicalStart <= Cursor) && (DEnd > Cursor)) {
            Cursor   = DEnd;
            Progress = TRUE;
            if (Cursor >= NeedEnd) {
              Covered = TRUE;
              break;
            }
          }
        }
        Ptr += DescSize;
      }
    } while (Progress && !Covered);
  }

  gBS->FreePool (Map);
  return Covered;
}

STATIC
EFI_STATUS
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

  UINT64                           Cur;
  UINT64                           End;

  if (Size == 0) {
    return EFI_SUCCESS;
  }
  if ((((Base | Size) & (UINT64)EFI_PAGE_MASK) != 0ULL) || (Size > (MAX_UINT64 - Base))) {
    return EFI_INVALID_PARAMETER;
  }

  Attr = ReservePages ? EFI_MEMORY_WC : EFI_MEMORY_WB;
  Cur  = Base;
  End  = Base + Size;

  if (ReservePages) {
    /* First pass: add any NonExistent chunks directly as EfiGcdMemoryTypeReserved (without
     * EFI_MEMORY_PRESENT|EFI_MEMORY_INITIALIZED) so the live framebuffer never enters
     * EfiConventionalMemory; allocate out of pre-existing SystemMemory only. */
    while (Cur < End) {
      UINT64  DescEnd;
      UINT64  ChunkEnd;
      UINT64  ChunkSize;

      Status = gDS->GetMemorySpaceDescriptor (Cur, &Desc);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      DescEnd   = (Desc.Length > (MAX_UINT64 - Desc.BaseAddress)) ? End : (Desc.BaseAddress + Desc.Length);
      ChunkEnd  = (DescEnd < End) ? DescEnd : End;
      if (ChunkEnd <= Cur) {
        return EFI_DEVICE_ERROR;
      }
      ChunkSize = ChunkEnd - Cur;

      if (Desc.GcdMemoryType == EfiGcdMemoryTypeNonExistent) {
        Status = gDS->AddMemorySpace (
                        EfiGcdMemoryTypeReserved,
                        Cur,
                        ChunkSize,
                        EFI_MEMORY_UC | EFI_MEMORY_WC | EFI_MEMORY_WT | EFI_MEMORY_WB |
                        EFI_MEMORY_RP | EFI_MEMORY_XP | EFI_MEMORY_RO
                        );
        if (EFI_ERROR (Status)) {
          return Status;
        }
      } else if (Desc.GcdMemoryType == EfiGcdMemoryTypeSystemMemory) {
        if (((Cur | ChunkSize) & ((UINT64)RUNTIME_PAGE_ALLOCATION_GRANULARITY - 1ULL)) != 0ULL) {
          return EFI_INVALID_PARAMETER;
        }
        Addr   = Cur;
        Status = gBS->AllocatePages (AllocateAddress, EfiReservedMemoryType, EFI_SIZE_TO_PAGES (ChunkSize), &Addr);
        if ((Status == EFI_NOT_FOUND) && IsRangeAlreadyReserved (Cur, ChunkSize)) {
          Status = EFI_SUCCESS;
        }
        if (EFI_ERROR (Status)) {
          return Status;
        }
      } else if (Desc.GcdMemoryType != EfiGcdMemoryTypeReserved) {
        return EFI_ACCESS_DENIED;
      }

      Cur = ChunkEnd;
    }

    /* Second pass: apply WC attributes now that all pages are reserved out of EfiConventionalMemory. */
    Cur = Base;
    while (Cur < End) {
      UINT64  DescEnd;
      UINT64  ChunkEnd;
      UINT64  ChunkSize;

      Status = gDS->GetMemorySpaceDescriptor (Cur, &Desc);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      DescEnd   = (Desc.Length > (MAX_UINT64 - Desc.BaseAddress)) ? End : (Desc.BaseAddress + Desc.Length);
      ChunkEnd  = (DescEnd < End) ? DescEnd : End;
      if (ChunkEnd <= Cur) {
        return EFI_DEVICE_ERROR;
      }
      ChunkSize = ChunkEnd - Cur;

      if ((Desc.Capabilities & Attr) != Attr) {
        Status = gDS->SetMemorySpaceCapabilities (Cur, ChunkSize, Desc.Capabilities | Attr);
        if (EFI_ERROR (Status)) {
          return Status;
        }
      }
      Status = gDS->SetMemorySpaceAttributes (Cur, ChunkSize, Attr);
      if (!EFI_ERROR (Status)) {
        Status = Cpu->FlushDataCache (Cpu, Cur, ChunkSize, EfiCpuFlushTypeWriteBackInvalidate);
      }
      if (EFI_ERROR (Status)) {
        return Status;
      }

      Cur = ChunkEnd;
    }
    return EFI_SUCCESS;
  }

  while (Cur < End) {
    UINT64  DescEnd;
    UINT64  ChunkEnd;
    UINT64  ChunkSize;

    Status = gDS->GetMemorySpaceDescriptor (Cur, &Desc);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    DescEnd   = (Desc.Length > (MAX_UINT64 - Desc.BaseAddress)) ? End : (Desc.BaseAddress + Desc.Length);
    ChunkEnd  = (DescEnd < End) ? DescEnd : End;
    if (ChunkEnd <= Cur) {
      return EFI_DEVICE_ERROR;
    }
    ChunkSize = ChunkEnd - Cur;

    if (Desc.GcdMemoryType == EfiGcdMemoryTypeNonExistent) {
      Status = Cpu->SetMemoryAttributes (Cpu, Cur, ChunkSize, Attr);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      Status = gDS->AddMemorySpace (
                      EfiGcdMemoryTypeSystemMemory,
                      Cur,
                      ChunkSize,
                      EFI_MEMORY_UC | EFI_MEMORY_WC | EFI_MEMORY_WT | EFI_MEMORY_WB |
                      EFI_MEMORY_RP | EFI_MEMORY_XP | EFI_MEMORY_RO
                      );
      if (EFI_ERROR (Status)) {
        return Status;
      }
      Status = gDS->GetMemorySpaceDescriptor (Cur, &Desc);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      if ((Desc.Capabilities & Attr) != Attr) {
        Status = gDS->SetMemorySpaceCapabilities (Cur, ChunkSize, Desc.Capabilities | Attr);
        if (EFI_ERROR (Status)) {
          return Status;
        }
      }
      Status = gDS->SetMemorySpaceAttributes (Cur, ChunkSize, Attr);
      if (EFI_ERROR (Status)) {
        return Status;
      }
    }

    Cur = ChunkEnd;
  }

  return EFI_SUCCESS;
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
  CONST UINT64           Mem0Base = 0x00200000ULL;
  CONST UINT64           Mem0End  = 0x08400000ULL;
  CONST UINT64           Mem1Base = 0x08E00000ULL;
  CONST UINT64           Mem1End  = 0xFC000000ULL;
  UINT64                 LogoBase;
  UINT64                 LogoSize;
  UINT64                 LogoEnd;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  LogoBase = RK3562_DRM_LOGO_LIVE_BASE & ~((UINT64)RUNTIME_PAGE_ALLOCATION_GRANULARITY - 1ULL);
  LogoSize = ((UINT64)RK3562_DRM_LOGO_LIVE_SIZE + (RK3562_DRM_LOGO_LIVE_BASE - LogoBase) +
              ((UINT64)RUNTIME_PAGE_ALLOCATION_GRANULARITY - 1ULL)) &
             ~((UINT64)RUNTIME_PAGE_ALLOCATION_GRANULARITY - 1ULL);

  Fdt = NULL;
  if (EFI_ERROR (EfiGetSystemConfigurationTable (&gFdtTableGuid, &Fdt)) || (Fdt == NULL)) {
    Hob = GetFirstGuidHob (&gFdtHobGuid);
    if ((Hob != NULL) && (GET_GUID_HOB_DATA_SIZE (Hob) >= sizeof (UINT64))) {
      UINT64  FdtAddr = 0ULL;
      CopyMem (&FdtAddr, GET_GUID_HOB_DATA (Hob), sizeof (FdtAddr));
      Fdt = (VOID *)(UINTN)FdtAddr;
    }
  }

  if ((Fdt != NULL) && (fdt_check_header (Fdt) == 0)) {
    INT32       Node   = fdt_path_offset (Fdt, RK3562_FDT_DRM_LOGO_PATH);
    INT32       Parent = (Node >= 0) ? fdt_parent_offset (Fdt, Node) : -1;
    INT32       AddrC  = (Parent >= 0) ? fdt_address_cells (Fdt, Parent) : 2;
    INT32       SizeC  = (Parent >= 0) ? fdt_size_cells (Fdt, Parent) : 2;
    INT32       Len    = 0;
    CONST VOID  *Reg;
    if (Node >= 0) {
      Reg = fdt_getprop (Fdt, Node, "reg", &Len);
      if (Reg != NULL) {
        UINT64  B = 0;
        UINT64  S = 0;
        if ((AddrC == 2) && (SizeC == 2) && (Len >= (INT32)(2 * sizeof (UINT64)))) {
          UINT64  Raw64[2];
          CopyMem (Raw64, Reg, sizeof (Raw64));
          B = SwapBytes64 (Raw64[0]);
          S = SwapBytes64 (Raw64[1]);
        } else if ((AddrC == 1) && (SizeC == 1) && (Len >= (INT32)(2 * sizeof (UINT32)))) {
          UINT32  Raw32[2];
          CopyMem (Raw32, Reg, sizeof (Raw32));
          B = (UINT64)SwapBytes32 (Raw32[0]);
          S = (UINT64)SwapBytes32 (Raw32[1]);
        }
        if ((B != 0ULL) && (S != 0ULL)) {
          CONST UINT64  AlignMask   = (UINT64)RUNTIME_PAGE_ALLOCATION_GRANULARITY - 1ULL;
          UINT64        AlignedBase = B & ~AlignMask;
          UINT64        Lead        = B - AlignedBase;
          if ((S <= (MAX_UINT64 - Lead)) && ((S + Lead) <= (MAX_UINT64 - AlignMask))) {
            UINT64  AlignedSize = (S + Lead + AlignMask) & ~AlignMask;
            if ((AlignedSize != 0ULL) && (AlignedSize <= (MAX_UINT64 - AlignedBase))) {
              UINT64   AlignedEnd = AlignedBase + AlignedSize;
              BOOLEAN  InMem0     = (AlignedBase >= Mem0Base) && (AlignedEnd <= Mem0End);
              BOOLEAN  InMem1     = (AlignedBase >= Mem1Base) && (AlignedEnd <= Mem1End);
              if (InMem0 || InMem1) {
                LogoBase = AlignedBase;
                LogoSize = AlignedSize;
              } else {
                DEBUG ((DEBUG_WARN, "Rk3562HighMemDxe: ignoring out-of-DRAM FDT drm-logo [0x%lx, 0x%lx)\n", AlignedBase, AlignedEnd));
              }
            }
          }
        }
      }
    }
  }

  LogoEnd = LogoBase + LogoSize;

  /* Carve out any portion of drm-logo overlapping MEM1 (full or partial overlap),
   * and reserve any portion located outside MEM1 (e.g. inside MEM0).
   * Always log errors without skipping gEdkiiPlatformHasAcpiGuid so GOP, ACPI, and storage never deadlock. */
  {
    UINT64  CarveStart = (LogoBase > Mem1Base) ? LogoBase : Mem1Base;
    UINT64  CarveEnd   = (LogoEnd < Mem1End) ? LogoEnd : Mem1End;
    if (CarveStart < CarveEnd) {
      /* Publish both non-framebuffer MEM1 halves first so DXE Core always has
       * non-framebuffer EfiConventionalMemory available for any MMU page-table split. */
      Status = AddRamRange (Cpu, Mem1Base, CarveStart - Mem1Base, FALSE);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "Rk3562HighMemDxe: AddRamRange(0x%lx, 0x%lx, 0) failed: %r\n", Mem1Base, CarveStart - Mem1Base, Status));
      }
      Status = AddRamRange (Cpu, CarveEnd, Mem1End - CarveEnd, FALSE);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "Rk3562HighMemDxe: AddRamRange(0x%lx, 0x%lx, 0) failed: %r\n", CarveEnd, Mem1End - CarveEnd, Status));
      }
      Status = AddRamRange (Cpu, CarveStart, CarveEnd - CarveStart, TRUE);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "Rk3562HighMemDxe: AddRamRange(0x%lx, 0x%lx, 1) failed: %r\n", CarveStart, CarveEnd - CarveStart, Status));
      }
      if (LogoBase < CarveStart) {
        Status = AddRamRange (Cpu, LogoBase, CarveStart - LogoBase, TRUE);
        if (EFI_ERROR (Status)) {
          DEBUG ((DEBUG_ERROR, "Rk3562HighMemDxe: AddRamRange(0x%lx, 0x%lx, 1) failed: %r\n", LogoBase, CarveStart - LogoBase, Status));
        }
      }
      if (LogoEnd > CarveEnd) {
        Status = AddRamRange (Cpu, CarveEnd, LogoEnd - CarveEnd, TRUE);
        if (EFI_ERROR (Status)) {
          DEBUG ((DEBUG_ERROR, "Rk3562HighMemDxe: AddRamRange(0x%lx, 0x%lx, 1) failed: %r\n", CarveEnd, LogoEnd - CarveEnd, Status));
        }
      }
    } else {
      Status = AddRamRange (Cpu, Mem1Base, Mem1End - Mem1Base, FALSE);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "Rk3562HighMemDxe: AddRamRange(0x%lx, 0x%lx, 0) failed: %r\n", Mem1Base, Mem1End - Mem1Base, Status));
      }
      Status = AddRamRange (Cpu, LogoBase, LogoSize, TRUE);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "Rk3562HighMemDxe: AddRamRange(0x%lx, 0x%lx, 1) failed: %r\n", LogoBase, LogoSize, Status));
      }
    }
  }

  /* Signal PlatformHasAcpi so AcpiTableDxe, FdtDrmLogoGopDxe, and Rk3562AcpiDxe dispatch unconditionally. */
  {
    EFI_HANDLE  AcpiHandle = NULL;
    Status = gBS->InstallProtocolInterface (
                    &AcpiHandle,
                    &gEdkiiPlatformHasAcpiGuid,
                    EFI_NATIVE_INTERFACE,
                    NULL
                    );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Rk3562HighMemDxe: InstallProtocolInterface(PlatformHasAcpi) failed: %r\n", Status));
      return Status;
    }
  }

  return EFI_SUCCESS;
}
