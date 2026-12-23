/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * MagiArmv8CompatDxe: UEFI ExitBootServices compatibility layer for ARMv8.0 Cortex-A53.
 *
 * On ARMv8.4+ CPUs (ID_AA64ISAR0_EL1.Atomic >= 2 && ID_AA64ISAR1_EL1.LRCPC >= 2),
 * exits immediately with zero overhead so ARMv8.4+ boards run natively.
 *
 * On ARMv8.0-8.3 CPUs (such as RK3562 Cortex-A53 in DOOGEE U10, QEMU -cpu cortex-a53,
 * or ARMv8.2/8.3 FEAT_PAN cores lacking FEAT_LRCPC2), wraps gBS->ExitBootServices to
 * locate the Windows ARM64 kernel (ntoskrnl.exe) loaded in EfiLoaderCode/EfiLoaderData,
 * install MagiLseStub into the trailing zero-filled .text page slack, and hook
 * KiArm64ExceptionVectors +0x000/+0x200 and El0NonSvc so ARMv8.1 LSE atomics +
 * ARMv8.3 LDAPR + ARMv8.4 RCPC2 instructions execute transparently with PAN-safe EL0 access.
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

#ifdef MAGI_PORTABLE_DEBUG
#define MAGI_EBS_DEBUG(Args)  do { } while (FALSE)
#else
#define MAGI_EBS_DEBUG(Args)  DEBUG (Args)
#endif

extern UINT8   MagiLseStubStart[];
extern UINT8   MagiLseStubEnd[];
extern UINT8   MagiEl1EntrySym[];
extern UINT8   MagiEl1OrigJumpSym[];
extern UINT8   MagiEl1hEntrySym[];
extern UINT8   MagiEl1hOrigJumpSym[];
extern UINT8   MagiNtosEl1hEntrySym[];
extern UINT8   MagiNtosEl1hOrigJumpSym[];
extern UINT8   MagiEl0EntrySym[];
extern UINT8   MagiEl0OrigJumpSym[];

extern UINT64  EFIAPI MagiReadIsar0El1 (VOID);
extern UINT64  EFIAPI MagiReadIsar1El1 (VOID);
extern UINT64  EFIAPI MagiIsPageWritable (IN UINTN Addr);

STATIC
EFI_STATUS
MakeExactPageWritable (
  IN UINTN  Addr
  )
{
  EFI_CPU_ARCH_PROTOCOL  *Cpu;
  EFI_STATUS             Status;
  UINT64                 PageBase;

  PageBase = (UINT64)(Addr & ~(UINTN)0xFFFU);

  /* Probe live EL1 write permissions via AT S1E1W first: if already writable (e.g.
   * winload.efi in a block descriptor), return immediately without calling
   * Cpu->SetMemoryAttributes() so no L3 page-table split can mutate the memory map
   * or invalidate the caller's ExitBootServices MapKey. */
  if (MagiIsPageWritable ((UINTN)PageBase) != 0) {
    return EFI_SUCCESS;
  }

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  /* winload.efi marks ntoskrnl.exe .text/RX sections RO as 4 KiB pages before ExitBootServices.
   * Clearing RO on a single already-4KiB page modifies the leaf PTE in-place without spilling
   * onto adjacent pages. */
  return Cpu->SetMemoryAttributes (Cpu, PageBase, 0x1000ULL, 0);
}

