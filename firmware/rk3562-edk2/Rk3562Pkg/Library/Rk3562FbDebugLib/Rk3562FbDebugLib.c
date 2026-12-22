/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * On-screen lower-half framebuffer DebugLib for headless bring-up (no UART cable).
 * Renders ASCII DEBUG() output at y=560..1260 on the live Normal Non-Cacheable
 * drm-logo framebuffer (0xF9E00000) so UEFI Shell output at the top never erases it.
 */

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>

/* Compact 5x7 uppercase/ASCII bitmap font for bring-up diagnostics (ASCII 0x20..0x5F). */
STATIC CONST UINT8  mFont5x7[64][5] = {
  {0x00,0x00,0x00,0x00,0x00}, /* ' ' */ {0x00,0x00,0x5F,0x00,0x00}, /* ! */
  {0x00,0x07,0x00,0x07,0x00}, /* " */   {0x14,0x7F,0x14,0x7F,0x14}, /* # */
  {0x24,0x2A,0x7F,0x2A,0x12}, /* $ */   {0x23,0x13,0x08,0x64,0x62}, /* % */
  {0x36,0x49,0x55,0x22,0x50}, /* & */   {0x00,0x05,0x03,0x00,0x00}, /* ' */
  {0x00,0x1C,0x22,0x41,0x00}, /* ( */   {0x00,0x41,0x22,0x1C,0x00}, /* ) */
  {0x14,0x08,0x3E,0x08,0x14}, /* * */   {0x08,0x08,0x3E,0x08,0x08}, /* + */
  {0x00,0x50,0x30,0x00,0x00}, /* , */   {0x08,0x08,0x08,0x08,0x08}, /* - */
  {0x00,0x60,0x60,0x00,0x00}, /* . */   {0x20,0x10,0x08,0x04,0x02}, /* / */
  {0x3E,0x51,0x49,0x45,0x3E}, /* 0 */   {0x00,0x42,0x7F,0x40,0x00}, /* 1 */
  {0x42,0x61,0x51,0x49,0x46}, /* 2 */   {0x21,0x41,0x45,0x4B,0x31}, /* 3 */
  {0x18,0x14,0x12,0x7F,0x10}, /* 4 */   {0x27,0x45,0x45,0x45,0x39}, /* 5 */
  {0x3C,0x4A,0x49,0x49,0x30}, /* 6 */   {0x01,0x71,0x09,0x05,0x03}, /* 7 */
  {0x36,0x49,0x49,0x49,0x36}, /* 8 */   {0x06,0x49,0x49,0x29,0x1E}, /* 9 */
  {0x00,0x36,0x36,0x00,0x00}, /* : */   {0x00,0x56,0x36,0x00,0x00}, /* ; */
  {0x08,0x14,0x22,0x41,0x00}, /* < */   {0x14,0x14,0x14,0x14,0x14}, /* = */
  {0x00,0x41,0x22,0x14,0x08}, /* > */   {0x02,0x01,0x51,0x09,0x06}, /* ? */
  {0x32,0x49,0x79,0x41,0x3E}, /* @ */   {0x7E,0x11,0x11,0x11,0x7E}, /* A */
  {0x7F,0x49,0x49,0x49,0x36}, /* B */   {0x3E,0x41,0x41,0x41,0x22}, /* C */
  {0x7F,0x41,0x41,0x22,0x1C}, /* D */   {0x7F,0x49,0x49,0x49,0x41}, /* E */
  {0x7F,0x09,0x09,0x09,0x01}, /* F */   {0x3E,0x41,0x49,0x49,0x7A}, /* G */
  {0x7F,0x08,0x08,0x08,0x7F}, /* H */   {0x00,0x41,0x7F,0x41,0x00}, /* I */
  {0x20,0x40,0x41,0x3F,0x01}, /* J */   {0x7F,0x08,0x14,0x22,0x41}, /* K */
  {0x7F,0x40,0x40,0x40,0x40}, /* L */   {0x7F,0x02,0x0C,0x02,0x7F}, /* M */
  {0x7F,0x04,0x08,0x10,0x7F}, /* N */   {0x3E,0x41,0x41,0x41,0x3E}, /* O */
  {0x7F,0x09,0x09,0x09,0x06}, /* P */   {0x3E,0x41,0x51,0x21,0x5E}, /* Q */
  {0x7F,0x09,0x19,0x29,0x46}, /* R */   {0x46,0x49,0x49,0x49,0x31}, /* S */
  {0x01,0x01,0x7F,0x01,0x01}, /* T */   {0x3F,0x40,0x40,0x40,0x3F}, /* U */
  {0x1F,0x20,0x40,0x20,0x1F}, /* V */   {0x3F,0x40,0x38,0x40,0x3F}, /* W */
  {0x63,0x14,0x08,0x14,0x63}, /* X */   {0x07,0x08,0x70,0x08,0x07}, /* Y */
  {0x61,0x51,0x49,0x45,0x43}, /* Z */   {0x00,0x7F,0x41,0x41,0x00}, /* [ */
  {0x02,0x04,0x08,0x10,0x20}, /* \ */   {0x00,0x41,0x41,0x7F,0x00}, /* ] */
  {0x04,0x02,0x01,0x02,0x04}, /* ^ */   {0x40,0x40,0x40,0x40,0x40}  /* _ */
};

