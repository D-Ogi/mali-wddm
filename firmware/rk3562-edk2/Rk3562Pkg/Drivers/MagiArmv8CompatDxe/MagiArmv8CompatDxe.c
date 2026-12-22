/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * MagiArmv8CompatDxe: UEFI ExitBootServices compatibility layer for ARMv8.0 Cortex-A53.
 *
 * On ARMv8.2+ CPUs (ID_AA64ISAR0_EL1.Atomic >= 2 && ID_AA64ISAR1_EL1.LRCPC >= 1),
 * exits immediately with zero overhead so RK3566/RK3568/RK3588 boards run natively.
 *
 * On ARMv8.0 CPUs (such as RK3562 Cortex-A53 in DOOGEE U10 or QEMU -cpu cortex-a53),
 * wraps gBS->ExitBootServices to locate the Windows ARM64 kernel (ntoskrnl.exe)
 * loaded in EfiLoaderCode/EfiLoaderData, install MagiLseStub into the trailing
 * zero-filled .text page slack, and hook KiArm64ExceptionVectors +0x000 (EL1 Sync)
 * and the EL0 non-SVC handler so ARMv8.1 LSE atomics + ARMv8.3 LDAPR + ARMv8.4
 * RCPC2 instructions execute transparently across kernel, drivers, and user mode.
 */

#include <Uefi.h>
#include <IndustryStandard/PeImage.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/Cpu.h>

extern UINT8   MagiLseStubStart[];
extern UINT8   MagiLseStubEnd[];
extern UINT8   MagiEl1EntrySym[];
extern UINT8   MagiEl1OrigJumpSym[];
extern UINT8   MagiEl1hEntrySym[];
extern UINT8   MagiEl1hOrigJumpSym[];
extern UINT8   MagiEl0EntrySym[];
extern UINT8   MagiEl0OrigJumpSym[];

extern UINT64  EFIAPI MagiReadIsar0El1 (VOID);
extern UINT64  EFIAPI MagiReadIsar1El1 (VOID);

STATIC EFI_EXIT_BOOT_SERVICES  mOrigExitBootServices = NULL;
STATIC BOOLEAN                 mPatchedNtos          = FALSE;
STATIC BOOLEAN                 mPatchedWinload       = FALSE;
STATIC UINT8                   mMemMapBuf[65536];

STATIC EFI_GUID  mMagiArmv8CompatGuardGuid = {
  0x4D414749, 0x3562, 0x4156, { 0x80, 0x81, 0x83, 0x84, 0x43, 0x4F, 0x4D, 0x50 }
};

STATIC
UINT32
EncodeArm64Branch (
  IN UINTN  FromAddr,
  IN UINTN  ToAddr
  )
{
  INT64  Delta;
  INT64  Imm26;

  Delta = (INT64)ToAddr - (INT64)FromAddr;
  if (((Delta & 3) != 0) || (Delta < -(1LL << 27)) || (Delta >= (1LL << 27))) {
    return 0;
  }
  Imm26 = (Delta >> 2) & 0x03FFFFFFLL;
  return 0x14000000U | (UINT32)Imm26;
}

STATIC
BOOLEAN
IsAllZero (
  IN CONST UINT8  *Buf,
  IN UINTN        Len
  )
{
  UINTN  i;

  for (i = 0; i < Len; i++) {
    if (Buf[i] != 0) {
      return FALSE;
    }
  }
  return TRUE;
}