STATIC EFI_EXIT_BOOT_SERVICES  mOrigExitBootServices = NULL;
STATIC BOOLEAN                 mPatchedNtos          = FALSE;
STATIC BOOLEAN                 mPatchedWinload       = FALSE;
STATIC UINT8                   mMemMapBuf[131072];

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
  UINTN                               El1hVecAddr;
  UINTN                               El1hOrigTarget;
  UINTN                               El0NonSvcAddr;
  UINTN                               DstStub;
  UINTN                               El1EntryOff;
  UINTN                               El1JumpOff;
  UINTN                               NtosEl1hFixupOff;
  UINTN                               NtosEl1hJumpOff;
  UINTN                               El1hFallbackJumpOff;
  UINTN                               El0EntryOff;
  UINTN                               El0JumpOff;
  UINT32                              InsnBEl1;
  UINT32                              InsnBEl1h;
  UINT32                              InsnBEl0;
  UINT32                              InsnOrigEl1;
  UINT32                              InsnOrigEl1h;
  UINT32                              InsnOrigEl1hFb;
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

  NumSec = Nt->FileHeader.NumberOfSections;
  if ((NumSec == 0) || (NumSec > 96) ||
      (Nt->FileHeader.SizeOfOptionalHeader < sizeof (EFI_IMAGE_OPTIONAL_HEADER64)) ||
      ((UINTN)Dos->e_lfanew + sizeof (UINT32) + sizeof (EFI_IMAGE_FILE_HEADER) +
       (UINTN)Nt->FileHeader.SizeOfOptionalHeader + ((UINTN)NumSec * sizeof (EFI_IMAGE_SECTION_HEADER)) > (UINTN)ImgSize)) {
    return FALSE;
  }

  Sec       = (EFI_IMAGE_SECTION_HEADER *)((UINT8 *)&Nt->OptionalHeader + Nt->FileHeader.SizeOfOptionalHeader);
  TextVa    = 0;
  TextVsz   = 0;
  HasPageLk = FALSE;

  for (i = 0; i < NumSec; i++) {
    if ((Sec[i].VirtualAddress > ImgSize) || (Sec[i].Misc.VirtualSize > (ImgSize - Sec[i].VirtualAddress))) {
      return FALSE;
    }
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
    if ((ExpRva != 0) && (ExpRva < ImgSize) && ((ImgSize - ExpRva) >= sizeof (EFI_IMAGE_EXPORT_DIRECTORY))) {
      EFI_IMAGE_EXPORT_DIRECTORY  *Exp = (EFI_IMAGE_EXPORT_DIRECTORY *)(ImageBase + ExpRva);
      if ((Exp->Name != 0) && (Exp->Name < ImgSize) && ((ImgSize - Exp->Name) > 12U)) {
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
   *   +0x200: 0x14xxxxxx (b <KiArm64El1hSync>)
   *   +0x400: 0xD10DC3FF (sub sp, sp, #0x370)
   *   +0x404: 0xA9137BF2 (stp x18, x30, [sp, #0x130])
   *   +0x408: 0xD5385212 (mrs x18, ESR_EL1)
   *   +0x40C: 0xD35AFE5E (lsr x30, x18, #26)
   *   +0x410: 0xF10057DF (cmp x30, #0x15)
   *   +0x414: b.ne <El0NonSvc>  (opcode & 0xFF00001F == 0x54000001)
   */
  El1VecAddr     = 0;
  El1hVecAddr    = 0;
  El1hOrigTarget = 0;
  El0NonSvcAddr  = 0;

  for (Off = (TextVa + 0x7FFU) & ~0x7FFU; Off + 0x800U <= TextVa + TextVsz; Off += 0x800U) {
    UINT32  *V = (UINT32 *)(ImageBase + Off);
    if ((V[0] == 0xD5384112U) &&
        (V[0x80 / 4] == 0xD5384112U) &&
        ((V[0x200 / 4] & 0xFC000000U) == 0x14000000U) &&
        (V[0x400 / 4] == 0xD10DC3FFU) &&
        (V[0x404 / 4] == 0xA9137BF2U) &&
        (V[0x408 / 4] == 0xD5385212U) &&
        (V[0x40C / 4] == 0xD35AFE5EU) &&
        (V[0x410 / 4] == 0xF10057DFU) &&
        ((V[0x414 / 4] & 0xFF00001FU) == 0x54000001U)) {
      INT32  Imm19 = (INT32)((V[0x414 / 4] >> 5) & 0x7FFFFU);
      INT32  Imm26 = (INT32)(V[0x200 / 4] & 0x03FFFFFFU);
      if ((Imm19 & 0x40000) != 0) {
        Imm19 |= (INT32)0xFFF80000U;
      }
      if ((Imm26 & 0x02000000) != 0) {
        Imm26 |= (INT32)0xFC000000U;
      }
      UINTN  Target    = (ImageBase + Off + 0x414U) + ((INT64)Imm19 << 2);
      UINTN  El1hTgt   = (ImageBase + Off + 0x200U) + ((INT64)Imm26 << 2);
      if ((Target >= ImageBase + TextVa) && (Target + 8 <= ImageBase + TextVa + TextVsz) &&
          (El1hTgt >= ImageBase + TextVa) && (El1hTgt + 8 <= ImageBase + TextVa + TextVsz)) {
        UINT32  FirstEl0    = *(UINT32 *)Target;
        UINT32  FirstEl1h   = *(UINT32 *)El1hTgt;
        UINT32  SecondEl1h  = *(UINT32 *)(El1hTgt + 4);
        if ((FirstEl0 == 0xD538D092U) &&       /* mrs x18, TPIDR_EL1 */
            (FirstEl1h == 0xD538D092U) &&      /* mrs x18, TPIDR_EL1 */
            (SecondEl1h == 0x9274CE52U)) {     /* and x18, x18, #~0xFFF */
          El1VecAddr     = ImageBase + Off;
          El1hVecAddr    = ImageBase + Off + 0x200U;
          El1hOrigTarget = El1hTgt;
          El0NonSvcAddr  = Target;
          break;
        }
      }
    }
  }

  if ((El1VecAddr == 0) || (El1hVecAddr == 0) || (El0NonSvcAddr == 0)) {
    MAGI_EBS_DEBUG ((DEBUG_WARN, "MagiArmv8Compat: ntoskrnl@0x%lx vector signature not found\n", (UINT64)ImageBase));
    return FALSE;
  }

  /* Locate zero-filled trailing page slack at end of .text (non-paged, RX in kernel VA). */
  TextSlackVa = (TextVa + TextVsz + 15U) & ~15U;
  if (((TextSlackVa + StubSize) > ((TextVa + TextVsz + 0xFFFU) & ~0xFFFU)) ||
      (((TextVa + TextVsz + 0xFFFU) & ~0xFFFU) > ImgSize) ||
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
      MAGI_EBS_DEBUG ((DEBUG_WARN, "MagiArmv8Compat: no executable slack space for %u-byte stub\n", (UINT32)StubSize));
      return FALSE;
    }
  }

  DstStub             = ImageBase + TextSlackVa;
  El1EntryOff         = (UINTN)(MagiEl1EntrySym - MagiLseStubStart);
  El1JumpOff          = (UINTN)(MagiEl1OrigJumpSym - MagiLseStubStart);
  NtosEl1hFixupOff    = (UINTN)(MagiNtosEl1hEntrySym - MagiLseStubStart);
  NtosEl1hJumpOff     = (UINTN)(MagiNtosEl1hOrigJumpSym - MagiLseStubStart);
  El1hFallbackJumpOff = (UINTN)(MagiEl1hOrigJumpSym - MagiLseStubStart);
  El0EntryOff         = (UINTN)(MagiEl0EntrySym - MagiLseStubStart);
  El0JumpOff          = (UINTN)(MagiEl0OrigJumpSym - MagiLseStubStart);

  InsnBEl1       = EncodeArm64Branch (El1VecAddr, DstStub + El1EntryOff);
  InsnBEl1h      = EncodeArm64Branch (El1hVecAddr, DstStub + NtosEl1hFixupOff);
  InsnBEl0       = EncodeArm64Branch (El0NonSvcAddr, DstStub + El0EntryOff);
  InsnOrigEl1    = EncodeArm64Branch (DstStub + El1JumpOff, El1VecAddr + 4);
  InsnOrigEl1h   = EncodeArm64Branch (DstStub + NtosEl1hJumpOff, El1hOrigTarget);
  InsnOrigEl1hFb = EncodeArm64Branch (DstStub + El1hFallbackJumpOff, El1hOrigTarget);
  InsnOrigEl0    = EncodeArm64Branch (DstStub + El0JumpOff, El0NonSvcAddr + 4);
  if ((InsnBEl1 == 0) || (InsnBEl1h == 0) || (InsnBEl0 == 0) ||
      (InsnOrigEl1 == 0) || (InsnOrigEl1h == 0) || (InsnOrigEl1hFb == 0) || (InsnOrigEl0 == 0)) {
    return FALSE;
  }

  /* Clear RO strictly on the single 4 KiB pages we patch (winload marks ntoskrnl RX pages RO). */
  if (EFI_ERROR (MakeExactPageWritable (DstStub)) ||
      EFI_ERROR (MakeExactPageWritable (El1VecAddr)) ||
      EFI_ERROR (MakeExactPageWritable (El1hVecAddr)) ||
      EFI_ERROR (MakeExactPageWritable (El0NonSvcAddr))) {
    MAGI_EBS_DEBUG ((DEBUG_WARN, "MagiArmv8Compat: failed to make ntoskrnl patch pages writable\n"));
    return FALSE;
  }

  CopyMem ((VOID *)DstStub, MagiLseStubStart, StubSize);
  *(UINT32 *)(DstStub + El1JumpOff)          = InsnOrigEl1;
  *(UINT32 *)(DstStub + NtosEl1hJumpOff)     = InsnOrigEl1h;
  *(UINT32 *)(DstStub + El1hFallbackJumpOff) = InsnOrigEl1hFb;
  *(UINT32 *)(DstStub + El0JumpOff)          = InsnOrigEl0;
  *(UINT32 *)El1VecAddr                  = InsnBEl1;
  *(UINT32 *)El1hVecAddr                 = InsnBEl1h;
  *(UINT32 *)El0NonSvcAddr               = InsnBEl0;

  /* Clean D-cache to PoC (DRAM, for SCTLR_EL1.M == 0 secondary/early fetches) and PoU/I-cache. */
  WriteBackDataCacheRange ((VOID *)DstStub, StubSize);
  WriteBackDataCacheRange ((VOID *)El1VecAddr, 4);
  WriteBackDataCacheRange ((VOID *)El1hVecAddr, 4);
  WriteBackDataCacheRange ((VOID *)El0NonSvcAddr, 4);
  InvalidateInstructionCacheRange ((VOID *)DstStub, StubSize);
  InvalidateInstructionCacheRange ((VOID *)El1VecAddr, 4);
  InvalidateInstructionCacheRange ((VOID *)El1hVecAddr, 4);
  InvalidateInstructionCacheRange ((VOID *)El0NonSvcAddr, 4);

  MAGI_EBS_DEBUG ((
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

  NumSec = Nt->FileHeader.NumberOfSections;
  if ((NumSec == 0) || (NumSec > 96) ||
      (Nt->FileHeader.SizeOfOptionalHeader < sizeof (EFI_IMAGE_OPTIONAL_HEADER64)) ||
      ((UINTN)Dos->e_lfanew + sizeof (UINT32) + sizeof (EFI_IMAGE_FILE_HEADER) +
       (UINTN)Nt->FileHeader.SizeOfOptionalHeader + ((UINTN)NumSec * sizeof (EFI_IMAGE_SECTION_HEADER)) > (UINTN)ImgSize)) {
    return FALSE;
  }

  Sec      = (EFI_IMAGE_SECTION_HEADER *)((UINT8 *)&Nt->OptionalHeader + Nt->FileHeader.SizeOfOptionalHeader);
  TextVa   = 0;
  TextVsz  = 0;
  SlackVa  = 0;
  HasTrans = FALSE;
  StubSize = (UINTN)(MagiLseStubEnd - MagiLseStubStart);

  for (i = 0; i < NumSec; i++) {
    if ((Sec[i].VirtualAddress > ImgSize) || (Sec[i].Misc.VirtualSize > (ImgSize - Sec[i].VirtualAddress))) {
      return FALSE;
    }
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

  if (!HasTrans || (TextVa == 0) || (TextVsz < 0x4000U)) {
    return FALSE;
  }

  if (SlackVa == 0) {
    /* Fallback to any non-discardable executable section trailing page slack in winload.efi. */
    for (i = 0; i < NumSec; i++) {
      if (((Sec[i].Characteristics & EFI_IMAGE_SCN_MEM_EXECUTE) == 0) ||
          ((Sec[i].Characteristics & EFI_IMAGE_SCN_MEM_DISCARDABLE) != 0)) {
        continue;
      }
      UINT32  Cand = (Sec[i].VirtualAddress + Sec[i].Misc.VirtualSize + 15U) & ~15U;
      UINT32  End  = (Sec[i].VirtualAddress + Sec[i].Misc.VirtualSize + 0xFFFU) & ~0xFFFU;
      if ((Cand + StubSize <= End) && (End <= ImgSize) &&
          IsAllZero ((CONST UINT8 *)(ImageBase + Cand), StubSize)) {
        SlackVa = Cand;
        break;
      }
    }
    if (SlackVa == 0) {
      return FALSE;
    }
  }

  /* Locate winload early exception table (0x800-aligned in .text where +0x000 and +0x200 are 0x14000000 `b .`). */
  VecBase = 0;
  for (Off = (TextVa + 0x7FFU) & ~0x7FFU; Off + 0x800U <= TextVa + TextVsz; Off += 0x800U) {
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

  if (EFI_ERROR (MakeExactPageWritable (DstStub)) ||
      EFI_ERROR (MakeExactPageWritable (VecBase))) {
    MAGI_EBS_DEBUG ((DEBUG_WARN, "MagiArmv8Compat: failed to make winload patch pages writable\n"));
    return FALSE;
  }

  CopyMem ((VOID *)DstStub, MagiLseStubStart, StubSize);
  /* Fallback for unknown non-LSE early trap spins in place just like winload's original `b .`. */
  *(UINT32 *)(DstStub + El1hJumpOff) = 0x14000000U;
  *(UINT32 *)(DstStub + El1JumpOff)  = 0x14000000U;
  *(UINT32 *)(VecBase + 0x200U)      = InsnBEl1h;
  *(UINT32 *)(VecBase + 0x000U)      = InsnBEl1;

  /* Clean D-cache to PoC (DRAM) so MMU-off .trans fetches see patched bytes, then invalidate I-cache. */
  WriteBackDataCacheRange ((VOID *)DstStub, StubSize);
  WriteBackDataCacheRange ((VOID *)VecBase, 0x204U);
  InvalidateInstructionCacheRange ((VOID *)DstStub, StubSize);
  InvalidateInstructionCacheRange ((VOID *)VecBase, 0x204U);

  MAGI_EBS_DEBUG ((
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
  if (EFI_ERROR (Status) || (DescSize < sizeof (EFI_MEMORY_DESCRIPTOR))) {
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

  if ((Atomic >= 2U) && (Lrcpc >= 2U)) {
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