/* Keep shared cursor inside a reserved scratch dword at end of the 7.8 MiB drm-logo window
 * (800x1280x4 = 0x3E8000; 0x7C0000 is unused inside the 0x7D0000 drm-logo reservation). */
#define FB_LOG_STATE_OFFSET  0x007C0000ULL
#define FB_LOG_ACTIVE_MAGIC  0x4D414749u
#define FB_LOG_SILENT_MAGIC  0x57494E31u  /* "WIN1": keep ramoops active, stop drawing over GOP */
#define FB_LOG_START_Y       700U
#define FB_LOG_MAX_Y         1264U
#define FB_LOG_SCALE         1U

/*
 * Linux ramoops/pstore console-ramoops-0 persistent ring buffer at 0x00138000
 * (inside /reserved-memory/ramoops@110000 size 0xE0000, console-size 0x80000).
 * Survives warm PSCI reset so PC reads full UEFI logs via `adb shell cat /sys/fs/pstore/console-ramoops-0`.
 */
#define RAMOOPS_CONSOLE_BASE  0x00138000ULL
#define RAMOOPS_CONSOLE_DATA  0x0007F000U
#define RAMOOPS_PMSG_BASE     0x001B8000ULL
#define RAMOOPS_PMSG_DATA     0x0002F000U
#define PERSISTENT_RAM_SIG    0x43474244U  /* "DBGC" */

typedef struct {
  UINT32  Sig;
  UINT32  Start;
  UINT32  Size;
  UINT8   Data[1];
} PERSISTENT_RAM_BUFFER;

typedef struct {
  UINT32  Magic;
  UINT32  CurX;
  UINT32  CurY;
  UINT32  RamoopsInit;
} FB_LOG_STATE;

STATIC
VOID
RamoopsPutChar (
  IN CHAR8  Ch
  )
{
  FB_LOG_STATE                    *St;
  volatile PERSISTENT_RAM_BUFFER  *Con;
  volatile PERSISTENT_RAM_BUFFER  *Pmsg;
  UINT32                          Pos;

  St   = (FB_LOG_STATE *)(UINTN)(FixedPcdGet64 (PcdRk3562DisplayFallbackFbBase) + FB_LOG_STATE_OFFSET);
  Con  = (volatile PERSISTENT_RAM_BUFFER *)(UINTN)RAMOOPS_CONSOLE_BASE;
  Pmsg = (volatile PERSISTENT_RAM_BUFFER *)(UINTN)RAMOOPS_PMSG_BASE;

  if (St->RamoopsInit != 0x52414D4Fu) {
    St->RamoopsInit = 0x52414D4Fu;
    Con->Sig        = PERSISTENT_RAM_SIG;
    Con->Start      = 0U;
    Con->Size       = 0U;
    Pmsg->Sig       = PERSISTENT_RAM_SIG;
    Pmsg->Start     = 0U;
    Pmsg->Size      = 0U;
  }

  Pos = Con->Start;
  if (Pos < RAMOOPS_CONSOLE_DATA) {
    Con->Data[Pos] = (UINT8)Ch;
    Pos++;
    Con->Start = Pos;
    if (Con->Size < RAMOOPS_CONSOLE_DATA) {
      Con->Size = Pos;
    }
  }

  Pos = Pmsg->Start;
  if (Pos < RAMOOPS_PMSG_DATA) {
    Pmsg->Data[Pos] = (UINT8)Ch;
    Pos++;
    Pmsg->Start = Pos;
    if (Pmsg->Size < RAMOOPS_PMSG_DATA) {
      Pmsg->Size = Pos;
    }
  }
}