STATIC
BOOLEAN
TryPatchNtoskrnlAt (
  IN UINTN  ImageBase,
  IN UINTN  RegionEnd
  )
{
  EFI_IMAGE_DOS_HEADER                *Dos;
  EFI_IMAGE_NT_HEADERS64              *Nt;
  EFI_IMAGE_SECTION_HEADER            *Sec;
  UINT16                              NumSec;
  UINT32                              ImgSize;
  UINT32                              TextVa;
  UINT32                              TextVsz;
  UINT32                              TextSlackVa;
  UINTN                               StubSize;
  UINTN                               Off;
  UINTN                               El1VecAddr;
  UINTN                               El0NonSvcAddr;
  UINTN                               DstStub;
  UINTN                               El1EntryOff;
  UINTN                               El1JumpOff;
  UINTN                               El0EntryOff;
  UINTN                               El0JumpOff;
  UINT32                              InsnBEl1;
  UINT32                              InsnBEl0;
  UINT32                              InsnOrigEl1;
  UINT32                              InsnOrigEl0;
  UINT16                              i;
  BOOLEAN                             HasPageLk;

  if (ImageBase + 0x1000 > RegionEnd) {
    return FALSE;
  }

  Dos = (EFI_IMAGE_DOS_HEADER *)ImageBase;
  if ((Dos->e_magic != EFI_IMAGE_DOS_SIGNATURE) || (Dos->e_lfanew < 0x40) || (Dos->e_lfanew > 0x400)) {
    return FALSE;
  }

  Nt = (EFI_IMAGE_NT_HEADERS64 *)(ImageBase + (UINTN)Dos->e_lfanew);
  if ((Nt->Signature != EFI_IMAGE_NT_SIGNATURE) ||
      (Nt->FileHeader.Machine != IMAGE_FILE_MACHINE_ARM64) ||
      (Nt->OptionalHeader.Magic != EFI_IMAGE_NT_OPTIONAL_HDR64_MAGIC)) {
    return FALSE;
  }

  ImgSize = Nt->OptionalHeader.SizeOfImage;
  if ((ImgSize < 0x00400000U) || (ImgSize > 0x04000000U)) {
    return FALSE;
  }
  if ((ImageBase + (UINTN)ImgSize) > RegionEnd) {
    return FALSE;
  }

  NumSec    = Nt->FileHeader.NumberOfSections;
  Sec       = (EFI_IMAGE_SECTION_HEADER *)((UINT8 *)&Nt->OptionalHeader + Nt->FileHeader.SizeOfOptionalHeader);
  TextVa    = 0;
  TextVsz   = 0;
  HasPageLk = FALSE;

  for (i = 0; i < NumSec; i++) {
    if (CompareMem (Sec[i].Name, ".text\0\0", 6) == 0) {
      TextVa  = Sec[i].VirtualAddress;
      TextVsz = Sec[i].Misc.VirtualSize;
    } else if (CompareMem (Sec[i].Name, "PAGELK\0", 7) == 0) {
      HasPageLk = TRUE;
    }
  }

  if (!HasPageLk || (TextVa == 0) || (TextVsz < 0x100000U)) {
    return FALSE;
  }

  /* Verify export directory name contains "ntoskrnl.exe" if present. */
  if (Nt->OptionalHeader.NumberOfRvaAndSizes > EFI_IMAGE_DIRECTORY_ENTRY_EXPORT) {
    UINT32  ExpRva = Nt->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
    if ((ExpRva != 0) && (ExpRva + sizeof (EFI_IMAGE_EXPORT_DIRECTORY) < ImgSize)) {
      EFI_IMAGE_EXPORT_DIRECTORY  *Exp = (EFI_IMAGE_EXPORT_DIRECTORY *)(ImageBase + ExpRva);
      if ((Exp->Name != 0) && (Exp->Name + 12 < ImgSize)) {
        CONST CHAR8  *DllName = (CONST CHAR8 *)(ImageBase + Exp->Name);
        if (AsciiStriCmp (DllName, "ntoskrnl.exe") != 0) {
          return FALSE;
        }
      }
    }
  }

  StubSize = (UINTN)(MagiLseStubEnd - MagiLseStubStart);

  /*
   * Find KiArm64ExceptionVectors (0x800-aligned in .text):
   *   +0x000: 0xD5384112 (mrs x18, SP_EL0)
   *   +0x080: 0xD5384112 (mrs x18, SP_EL0)
   *   +0x408: 0xD5385212 (mrs x18, ESR_EL1)
   *   +0x40C: 0xD35AFE5E (lsr x30, x18, #26)
   *   +0x410: 0xF10057DF (cmp x30, #0x15)
   *   +0x414: b.ne <El0NonSvc>  (opcode & 0xFF00001F == 0x54000001)
   */
  El1VecAddr    = 0;
  El0NonSvcAddr = 0;

  for (Off = (TextVa + 0x7FFU) & ~0x7FFU; Off + 0x800U <= TextVa + TextVsz; Off += 0x800U) {
    UINT32  *V = (UINT32 *)(ImageBase + Off);
    if ((V[0] == 0xD5384112U) &&
        (V[0x80 / 4] == 0xD5384112U) &&
        (V[0x408 / 4] == 0xD5385212U) &&
        (V[0x40C / 4] == 0xD35AFE5EU) &&
        (V[0x410 / 4] == 0xF10057DFU) &&
        ((V[0x414 / 4] & 0xFF00001FU) == 0x54000001U)) {
      INT32  Imm19 = (INT32)((V[0x414 / 4] >> 5) & 0x7FFFFU);
      if ((Imm19 & 0x40000) != 0) {
        Imm19 |= (INT32)0xFFF80000U;
      }
      UINTN  Target = (ImageBase + Off + 0x414U) + ((INT64)Imm19 << 2);
      if ((Target >= ImageBase + TextVa) && (Target + 8 <= ImageBase + TextVa + TextVsz)) {
        UINT32  FirstEl0 = *(UINT32 *)Target;
        if (FirstEl0 == 0xD538D092U) { /* mrs x18, TPIDR_EL1 */
          El1VecAddr    = ImageBase + Off;
          El0NonSvcAddr = Target;
          break;
        }
      }
    }
  }

  if ((El1VecAddr == 0) || (El0NonSvcAddr == 0)) {
    DEBUG ((DEBUG_WARN, "MagiArmv8Compat: ntoskrnl@0x%lx vector signature not found\n", (UINT64)ImageBase));
    return FALSE;
  }

  /* Locate zero-filled trailing page slack at end of .text (non-paged, RX in kernel VA). */
  TextSlackVa = (TextVa + TextVsz + 15U) & ~15U;
  if (((TextSlackVa + StubSize) > ((TextVa + TextVsz + 0xFFFU) & ~0xFFFU)) ||
      !IsAllZero ((CONST UINT8 *)(ImageBase + TextSlackVa), StubSize)) {
    /* Fallback: check zero-filled slack ONLY in non-paged, non-discardable RX sections within +/- 120 MB. */
    TextSlackVa = 0;
    for (i = 0; i < NumSec; i++) {
      if (((Sec[i].Characteristics & EFI_IMAGE_SCN_MEM_EXECUTE) == 0) ||
          ((Sec[i].Characteristics & EFI_IMAGE_SCN_MEM_NOT_PAGED) == 0) ||
          ((Sec[i].Characteristics & EFI_IMAGE_SCN_MEM_DISCARDABLE) != 0)) {
        continue;
      }
      UINT32  Cand = (Sec[i].VirtualAddress + Sec[i].Misc.VirtualSize + 15U) & ~15U;
      UINT32  End  = (Sec[i].VirtualAddress + Sec[i].Misc.VirtualSize + 0xFFFU) & ~0xFFFU;
      if ((Cand + StubSize <= End) &&
          (End <= ImgSize) &&
          IsAllZero ((CONST UINT8 *)(ImageBase + Cand), StubSize)) {
        TextSlackVa = Cand;
        break;
      }
    }
    if (TextSlackVa == 0) {
      DEBUG ((DEBUG_WARN, "MagiArmv8Compat: no executable slack space for %u-byte stub\n", (UINT32)StubSize));
      return FALSE;
    }
  }

  DstStub     = ImageBase + TextSlackVa;
  El1EntryOff = (UINTN)(MagiEl1EntrySym - MagiLseStubStart);
  El1JumpOff  = (UINTN)(MagiEl1OrigJumpSym - MagiLseStubStart);
  El0EntryOff = (UINTN)(MagiEl0EntrySym - MagiLseStubStart);
  El0JumpOff  = (UINTN)(MagiEl0OrigJumpSym - MagiLseStubStart);

  InsnBEl1    = EncodeArm64Branch (El1VecAddr, DstStub + El1EntryOff);
  InsnBEl0    = EncodeArm64Branch (El0NonSvcAddr, DstStub + El0EntryOff);
  InsnOrigEl1 = EncodeArm64Branch (DstStub + El1JumpOff, El1VecAddr + 4);
  InsnOrigEl0 = EncodeArm64Branch (DstStub + El0JumpOff, El0NonSvcAddr + 4);
  if ((InsnBEl1 == 0) || (InsnBEl0 == 0) || (InsnOrigEl1 == 0) || (InsnOrigEl0 == 0)) {
    return FALSE;
  }

  /* Ensure target pages are writable under UEFI page tables before patching. */
  {
    EFI_CPU_ARCH_PROTOCOL  *Cpu;
    if (!EFI_ERROR (gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu))) {
      Cpu->SetMemoryAttributes (Cpu, DstStub & ~0xFFFULL, EFI_PAGES_TO_SIZE (EFI_SIZE_TO_PAGES (StubSize + 0xFFFU)), 0);
      Cpu->SetMemoryAttributes (Cpu, El1VecAddr & ~0xFFFULL, 0x1000, 0);
      Cpu->SetMemoryAttributes (Cpu, El0NonSvcAddr & ~0xFFFULL, 0x1000, 0);
    }
  }

  CopyMem ((VOID *)DstStub, MagiLseStubStart, StubSize);
  *(UINT32 *)(DstStub + El1JumpOff) = InsnOrigEl1;
  *(UINT32 *)(DstStub + El0JumpOff) = InsnOrigEl0;
  *(UINT32 *)El1VecAddr             = InsnBEl1;
  *(UINT32 *)El0NonSvcAddr          = InsnBEl0;

  /* Clean D-cache to PoU and invalidate I-cache for all modified code pages. */
  InvalidateInstructionCacheRange ((VOID *)DstStub, StubSize);
  InvalidateInstructionCacheRange ((VOID *)El1VecAddr, 4);
  InvalidateInstructionCacheRange ((VOID *)El0NonSvcAddr, 4);

  DEBUG ((
    DEBUG_WARN,
    "MagiArmv8Compat: installed %uB ARMv8.1-8.4 stub @0x%lx (EL1=0x%lx EL0=0x%lx)\n",
    (UINT32)StubSize,
    (UINT64)DstStub,
    (UINT64)El1VecAddr,
    (UINT64)El0NonSvcAddr
    ));
  return TRUE;
}

