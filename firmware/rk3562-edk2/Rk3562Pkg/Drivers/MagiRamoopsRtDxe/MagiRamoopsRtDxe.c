/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * MagiRamoopsRtDxe: UEFI Runtime Services telemetry bridge for RK3562 (DOOGEE U10).
 *
 * Hooks gRT->SetVariable() so Windows user-mode tools (via kernel32!SetFirmwareEnvironmentVariableA)
 * can stream UTF-8 diagnostics directly into Linux pstore console-ramoops-0 (0x00138000)
 * without depending on any Windows storage or GPU driver.
 */

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Guid/EventGroup.h>

/* 64 KB-aligned runtime MMIO window strictly inside Android console-ramoops-0 (0x00140000..0x001C0000).
 * Dedicated 124 KB telemetry ring at 0x00190000..0x001B0000 (disjoint from KLOG@0x00180000 and DBGC@0x001B8000). */
#define MAGI_RAMOOPS_MAP_BASE   0x00190000ULL
#define MAGI_RAMOOPS_MAP_SIZE   0x00020000ULL
#define MAGI_RAMOOPS_BUF_OFF    0x00000000U
#define MAGI_RAMOOPS_DATA_LIMIT 0x0001F000U
#define MAGI_PRAM_SIG           0x474C474DU /* "MGLG" */

/* {4D414749-0000-0000-0000-000000000001} */
STATIC CONST EFI_GUID  mMagiLogGuid = {
  0x4D414749U, 0x0000U, 0x0000U, { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 }
};

typedef struct {
  UINT32  Sig;
  UINT32  Start;
  UINT32  Size;
  UINT8   Data[1];
} MAGI_PRAM_BUFFER;

STATIC EFI_SET_VARIABLE  mOrigSetVariable = NULL;
STATIC volatile UINT8    *mRamoopsMapBase = (volatile UINT8 *)(UINTN)MAGI_RAMOOPS_MAP_BASE;