STATIC
VOID
FbLogPutChar (
  IN CHAR8   Ch,
  IN UINT32  Color
  )
{
  UINT32        *Fb;
  UINT32        W;
  UINT32        H;
  FB_LOG_STATE  *St;
  UINT8         Idx;
  UINT32        Cx;
  UINT32        Cy;
  UINT32        Sx;
  UINT32        Sy;

  Fb = (UINT32 *)(UINTN)FixedPcdGet64 (PcdRk3562DisplayFallbackFbBase);
  W  = FixedPcdGet32 (PcdRk3562DisplayWidth);
  H  = FixedPcdGet32 (PcdRk3562DisplayHeight);
  St = (FB_LOG_STATE *)(UINTN)(FixedPcdGet64 (PcdRk3562DisplayFallbackFbBase) + FB_LOG_STATE_OFFSET);

  if (St->Magic == FB_LOG_SILENT_MAGIC) {
    return;
  }
  if (St->Magic != FB_LOG_ACTIVE_MAGIC) {
    St->Magic = FB_LOG_ACTIVE_MAGIC;
    St->CurX  = 8U;
    St->CurY  = FB_LOG_START_Y;
  }

  if (Ch == '\r') {
    return;
  }
  if (Ch == '\n') {
    St->CurX  = 8U;
    St->CurY += 9U * FB_LOG_SCALE;
    if (St->CurY >= FB_LOG_MAX_Y) {
      St->CurY = FB_LOG_START_Y;
    }
    return;
  }

  if ((Ch >= 'a') && (Ch <= 'z')) {
    Ch = (CHAR8)(Ch - ('a' - 'A'));
  }
  Idx = ((Ch >= 0x20) && (Ch <= 0x5F)) ? (UINT8)(Ch - 0x20) : 0;

  if (St->CurX + 6U * FB_LOG_SCALE >= W) {
    St->CurX  = 8U;
    St->CurY += 9U * FB_LOG_SCALE;
    if (St->CurY >= FB_LOG_MAX_Y) {
      St->CurY = FB_LOG_START_Y;
    }
  }

  for (Cy = 0; Cy < 7U; Cy++) {
    for (Cx = 0; Cx < 6U; Cx++) {
      UINT32  Pix = ((Cx < 5U) && ((mFont5x7[Idx][Cx] >> Cy) & 1U)) ? Color : 0xFF0A192Fu;
      for (Sy = 0; Sy < FB_LOG_SCALE; Sy++) {
        UINT32  Py = St->CurY + Cy * FB_LOG_SCALE + Sy;
        if (Py >= H) {
          continue;
        }
        for (Sx = 0; Sx < FB_LOG_SCALE; Sx++) {
          UINT32  Px = St->CurX + Cx * FB_LOG_SCALE + Sx;
          if (Px < W) {
            Fb[Py * W + Px] = Pix;
          }
        }
      }
    }
  }
  St->CurX += 6U * FB_LOG_SCALE;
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
  UINTN    Idx;
  UINT32   Color;

  if (Format == NULL) {
    return;
  }

  VA_START (Marker, Format);
  AsciiVSPrint (Buf, sizeof (Buf), Format, Marker);
  VA_END (Marker);

  Color = ((ErrorLevel & DEBUG_ERROR) != 0) ? 0xFFFF6B6Bu :
          (((ErrorLevel & DEBUG_WARN) != 0) ? 0xFFFFD700u : 0xFF00E5FFu);

  for (Idx = 0; Buf[Idx] != '\0'; Idx++) {
    RamoopsPutChar (Buf[Idx]);
    FbLogPutChar (Buf[Idx], Color);
  }
}

VOID
EFIAPI
DebugVPrint (
  IN  UINTN        ErrorLevel,
  IN  CONST CHAR8  *Format,
  IN  VA_LIST      VaListMarker
  )
{
  CHAR8   Buf[256];
  UINTN   Idx;
  UINT32  Color;

  if (Format == NULL) {
    return;
  }

  AsciiVSPrint (Buf, sizeof (Buf), Format, VaListMarker);
  Color = ((ErrorLevel & DEBUG_ERROR) != 0) ? 0xFFFF6B6Bu : 0xFF00E5FFu;
  for (Idx = 0; Buf[Idx] != '\0'; Idx++) {
    RamoopsPutChar (Buf[Idx]);
    FbLogPutChar (Buf[Idx], Color);
  }
}

VOID
EFIAPI
DebugBPrint (
  IN  UINTN          ErrorLevel,
  IN  CONST CHAR8    *Format,
  IN  BASE_LIST      BaseListMarker
  )
{
  (VOID)ErrorLevel;
  (VOID)Format;
  (VOID)BaseListMarker;
}

VOID
EFIAPI
DebugAssert (
  IN CONST CHAR8  *FileName,
  IN UINTN        LineNumber,
  IN CONST CHAR8  *Description
  )
{
  DebugPrint (DEBUG_ERROR, "ASSERT %a:%u %a\n", FileName ? FileName : "?", (UINT32)LineNumber, Description ? Description : "");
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
  return (BOOLEAN)((ErrorLevel & (DEBUG_ERROR | DEBUG_WARN | DEBUG_INFO)) != 0);
}