STATIC
BOOLEAN
TryPatchWinloadAt (
  IN UINTN  ImageBase,
  IN UINTN  RegionEnd
  )
{
  EFI_IMAGE_DOS_HEADER      *Dos;
  EFI_IMAGE_NT_HEADERS64    *Nt;
  EFI_IMAGE_SECTION_HEADER  *Sec;
  UINT16                    NumSec;
  UINT32                    ImgSize;
  UINT32                    TextVa;
  UINT32                    TextVsz;
  UINT32                    SlackVa;
  UINTN                     StubSize;
  UINTN                     Off;
  UINTN                     VecBase;
  UINTN                     DstStub;
  UINTN                     El1hEntryOff;
  UINTN                     El1hJumpOff;
  UINTN                     El1EntryOff;
  UINTN                     El1JumpOff;
  UINT32                    InsnBEl1h;
  UINT32                    InsnBEl1;
  UINT16                    i;
  BOOLEAN                   HasTrans;

  if (ImageBase + 0x4000 > RegionEnd) {
    return FALSE;
  }

  Dos = (EFI_IMAGE_DOS_HEADER *)ImageBase;
  if ((Dos->e_magic != EFI_IMAGE_DOS_SIGNATURE) || (Dos->e_lfanew < 0x40) || (Dos->e_lfanew > 0x400)) {
    return FALSE;
  }

  Nt = (EFI_IMAGE_NT_HEADERS64 *)(ImageBase + (UINTN)Dos->e_lfanew);
  if ((Nt->Signature != EFI_IMAGE_NT_SIGNATURE) ||
      (Nt->FileHeader.Machine != IMAGE_FILE_MACHINE_ARM64) ||
      (Nt->OptionalHeader.Magic != EFI_IMAGE_NT_OPTIONAL_HDR64_MAGIC)) {
    return FALSE;
  }

  ImgSize = Nt->OptionalHeader.SizeOfImage;
  if ((ImgSize < 0x00100000U) || (ImgSize > 0x01000000U) || ((ImageBase + (UINTN)ImgSize) > RegionEnd)) {
    return FALSE;
  }

  NumSec   = Nt->FileHeader.NumberOfSections;
  Sec      = (EFI_IMAGE_SECTION_HEADER *)((UINT8 *)&Nt->OptionalHeader + Nt->FileHeader.SizeOfOptionalHeader);
  TextVa   = 0;
  TextVsz  = 0;
  SlackVa  = 0;
  HasTrans = FALSE;
  StubSize = (UINTN)(MagiLseStubEnd - MagiLseStubStart);

  for (i = 0; i < NumSec; i++) {
    if (CompareMem (Sec[i].Name, ".text\0\0", 6) == 0) {
      TextVa  = Sec[i].VirtualAddress;
      TextVsz = Sec[i].Misc.VirtualSize;
    } else if (CompareMem (Sec[i].Name, ".trans\0", 7) == 0) {
      UINT32  Cand = (Sec[i].VirtualAddress + Sec[i].Misc.VirtualSize + 15U) & ~15U;
      UINT32  End  = (Sec[i].VirtualAddress + Sec[i].Misc.VirtualSize + 0xFFFU) & ~0xFFFU;
      HasTrans = TRUE;
      if ((Cand + StubSize <= End) && (End <= ImgSize) &&
          IsAllZero ((CONST UINT8 *)(ImageBase + Cand), StubSize)) {
        SlackVa = Cand;
      }
    }
  }

  if (!HasTrans || (TextVa == 0) || (TextVsz < 0x4000U) || (SlackVa == 0)) {
    return FALSE;
  }

  /* Locate winload early exception table (0x800-aligned in .text where +0x000 and +0x200 are 0x14000000 `b .`). */
  VecBase = 0;
  for (Off = (TextVa + 0x7FFU) & ~0x7FFU; Off + 0x800U <= TextVa + 0x8000U; Off += 0x800U) {
    UINT32  *V = (UINT32 *)(ImageBase + Off);
    if ((V[0] == 0x14000000U) && (V[0x200 / 4] == 0x14000000U)) {
      VecBase = ImageBase + Off;
      break;
    }
  }
  if (VecBase == 0) {
    return FALSE;
  }

  DstStub      = ImageBase + SlackVa;
  El1hEntryOff = (UINTN)(MagiEl1hEntrySym - MagiLseStubStart);
  El1hJumpOff  = (UINTN)(MagiEl1hOrigJumpSym - MagiLseStubStart);
  El1EntryOff  = (UINTN)(MagiEl1EntrySym - MagiLseStubStart);
  El1JumpOff   = (UINTN)(MagiEl1OrigJumpSym - MagiLseStubStart);

  InsnBEl1h = EncodeArm64Branch (VecBase + 0x200U, DstStub + El1hEntryOff);
  InsnBEl1  = EncodeArm64Branch (VecBase + 0x000U, DstStub + El1EntryOff);
  if ((InsnBEl1h == 0) || (InsnBEl1 == 0)) {
    return FALSE;
  }

  {
    EFI_CPU_ARCH_PROTOCOL  *Cpu;
    if (!EFI_ERROR (gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu))) {
      Cpu->SetMemoryAttributes (Cpu, DstStub & ~0xFFFULL, EFI_PAGES_TO_SIZE (EFI_SIZE_TO_PAGES (StubSize + 0xFFFU)), 0);
      Cpu->SetMemoryAttributes (Cpu, VecBase & ~0xFFFULL, 0x1000, 0);
    }
  }

  CopyMem ((VOID *)DstStub, MagiLseStubStart, StubSize);
  /* Fallback for unknown non-LSE early trap spins in place just like winload's original `b .`. */
  *(UINT32 *)(DstStub + El1hJumpOff) = 0x14000000U;
  *(UINT32 *)(DstStub + El1JumpOff)  = 0x14000000U;
  *(UINT32 *)(VecBase + 0x200U)      = InsnBEl1h;
  *(UINT32 *)(VecBase + 0x000U)      = InsnBEl1;

  InvalidateInstructionCacheRange ((VOID *)DstStub, StubSize);
  InvalidateInstructionCacheRange ((VOID *)VecBase, 0x204U);

  DEBUG ((
    DEBUG_WARN,
    "MagiArmv8Compat: hooked winload early VBAR @0x%lx -> .trans stub @0x%lx\n",
    (UINT64)VecBase,
    (UINT64)DstStub
    ));
  return TRUE;
}