STATIC
EFI_STATUS
MagiRamoopsAppendRaw (
  IN CONST UINT8  *Src,
  IN UINTN        DataSize
  )
{
  volatile MAGI_PRAM_BUFFER  *Buf;
  UINTN                      Idx;
  BOOLEAN                    AtRuntime;
  EFI_TPL                    OldTpl;

  if (mRamoopsMapBase == NULL) {
    return EFI_DEVICE_ERROR;
  }
  if ((Src == NULL) || (DataSize == 0U) || (DataSize > 4096U)) {
    return EFI_INVALID_PARAMETER;
  }

  AtRuntime = EfiAtRuntime ();
  OldTpl    = TPL_APPLICATION;
  if (!AtRuntime) {
    OldTpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);
  }

  Buf = (volatile MAGI_PRAM_BUFFER *)(mRamoopsMapBase + MAGI_RAMOOPS_BUF_OFF);
  if ((Buf->Sig != MAGI_PRAM_SIG) ||
      (Buf->Start > MAGI_RAMOOPS_DATA_LIMIT) ||
      (Buf->Size > MAGI_RAMOOPS_DATA_LIMIT) ||
      (Buf->Start > Buf->Size)) {
    Buf->Sig   = MAGI_PRAM_SIG;
    Buf->Start = 0U;
    Buf->Size  = 0U;
  }
  for (Idx = 0U; Idx < DataSize; Idx++) {
    UINT32  Pos = Buf->Start;
    if (Pos >= MAGI_RAMOOPS_DATA_LIMIT) {
      Pos = 0U;
    }
    Buf->Data[Pos] = Src[Idx];
    Pos++;
    if (Pos >= MAGI_RAMOOPS_DATA_LIMIT) {
      Pos       = 0U;
      Buf->Size = MAGI_RAMOOPS_DATA_LIMIT;
    } else if (Buf->Size < Pos) {
      Buf->Size = Pos;
    }
    Buf->Start = Pos;
  }

  if (!AtRuntime) {
    gBS->RestoreTPL (OldTpl);
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
MagiRamoopsClear (
  VOID
  )
{
  volatile MAGI_PRAM_BUFFER  *Buf;
  BOOLEAN                    AtRuntime;
  EFI_TPL                    OldTpl;
  BOOLEAN                    HadData;

  if (mRamoopsMapBase == NULL) {
    return EFI_DEVICE_ERROR;
  }

  AtRuntime = EfiAtRuntime ();
  OldTpl    = TPL_APPLICATION;
  if (!AtRuntime) {
    OldTpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);
  }

  Buf     = (volatile MAGI_PRAM_BUFFER *)(mRamoopsMapBase + MAGI_RAMOOPS_BUF_OFF);
  HadData = (Buf->Sig == MAGI_PRAM_SIG) &&
            (Buf->Start <= MAGI_RAMOOPS_DATA_LIMIT) &&
            (Buf->Size <= MAGI_RAMOOPS_DATA_LIMIT) &&
            (Buf->Start <= Buf->Size) &&
            (Buf->Size > 0U);
  Buf->Sig   = MAGI_PRAM_SIG;
  Buf->Start = 0U;
  Buf->Size  = 0U;

  if (!AtRuntime) {
    gBS->RestoreTPL (OldTpl);
  }
  return HadData ? EFI_SUCCESS : EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
EFIAPI
MagiRtSetVariable (
  IN CHAR16    *VariableName,
  IN EFI_GUID  *VendorGuid,
  IN UINT32    Attributes,
  IN UINTN     DataSize,
  IN VOID      *Data
  )
{
  BOOLEAN  MatchName = FALSE;

  if ((VariableName == NULL) || (VariableName[0] == L'\0') || (VendorGuid == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((VariableName[0] == L'M') && (VariableName[1] == L'a') && (VariableName[2] == L'g') &&
      (VariableName[3] == L'i') && (VariableName[4] == L'L') && (VariableName[5] == L'o') &&
      (VariableName[6] == L'g') && (VariableName[7] == L'\0')) {
    MatchName = TRUE;
  }

  if (MatchName && CompareGuid (VendorGuid, &mMagiLogGuid)) {
    CONST UINT32  AllowedAttr = EFI_VARIABLE_NON_VOLATILE |
                                EFI_VARIABLE_BOOTSERVICE_ACCESS |
                                EFI_VARIABLE_RUNTIME_ACCESS |
                                EFI_VARIABLE_APPEND_WRITE;

    /* UEFI 2.7 §8.2: reject invalid parameters/attributes BEFORE any state mutation. */
    if ((DataSize != 0U) && (Data == NULL)) {
      return EFI_INVALID_PARAMETER;
    }
    if ((Attributes & ~AllowedAttr) != 0U) {
      return EFI_INVALID_PARAMETER;
    }
    if (Attributes != 0U) {
      if ((Attributes & EFI_VARIABLE_BOOTSERVICE_ACCESS) == 0U) {
        return EFI_INVALID_PARAMETER;
      }
      if (EfiAtRuntime () &&
          (((Attributes & EFI_VARIABLE_RUNTIME_ACCESS) == 0U) ||
           ((Attributes & EFI_VARIABLE_NON_VOLATILE) == 0U))) {
        return EFI_INVALID_PARAMETER;
      }
    }
    /* UEFI 2.7 §8.2: 0-byte append write is a non-destructive no-op. */
    if ((DataSize == 0U) && ((Attributes & EFI_VARIABLE_APPEND_WRITE) != 0U)) {
      return EFI_SUCCESS;
    }
    if ((DataSize == 0U) || (Attributes == 0U)) {
      return MagiRamoopsClear ();
    }
    return MagiRamoopsAppendRaw ((CONST UINT8 *)Data, DataSize);
  }

  if (mOrigSetVariable != NULL) {
    return mOrigSetVariable (VariableName, VendorGuid, Attributes, DataSize, Data);
  }
  return EFI_UNSUPPORTED;
}

STATIC
VOID
EFIAPI
MagiRamoopsVirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS  Status;

  (VOID)Event;
  (VOID)Context;
  if (mRamoopsMapBase != NULL) {
    Status = EfiConvertPointer (0x0, (VOID **)&mRamoopsMapBase);
    if (EFI_ERROR (Status)) {
      /* Fail closed: never dereference an unconverted physical address at OS runtime. */
      mRamoopsMapBase = NULL;
    }
  }
  if (mOrigSetVariable != NULL) {
    Status = EfiConvertPointer (0x0, (VOID **)&mOrigSetVariable);
    if (EFI_ERROR (Status)) {
      mOrigSetVariable = NULL;
    }
  }
}

EFI_STATUS
EFIAPI
MagiRamoopsRtInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                       Status;
  EFI_EVENT                        VirtualEvent;
  EFI_TPL                          OldTpl;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Desc;
  CONST UINT64                     ReqAttr = EFI_MEMORY_UC | EFI_MEMORY_RUNTIME | EFI_MEMORY_XP;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  mRamoopsMapBase = (volatile UINT8 *)(UINTN)MAGI_RAMOOPS_MAP_BASE;

  /* Create VirtualAddressChange event BEFORE marking GCD pages EFI_MEMORY_RUNTIME so failure never leaks runtime attrs. */
  VirtualEvent = NULL;
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  MagiRamoopsVirtualAddressChange,
                  NULL,
                  &gEfiEventVirtualAddressChangeGuid,
                  &VirtualEvent
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  /* Pass 1: verify every GCD descriptor in [0x00190000, 0x001B0000) is 4 KiB page-aligned
   * and NonExistent or MMIO before mutating anything. Window is 128 KiB (at most 32 4-KiB chunks). */
  {
    UINT64  Cur = MAGI_RAMOOPS_MAP_BASE;
    UINT64  End = MAGI_RAMOOPS_MAP_BASE + MAGI_RAMOOPS_MAP_SIZE;
    UINTN   ChunkCount = 0U;
    while (Cur < End) {
      UINT64  DescEnd;
      UINT64  ChunkEnd;
      UINT64  ChunkSize;

      Status = gDS->GetMemorySpaceDescriptor (Cur, &Desc);
      if (EFI_ERROR (Status)) {
        gBS->CloseEvent (VirtualEvent);
        return Status;
      }
      DescEnd  = Desc.BaseAddress + Desc.Length;
      ChunkEnd = (DescEnd < End) ? DescEnd : End;
      if (ChunkEnd <= Cur) {
        gBS->CloseEvent (VirtualEvent);
        return EFI_DEVICE_ERROR;
      }
      ChunkSize = ChunkEnd - Cur;
      if (((Cur | ChunkSize) & EFI_PAGE_MASK) != 0ULL) {
        gBS->CloseEvent (VirtualEvent);
        return EFI_INVALID_PARAMETER;
      }
      if ((Desc.GcdMemoryType != EfiGcdMemoryTypeNonExistent) &&
          (Desc.GcdMemoryType != EfiGcdMemoryTypeMemoryMappedIo)) {
        gBS->CloseEvent (VirtualEvent);
        return EFI_ACCESS_DENIED;
      }
      ChunkCount++;
      if (ChunkCount > 32U) {
        gBS->CloseEvent (VirtualEvent);
        return EFI_OUT_OF_RESOURCES;
      }
      Cur = ChunkEnd;
    }
  }

  /* Pass 2a: add missing MMIO spaces and widen MMIO capabilities (zero Attributes mutated yet).
   * Pass 2b: apply ReqAttr atomically across the entire window via one SetMemorySpaceAttributes()
   * call; on any error, roll back Pass 2a with zero stale EFI_MEMORY_RUNTIME or UC/XP attributes. */
  {
    typedef struct {
      UINT64   Base;
      UINT64   Size;
      UINT64   OrigCaps;
      BOOLEAN  WasAdded;
      BOOLEAN  CapsChanged;
    } MAGI_GCD_UNDO;

    MAGI_GCD_UNDO  Undo[32];
    UINTN          UndoCount = 0U;
    UINT64         Cur       = MAGI_RAMOOPS_MAP_BASE;
    UINT64         End       = MAGI_RAMOOPS_MAP_BASE + MAGI_RAMOOPS_MAP_SIZE;
    EFI_STATUS     FailSt    = EFI_SUCCESS;

    while (Cur < End) {
      UINT64  DescEnd;
      UINT64  ChunkEnd;
      UINT64  ChunkSize;

      Status = gDS->GetMemorySpaceDescriptor (Cur, &Desc);
      if (EFI_ERROR (Status)) {
        FailSt = Status;
        break;
      }
      DescEnd   = Desc.BaseAddress + Desc.Length;
      ChunkEnd  = (DescEnd < End) ? DescEnd : End;
      if ((ChunkEnd <= Cur) || (UndoCount >= 32U)) {
        FailSt = EFI_DEVICE_ERROR;
        break;
      }
      ChunkSize = ChunkEnd - Cur;

      Undo[UndoCount].Base        = Cur;
      Undo[UndoCount].Size        = ChunkSize;
      Undo[UndoCount].OrigCaps    = Desc.Capabilities;
      Undo[UndoCount].WasAdded    = FALSE;
      Undo[UndoCount].CapsChanged = FALSE;

      if (Desc.GcdMemoryType == EfiGcdMemoryTypeNonExistent) {
        Status = gDS->AddMemorySpace (
                        EfiGcdMemoryTypeMemoryMappedIo,
                        Cur,
                        ChunkSize,
                        ReqAttr
                        );
        if (EFI_ERROR (Status)) {
          FailSt = Status;
          break;
        }
        Undo[UndoCount].WasAdded = TRUE;
        UndoCount++;
      } else if ((Desc.Capabilities & ReqAttr) != ReqAttr) {
        Status = gDS->SetMemorySpaceCapabilities (Cur, ChunkSize, Desc.Capabilities | ReqAttr);
        if (EFI_ERROR (Status)) {
          FailSt = Status;
          break;
        }
        Undo[UndoCount].CapsChanged = TRUE;
        UndoCount++;
      }

      Cur = ChunkEnd;
    }

    if (!EFI_ERROR (FailSt)) {
      /* Pass 2b: single atomic SetMemorySpaceAttributes across the full 128 KiB window. */
      FailSt = gDS->SetMemorySpaceAttributes (
                      MAGI_RAMOOPS_MAP_BASE,
                      MAGI_RAMOOPS_MAP_SIZE,
                      ReqAttr
                      );
    }

    if (EFI_ERROR (FailSt)) {
      while (UndoCount > 0U) {
        UndoCount--;
        if (Undo[UndoCount].WasAdded) {
          (VOID)gDS->RemoveMemorySpace (Undo[UndoCount].Base, Undo[UndoCount].Size);
        } else if (Undo[UndoCount].CapsChanged) {
          (VOID)gDS->SetMemorySpaceCapabilities (Undo[UndoCount].Base, Undo[UndoCount].Size, Undo[UndoCount].OrigCaps);
        }
      }
      gBS->CloseEvent (VirtualEvent);
      return FailSt;
    }
  }

  /* Preserve valid existing MGLG ring telemetry across one-shot reboots; only initialize if corrupt/absent. */
  {
    volatile MAGI_PRAM_BUFFER  *Buf = (volatile MAGI_PRAM_BUFFER *)(mRamoopsMapBase + MAGI_RAMOOPS_BUF_OFF);
    if ((Buf->Sig != MAGI_PRAM_SIG) ||
        (Buf->Start > MAGI_RAMOOPS_DATA_LIMIT) ||
        (Buf->Size > MAGI_RAMOOPS_DATA_LIMIT) ||
        (Buf->Start > Buf->Size)) {
      Buf->Sig   = MAGI_PRAM_SIG;
      Buf->Start = 0U;
      Buf->Size  = 0U;
    }
  }

  OldTpl           = gBS->RaiseTPL (TPL_HIGH_LEVEL);
  mOrigSetVariable = gRT->SetVariable;
  gRT->SetVariable = MagiRtSetVariable;
  gRT->Hdr.CRC32   = 0U;
  gBS->CalculateCrc32 (&gRT->Hdr, gRT->Hdr.HeaderSize, &gRT->Hdr.CRC32);
  gBS->RestoreTPL (OldTpl);

  return EFI_SUCCESS;
}
