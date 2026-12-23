/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Persistent ramoops/pstore DebugLib for headless RK3562 bring-up (no UART cable).
 *
 * Writes ASCII DEBUG() output into the Linux persistent_ram console-ramoops-0 and
 * pmsg-ramoops-0 circular ring buffers (inside /reserved-memory/ramoops@110000,
 * strictly disjoint from Windows driver ramoops slices KLGE/KLGK/MGLG/KLGW at >= 0x180000).
 * Never touches display framebuffer memory or unreserved DRAM.
 */

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>

/*
 * Cap UEFI console log at 0x00138000 + 12 + 0x47FF0 = 0x0017FFFC so it stays
 * strictly disjoint from Windows driver ramoops slices:
 *   KLGE (eMMC)   @ 0x00180000 (32 KiB)
 *   KLGK (KMD)    @ 0x00188000 (32 KiB)
 *   MGLG (WinPE)  @ 0x00190000 (64 KiB)
 *   KLGW (Wi-Fi)  @ 0x001A0000 (32 KiB)
 */
#define RAMOOPS_CONSOLE_BASE  0x00138000ULL
#define RAMOOPS_CONSOLE_DATA  0x00047FF0U
#define RAMOOPS_PMSG_BASE     0x001B8000ULL
#define RAMOOPS_PMSG_DATA     0x0002F000U
#define PERSISTENT_RAM_SIG    0x43474244U  /* "DBGC" */

typedef struct {
  UINT32  Sig;
  UINT32  Start;
  UINT32  Size;
  UINT8   Data[1];
} PERSISTENT_RAM_BUFFER;

STATIC
VOID
RamoopsRingPut (
  IN volatile PERSISTENT_RAM_BUFFER  *Ring,
  IN UINT32                          Cap,
  IN CHAR8                           Ch
  )
{
  UINT32  Pos;

  if ((Ring->Sig != PERSISTENT_RAM_SIG) || (Ring->Start >= Cap) || (Ring->Size > Cap) || (Ring->Start > Ring->Size)) {
    Ring->Sig   = PERSISTENT_RAM_SIG;
    Ring->Start = 0U;
    Ring->Size  = 0U;
  }

  Pos = Ring->Start;
  Ring->Data[Pos] = (UINT8)Ch;
  Pos++;
  if (Pos >= Cap) {
    Pos = 0U;
  }
  Ring->Start = Pos;
  if (Ring->Size < Cap) {
    Ring->Size++;
  }
}

STATIC
VOID
RamoopsWriteStr (
  IN CONST CHAR8  *Str
  )
{
  volatile PERSISTENT_RAM_BUFFER  *Con;
  volatile PERSISTENT_RAM_BUFFER  *Pmsg;
  UINTN                           Idx;
  BOOLEAN                         IrqState;

  Con      = (volatile PERSISTENT_RAM_BUFFER *)(UINTN)RAMOOPS_CONSOLE_BASE;
  Pmsg     = (volatile PERSISTENT_RAM_BUFFER *)(UINTN)RAMOOPS_PMSG_BASE;
  IrqState = SaveAndDisableInterrupts ();

  for (Idx = 0; Str[Idx] != '\0'; Idx++) {
    RamoopsRingPut (Con, RAMOOPS_CONSOLE_DATA, Str[Idx]);
    RamoopsRingPut (Pmsg, RAMOOPS_PMSG_DATA, Str[Idx]);
  }

  SetInterruptState (IrqState);
}

VOID
EFIAPI
DebugPrint (
  IN  UINTN        ErrorLevel,
  IN  CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;
  CHAR8    Buf[256];

  if ((Format == NULL) || !DebugPrintLevelEnabled (ErrorLevel)) {
    return;
  }

  VA_START (Marker, Format);
  AsciiVSPrint (Buf, sizeof (Buf), Format, Marker);
  VA_END (Marker);
  RamoopsWriteStr (Buf);
}

VOID
EFIAPI
DebugVPrint (
  IN  UINTN        ErrorLevel,
  IN  CONST CHAR8  *Format,
  IN  VA_LIST      VaListMarker
  )
{
  CHAR8  Buf[256];

  if ((Format == NULL) || !DebugPrintLevelEnabled (ErrorLevel)) {
    return;
  }

  AsciiVSPrint (Buf, sizeof (Buf), Format, VaListMarker);
  RamoopsWriteStr (Buf);
}

VOID
EFIAPI
DebugBPrint (
  IN  UINTN          ErrorLevel,
  IN  CONST CHAR8    *Format,
  IN  BASE_LIST      BaseListMarker
  )
{
  CHAR8  Buf[256];

  if ((Format == NULL) || !DebugPrintLevelEnabled (ErrorLevel)) {
    return;
  }

  AsciiBSPrint (Buf, sizeof (Buf), Format, BaseListMarker);
  RamoopsWriteStr (Buf);
}

VOID
EFIAPI
DebugAssert (
  IN CONST CHAR8  *FileName,
  IN UINTN        LineNumber,
  IN CONST CHAR8  *Description
  )
{
  DebugPrint (
    DEBUG_ERROR,
    "ASSERT %a:%u %a\n",
    FileName ? FileName : "?",
    (UINT32)LineNumber,
    Description ? Description : ""
    );
}

VOID *
EFIAPI
DebugClearMemory (
  OUT VOID  *Buffer,
  IN UINTN  Length
  )
{
  (VOID)Length;
  return Buffer;
}

BOOLEAN
EFIAPI
DebugAssertEnabled (
  VOID
  )
{
  return FALSE;
}

BOOLEAN
EFIAPI
DebugPrintEnabled (
  VOID
  )
{
  return TRUE;
}

BOOLEAN
EFIAPI
DebugCodeEnabled (
  VOID
  )
{
  return FALSE;
}

BOOLEAN
EFIAPI
DebugClearMemoryEnabled (
  VOID
  )
{
  return FALSE;
}

BOOLEAN
EFIAPI
DebugPrintLevelEnabled (
  IN CONST UINTN  ErrorLevel
  )
{
  return (BOOLEAN)((ErrorLevel & FixedPcdGet32 (PcdDebugPrintErrorLevel)) != 0);
}