STATIC
VOID
ScanAndPatchWindowsKernel (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       MapSize;
  UINTN       MapKey;
  UINTN       DescSize;
  UINT32      DescVer;
  UINT8       *Ptr;
  UINT8       *End;

  MapSize = sizeof (mMemMapBuf);
  Status  = gBS->GetMemoryMap (&MapSize, (EFI_MEMORY_DESCRIPTOR *)mMemMapBuf, &MapKey, &DescSize, &DescVer);
  if (EFI_ERROR (Status)) {
    return;
  }

  Ptr = mMemMapBuf;
  End = Ptr + MapSize;
  while (Ptr < End) {
    EFI_MEMORY_DESCRIPTOR  *D = (EFI_MEMORY_DESCRIPTOR *)Ptr;
    if ((D->Type == EfiLoaderCode) || (D->Type == EfiLoaderData) || (D->Type >= 0x80000000U)) {
      UINTN  RegStart = (UINTN)D->PhysicalStart;
      UINTN  RegBytes = (UINTN)(D->NumberOfPages << EFI_PAGE_SHIFT);
      if (RegBytes >= 0x00100000U) {
        UINTN  Addr;
        for (Addr = RegStart; Addr + 0x00100000U <= RegStart + RegBytes; Addr += 0x1000U) {
          if ((*(UINT16 *)Addr) == EFI_IMAGE_DOS_SIGNATURE) {
            if (!mPatchedNtos && TryPatchNtoskrnlAt (Addr, RegStart + RegBytes)) {
              mPatchedNtos = TRUE;
            } else if (!mPatchedWinload && TryPatchWinloadAt (Addr, RegStart + RegBytes)) {
              mPatchedWinload = TRUE;
            }
            if (mPatchedNtos && mPatchedWinload) {
              return;
            }
          }
        }
      }
    }
    Ptr += DescSize;
  }
}

STATIC
EFI_STATUS
EFIAPI
MagiHookedExitBootServices (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN       MapKey
  )
{
  if (!mPatchedNtos || !mPatchedWinload) {
    ScanAndPatchWindowsKernel ();
  }

  return mOrigExitBootServices (ImageHandle, MapKey);
}

EFI_STATUS
EFIAPI
MagiArmv8CompatInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  UINT64      Isar0;
  UINT64      Isar1;
  UINT32      Atomic;
  UINT32      Lrcpc;
  VOID        *Existing;
  EFI_HANDLE  GuardHandle;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  Existing = NULL;
  if (!EFI_ERROR (gBS->LocateProtocol (&mMagiArmv8CompatGuardGuid, NULL, &Existing))) {
    DEBUG ((DEBUG_WARN, "MagiArmv8Compat: already armed; skipping duplicate load\n"));
    return EFI_SUCCESS;
  }

  Isar0  = MagiReadIsar0El1 ();
  Isar1  = MagiReadIsar1El1 ();
  Atomic = (UINT32)((Isar0 >> 20) & 0xFU);
  Lrcpc  = (UINT32)((Isar1 >> 20) & 0xFU);

  if ((Atomic >= 2U) && (Lrcpc >= 1U)) {
    DEBUG ((DEBUG_WARN, "MagiArmv8Compat: native LSE=%u LRCPC=%u detected; bypass\n", Atomic, Lrcpc));
    return EFI_SUCCESS;
  }

  GuardHandle = NULL;
  (VOID)gBS->InstallProtocolInterface (
               &GuardHandle,
               &mMagiArmv8CompatGuardGuid,
               EFI_NATIVE_INTERFACE,
               NULL
               );

  mOrigExitBootServices = gBS->ExitBootServices;
  gBS->ExitBootServices = MagiHookedExitBootServices;
  gBS->Hdr.CRC32        = 0;
  gBS->CalculateCrc32 (gBS, gBS->Hdr.HeaderSize, &gBS->Hdr.CRC32);

  DEBUG ((
    DEBUG_WARN,
    "MagiArmv8Compat: ARMv8.0 CPU (Atomic=%u LRCPC=%u); ExitBootServices shim armed (%uB stub)\n",
    Atomic,
    Lrcpc,
    (UINT32)(MagiLseStubEnd - MagiLseStubStart)
    ));
  return EFI_SUCCESS;
}
