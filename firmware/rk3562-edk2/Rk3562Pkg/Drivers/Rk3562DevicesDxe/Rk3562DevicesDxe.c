/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Registers RK3562 non-discoverable MMIO storage controllers and installs
 * EDKII_SD_MMC_OVERRIDE for Rockchip Synopsys DW-MSHC SDHCI (0xFF870000) so
 * upstream SdMmcPciHcDxe + EmmcDxe + PartitionDxe + Fat.inf enumerate internal
 * eMMC partitions (and boot \EFI\BOOT\BOOTAA64.EFI at TPL_APPLICATION via BDS).
 *
 * Also runs live hardware probes, presents the graphical dual-boot picker
 * (writing U-Boot AvbABData to misc + 0x800 on Android switch), and relays
 * WinPE telemetry logs into console-ramoops-0. Never writes to OTP or PMIC.
 */

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SdMmcOverride.h>
#include <Guid/EventGroup.h>
#include <Rk3562Platform.h>

/* Standard SDHCI + Synopsys DWCMSHC vendor-specific + RK3562 PERI_CRU registers. */
#define SDHCI_CLOCK_CTRL_OFF          0x02CU
#define SDHCI_CLOCK_INT_EN            BIT0
#define SDHCI_CLOCK_INT_STABLE        BIT1
#define SDHCI_CLOCK_SDCLK_ENABLE      BIT2
#define SDHCI_P_VENDOR_SPECIFIC_AREA  0x0E8U
#define DWCMSHC_HOST_CTRL3_OFF        0x008U
#define DWCMSHC_EMMC_CTRL_OFF         0x02CU
#define DWCMSHC_CARD_IS_EMMC          BIT0
#define DWCMSHC_EMMC_RST_N            BIT2
#define DWCMSHC_EMMC_RST_N_OE         BIT3
#define RK3562_DWCMSHC_DLL_CTRL       0x800U
#define RK3562_DWCMSHC_DLL_RXCLK      0x804U
#define RK3562_DWCMSHC_DLL_TXCLK      0x808U
#define RK3562_DWCMSHC_DLL_STRBIN     0x80CU
#define RK3562_DWCMSHC_DLL_CMDOUT     0x810U

/*
 * RK3562 PERI_CRU cclk_emmc register (0xFF100000 + 0x30000 + 0x148 = 0xFF130148),
 * verified directly from DOOGEE U10 stock U-Boot clk_rk3562 (0x002344bc..0x002344d8):
 *   Write-mask [31:16] = 0xC0FF (MUX[15:14] + DIV[7:0])
 *   MUX = 2 (24 MHz XIN_OSC), actual clock = 24 MHz / (DIV + 1):
 *     400 KHz = 24 MHz / 60 (DIV=59=0x3B) -> 0xC0FF803B
 *      24 MHz = 24 MHz /  1 (DIV= 0=0x00) -> 0xC0FF8000
 */
#define RK3562_CRU_CCLK_EMMC_REG      0xFF130148ULL
#define RK3562_CRU_CCLK_EMMC_400KHZ   0xC0FF803BU
#define RK3562_CRU_CCLK_EMMC_24MHZ    0xC0FF8000U

/*
 * Exact <= 52 MHz DLL bypass register values verified from DOOGEE U10 RK3562
 * stock firmware (0x00268d3c): DLL_BYPASS_MODE | DLL_START in 0x800 and
 * DLL_RXCLK_ORI_GATE (BIT31) in 0x804 so RX sampling clock is ungated.
 */
#define RK3562_DLL_CTRL_BYPASS        0x01000001U
#define RK3562_DLL_RXCLK_ORI_GATE     0x80000000U
#define RK3562_DLL_STRBIN_BYPASS      0x0C000000U

/* SD_MMC_HC_SLOT_CAP bit masks matching MdeModulePkg/Bus/Pci/SdMmcPciHcDxe/SdMmcPciHci.h. */
#define SD_CAP_BUS_WIDTH8             (1ULL << 18)
#define SD_CAP_ADMA2                  (1ULL << 19)
#define SD_CAP_HIGH_SPEED             (1ULL << 21)
#define SD_CAP_SDMA                   (1ULL << 22)
#define SD_CAP_SYS_BUS_64_V4          (1ULL << 27)
#define SD_CAP_SYS_BUS_64_V3          (1ULL << 28)
#define SD_CAP_SLOT_TYPE_MASK         (3ULL << 30)
#define SD_CAP_SLOT_TYPE_EMBEDDED     (1ULL << 30)
#define SD_CAP_SDR50                  (1ULL << 32)
#define SD_CAP_SDR104                 (1ULL << 33)
#define SD_CAP_DDR50                  (1ULL << 34)
#define SD_CAP_TUNING_SDR50           (1ULL << 45)
#define SD_CAP_HS400                  (1ULL << 63)

STATIC UINT64      mEmmcBase          = 0;
STATIC UINT32      mVendorBase        = 0x500U;
STATIC EFI_HANDLE  mEmmcHandle        = NULL;
STATIC BOOLEAN     mAutoBootAttempted = FALSE;

/* Live silicon hardware constants from rk-kernel.dtb and tools/regcalc/mali_bifrost_regs.json.
 * NEVER touches OTP 0xFF930000 or RK817 PMIC. */
#define RK3562_PMU_GPU_BASE           0xFF258000ULL
#define RK3562_PMU_BIU_IDLE_REQ       0x110U
#define RK3562_PMU_BIU_IDLE_ACK       0x120U
#define RK3562_PMU_BIU_IDLE_ST        0x128U
#define RK3562_PMU_GPU_PWR_CON        0x210U
#define RK3562_PMU_GPU_PWR_ST         0x230U
#define RK3562_SARADC_BASE            0xFF730000ULL
#define RK3562_CRU_CLK_SARADC_REG     0xFF1301B8ULL /* PERI_CRU_CLKSEL_CON(46): 24 MHz / (23+1) = 1 MHz */
#define RK3562_CRU_SRST_SARADC_REG    0xFF130440ULL /* PERI_CRU_SOFTRST_CON(16): reset ID 0xC0104 bit 4 */

/* Canonical Arm Mali-G52 Bifrost GPU control registers (matching mali_bifrost_regs.json). */
#define MALI_REG_GPU_ID               0x000U
#define MALI_REG_L2_FEATURES          0x004U
#define MALI_REG_MMU_FEATURES         0x014U
#define MALI_REG_JS_PRESENT           0x01CU
#define MALI_REG_SHADER_PRESENT_LO    0x100U

/* Compact 5x7 uppercase glyph table for graphical dual-boot menu. */
STATIC CONST UINT8  mMenuFont[39][5] = {
  {0x00,0x00,0x00,0x00,0x00}, /* 0: ' ' */
  {0x3E,0x51,0x49,0x45,0x3E}, /* 1: '0' */ {0x00,0x42,0x7F,0x40,0x00}, /* 2: '1' */
  {0x42,0x61,0x51,0x49,0x46}, /* 3: '2' */ {0x21,0x41,0x45,0x4B,0x31}, /* 4: '3' */
  {0x18,0x14,0x12,0x7F,0x10}, /* 5: '4' */ {0x27,0x45,0x45,0x45,0x39}, /* 6: '5' */
  {0x3C,0x4A,0x49,0x49,0x30}, /* 7: '6' */ {0x01,0x71,0x09,0x05,0x03}, /* 8: '7' */
  {0x36,0x49,0x49,0x49,0x36}, /* 9: '8' */ {0x06,0x49,0x49,0x29,0x1E}, /* 10:'9' */
  {0x7E,0x11,0x11,0x11,0x7E}, /* 11:'A' */ {0x7F,0x49,0x49,0x49,0x36}, /* 12:'B' */
  {0x3E,0x41,0x41,0x41,0x22}, /* 13:'C' */ {0x7F,0x41,0x41,0x22,0x1C}, /* 14:'D' */
  {0x7F,0x49,0x49,0x49,0x41}, /* 15:'E' */ {0x7F,0x09,0x09,0x09,0x01}, /* 16:'F' */
  {0x3E,0x41,0x49,0x49,0x7A}, /* 17:'G' */ {0x7F,0x08,0x08,0x08,0x7F}, /* 18:'H' */
  {0x00,0x41,0x7F,0x41,0x00}, /* 19:'I' */ {0x20,0x40,0x41,0x3F,0x01}, /* 20:'J' */
  {0x7F,0x08,0x14,0x22,0x41}, /* 21:'K' */ {0x7F,0x40,0x40,0x40,0x40}, /* 22:'L' */
  {0x7F,0x02,0x0C,0x02,0x7F}, /* 23:'M' */ {0x7F,0x04,0x08,0x10,0x7F}, /* 24:'N' */
  {0x3E,0x41,0x41,0x41,0x3E}, /* 25:'O' */ {0x7F,0x09,0x09,0x09,0x06}, /* 26:'P' */
  {0x3E,0x41,0x51,0x21,0x5E}, /* 27:'Q' */ {0x7F,0x09,0x19,0x29,0x46}, /* 28:'R' */
  {0x46,0x49,0x49,0x49,0x31}, /* 29:'S' */ {0x01,0x01,0x7F,0x01,0x01}, /* 30:'T' */
  {0x3F,0x40,0x40,0x40,0x3F}, /* 31:'U' */ {0x1F,0x20,0x40,0x20,0x1F}, /* 32:'V' */
  {0x3F,0x40,0x38,0x40,0x3F}, /* 33:'W' */ {0x63,0x14,0x08,0x14,0x63}, /* 34:'X' */
  {0x07,0x08,0x70,0x08,0x07}, /* 35:'Y' */ {0x61,0x51,0x49,0x45,0x43}, /* 36:'Z' */
  {0x08,0x08,0x08,0x08,0x08}, /* 37:'-' */ {0x08,0x08,0x3E,0x08,0x08}  /* 38:'+' */
};

STATIC
UINT8
MenuGlyphIndex (
  IN CHAR8  Ch
  )
{
  if ((Ch >= '0') && (Ch <= '9')) {
    return (UINT8)(1U + (UINT8)(Ch - '0'));
  }
  if ((Ch >= 'A') && (Ch <= 'Z')) {
    return (UINT8)(11U + (UINT8)(Ch - 'A'));
  }
  if ((Ch >= 'a') && (Ch <= 'z')) {
    return (UINT8)(11U + (UINT8)(Ch - 'a'));
  }
  if (Ch == '-') {
    return 37U;
  }
  if (Ch == '+') {
    return 38U;
  }
  return 0U;
}

STATIC
VOID
FbFillRect (
  IN UINT32  *Fb,
  IN UINT32  ScreenW,
  IN UINT32  ScreenH,
  IN UINT32  Stride,
  IN UINT32  X,
  IN UINT32  Y,
  IN UINT32  W,
  IN UINT32  H,
  IN UINT32  Color
  )
{
  UINT32  Row;
  UINT32  Col;

  for (Row = Y; ((Row - Y) < H) && (Row < ScreenH); Row++) {
    UINT32  *Dst = Fb + (UINTN)Row * (UINTN)Stride;
    for (Col = X; ((Col - X) < W) && (Col < ScreenW); Col++) {
      Dst[Col] = Color;
    }
  }
}

STATIC
VOID
FbDrawText (
  IN UINT32       *Fb,
  IN UINT32       ScreenW,
  IN UINT32       ScreenH,
  IN UINT32       Stride,
  IN UINT32       X,
  IN UINT32       Y,
  IN UINT32       Scale,
  IN UINT32       FgColor,
  IN CONST CHAR8  *Text
  )
{
  UINT32  CurX;
  UINTN   Idx;
  UINT32  Cx;
  UINT32  Cy;

  CurX = X;
  for (Idx = 0; Text[Idx] != '\0'; Idx++) {
    UINT8  G = MenuGlyphIndex (Text[Idx]);
    for (Cy = 0; Cy < 7U; Cy++) {
      for (Cx = 0; Cx < 5U; Cx++) {
        if (((mMenuFont[G][Cx] >> Cy) & 1U) != 0U) {
          FbFillRect (Fb, ScreenW, ScreenH, Stride, CurX + Cx * Scale, Y + Cy * Scale, Scale, Scale, FgColor);
        }
      }
    }
    CurX += 6U * Scale;
  }
}

/* Read RK3562 v2 10-bit SARADC channel 1 (proven from stock u-boot.elf rockchip_saradc_v2).
 * adc-keys on DOOGEE U10: keyup ~1023 (1.80V), Vol- ~767 (1.35V), Vol+ ~1 (1.75mV).
 * Returns 0xFFFFU on timeout so an unclocked/busy SARADC never triggers a false Vol+ press. */
STATIC
UINT32
ReadRk3562SaradcCh1 (
  VOID
  )
{
  UINTN    T;
  UINT32   Val;
  BOOLEAN  Done;

  Done = FALSE;
  /* Configure 1 MHz clk_saradc + pulse APB soft-reset (matches u-boot.elf 0x2610a4). */
  MmioWrite32 ((UINTN)RK3562_CRU_CLK_SARADC_REG, 0x0FFF0017U);
  MmioWrite32 ((UINTN)RK3562_CRU_SRST_SARADC_REG, 0x00100010U);
  MicroSecondDelay (10);
  MmioWrite32 ((UINTN)RK3562_CRU_SRST_SARADC_REG, 0x00100000U);
  MicroSecondDelay (10);

  /* Program SARADC v2 timing, unmask END_INT (+0x104), trigger single-shot CH1 (+0x000, full 3-bit CH mask). */
  MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x004U), 0x20U);
  MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x00CU), 0x0CU);
  MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x104U), 0x00010001U);
  MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x000U), 0x00370031U);
  MicroSecondDelay (100);
  for (T = 0; T < 2000U; T++) {
    UINT32  IntSt = MmioRead32 ((UINTN)(RK3562_SARADC_BASE + 0x110U));
    if (IntSt == 0xFFFFFFFFU) {
      return 0xFFFFU;
    }
    if ((IntSt & 0x1U) != 0U) {
      Done = TRUE;
      break;
    }
    MicroSecondDelay (5);
  }
  if (!Done) {
    MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x000U), 0x00200000U); /* clear START (BIT5) */
    MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x104U), 0x00010000U); /* mask END_INT_EN */
    MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x110U), 0x1U);        /* W1C END_INT_ST */
    return 0xFFFFU;
  }
  Val = MmioRead32 ((UINTN)(RK3562_SARADC_BASE + 0x124U)) & 0x03FFU; /* 10-bit DATA1 */
  MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x104U), 0x00010000U);   /* mask END_INT_EN */
  MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x110U), 0x1U);          /* W1C END_INT_ST */
  return Val;
}

/* Compute standard IEEE 802.3 CRC32 for AOSP bootloader_control v1 (matching android_bcb.c). */
STATIC
UINT32
MagiBcbCrc32 (
  IN CONST UINT8  *Data,
  IN UINTN        Len
  )
{
  UINT32  Crc;
  UINTN   i;
  UINTN   Bit;

  Crc = 0xFFFFFFFFU;
  for (i = 0; i < Len; i++) {
    Crc ^= (UINT32)Data[i];
    for (Bit = 0; Bit < 8U; Bit++) {
      if ((Crc & 1U) != 0U) {
        Crc = (Crc >> 1) ^ 0xEDB88320U;
      } else {
        Crc >>= 1;
      }
    }
  }
  return Crc ^ 0xFFFFFFFFU;
}

/* Helper: allocate an IoAlign-compliant buffer (EFI_BLOCK_IO_MEDIA.IoAlign contract). */
STATIC
VOID *
AllocAlignedIoBuffer (
  IN  UINTN  Size,
  IN  UINT32 IoAlign,
  OUT VOID   **RawBase
  )
{
  UINTN  Align;
  UINTN  Addr;
  VOID   *Buf;

  Align = (IoAlign > 16U) ? (UINTN)IoAlign : 16U;
  /* Round Align up to a power of two safely with overflow protection. */
  if ((Align & (Align - 1U)) != 0U) {
    UINTN  P2 = 16U;
    if (Align > (MAX_UINTN >> 1)) {
      *RawBase = NULL;
      return NULL;
    }
    while (P2 < Align) {
      P2 <<= 1;
    }
    Align = P2;
  }
  if (Size > (MAX_UINTN - Align)) {
    *RawBase = NULL;
    return NULL;
  }

  Buf = AllocateZeroPool (Size + Align);
  if (Buf == NULL) {
    *RawBase = NULL;
    return NULL;
  }
  *RawBase = Buf;
  Addr     = ((UINTN)Buf + (Align - 1U)) & ~(Align - 1U);
  return (VOID *)Addr;
}

/* Switch U-Boot libavb_ab AvbABData ("\0AB0", big-endian CRC32) at misc + 0x800 to slot _a (Android 13) and cold-reset. */
STATIC
BOOLEAN
SwitchMiscToAndroidAndReboot (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles;
  UINTN                  Count;
  UINTN                  Idx;
  EFI_BLOCK_IO_PROTOCOL  *RawDisk;
  VOID                   *HdrRaw;
  VOID                   *EntRaw;
  VOID                   *MiscRaw;
  UINT8                  *HdrSec;
  UINT8                  *EntBuf;
  UINT8                  *MiscSec;
  UINT32                 HdrSz;
  UINT32                 HdrCrcStored;
  UINT32                 HdrCrcCalc;
  UINT64                 PartLba;
  UINT32                 NumParts;
  UINT32                 PartSz;
  UINT64                 MiscStartLba;
  UINT64                 MiscEndLba;
  UINT32                 i;
  UINT32                 b;
  BOOLEAN                NonZeroGuid;
  UINT8                  HdrCopy[92];

  Handles      = NULL;
  Count        = 0;
  RawDisk      = NULL;
  MiscStartLba = 0;
  MiscEndLba   = 0;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return FALSE;
  }

  /* Scan ALL non-logical 512B disks (>512 MB), full 128-entry GPT (32 sectors = 16 KB),
   * using IoAlign-aligned buffers and validating GPT Header CRC32 + TypeGUID + EndLba. */
  for (Idx = 0; Idx < Count; Idx++) {
    EFI_BLOCK_IO_PROTOCOL  *Blk = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiBlockIoProtocolGuid, (VOID **)&Blk)) ||
        (Blk == NULL) || (Blk->Media == NULL) ||
        !Blk->Media->MediaPresent || Blk->Media->ReadOnly ||
        Blk->Media->LogicalPartition || (Blk->Media->BlockSize != 512U) ||
        (Blk->Media->LastBlock <= 1000000ULL)) {
      continue;
    }

    HdrRaw = NULL;
    EntRaw = NULL;
    HdrSec = (UINT8 *)AllocAlignedIoBuffer (512U, Blk->Media->IoAlign, &HdrRaw);
    EntBuf = (UINT8 *)AllocAlignedIoBuffer (512U * 32U, Blk->Media->IoAlign, &EntRaw);
    if ((HdrSec == NULL) || (EntBuf == NULL)) {
      if (HdrRaw != NULL) { FreePool (HdrRaw); }
      if (EntRaw != NULL) { FreePool (EntRaw); }
      continue;
    }

    Status = Blk->ReadBlocks (Blk, Blk->Media->MediaId, 1ULL, 512U, HdrSec);
    if (EFI_ERROR (Status) || (CompareMem (HdrSec, "EFI PART", 8) != 0)) {
      FreePool (HdrRaw);
      FreePool (EntRaw);
      continue;
    }

    UINT64  MyLba;
    UINT64  FirstUsableLba;
    UINT64  LastUsableLba;
    UINT32  PartArrayCrcStored;

    CopyMem (&HdrSz, HdrSec + 12, sizeof (HdrSz));
    CopyMem (&HdrCrcStored, HdrSec + 16, sizeof (HdrCrcStored));
    CopyMem (&MyLba, HdrSec + 24, sizeof (MyLba));
    CopyMem (&FirstUsableLba, HdrSec + 40, sizeof (FirstUsableLba));
    CopyMem (&LastUsableLba, HdrSec + 48, sizeof (LastUsableLba));
    CopyMem (&PartLba, HdrSec + 72, sizeof (PartLba));
    CopyMem (&NumParts, HdrSec + 80, sizeof (NumParts));
    CopyMem (&PartSz, HdrSec + 84, sizeof (PartSz));
    CopyMem (&PartArrayCrcStored, HdrSec + 88, sizeof (PartArrayCrcStored));
    if ((HdrSz != 92U) || (MyLba != 1ULL) || (PartLba != 2ULL) || (PartSz != 128U) ||
        (NumParts == 0U) || (NumParts > 128U) ||
        (FirstUsableLba < 34ULL) || (FirstUsableLba > LastUsableLba) ||
        (LastUsableLba > Blk->Media->LastBlock)) {
      FreePool (HdrRaw);
      FreePool (EntRaw);
      continue;
    }

    CopyMem (HdrCopy, HdrSec, 92U);
    ZeroMem (HdrCopy + 16, 4U);
    HdrCrcCalc = MagiBcbCrc32 (HdrCopy, 92U);
    if (HdrCrcCalc != HdrCrcStored) {
      FreePool (HdrRaw);
      FreePool (EntRaw);
      continue;
    }

    Status = Blk->ReadBlocks (Blk, Blk->Media->MediaId, PartLba, 512U * 32U, EntBuf);
    if (EFI_ERROR (Status) || (MagiBcbCrc32 (EntBuf, (UINTN)NumParts * (UINTN)PartSz) != PartArrayCrcStored)) {
      FreePool (HdrRaw);
      FreePool (EntRaw);
      continue;
    }

    for (i = 0; i < NumParts; i++) {
      CONST UINT8   *Ent  = EntBuf + i * 128U;
      CONST CHAR16  *Name = (CONST CHAR16 *)(Ent + 56U);
      NonZeroGuid = FALSE;
      for (b = 0; b < 16U; b++) {
        if (Ent[b] != 0U) {
          NonZeroGuid = TRUE;
          break;
        }
      }
      if (!NonZeroGuid) {
        continue;
      }
      if ((Name[0] == L'm') && (Name[1] == L'i') && (Name[2] == L's') &&
          (Name[3] == L'c') && (Name[4] == L'\0')) {
        CopyMem (&MiscStartLba, Ent + 32U, sizeof (MiscStartLba));
        CopyMem (&MiscEndLba, Ent + 40U, sizeof (MiscEndLba));
        if ((MiscStartLba >= FirstUsableLba) &&
            (LastUsableLba >= 4ULL) &&
            (MiscStartLba <= LastUsableLba - 4ULL) &&
            (MiscEndLba >= MiscStartLba + 4ULL) &&
            (MiscEndLba <= LastUsableLba)) {
          RawDisk = Blk;
        }
        break;
      }
    }

    FreePool (HdrRaw);
    FreePool (EntRaw);
    if (RawDisk != NULL) {
      break;
    }
  }
  FreePool (Handles);

  if ((RawDisk == NULL) || (MiscStartLba == 0ULL)) {
    return FALSE;
  }

  MiscRaw = NULL;
  MiscSec = (UINT8 *)AllocAlignedIoBuffer (512U, RawDisk->Media->IoAlign, &MiscRaw);
  if (MiscSec == NULL) {
    return FALSE;
  }

  /* Read misc + 4 sectors (offset 0x800 = libavb_ab AvbABData verified in DOOGEE U10 u-boot.elf). */
  Status = RawDisk->ReadBlocks (RawDisk, RawDisk->Media->MediaId, MiscStartLba + 4ULL, 512U, MiscSec);
  if (EFI_ERROR (Status)) {
    FreePool (MiscRaw);
    return FALSE;
  }

  /* Write exact libavb_ab AvbABData ("\0AB0", big-endian CRC32):
   * u-boot.elf slot_normalize() zeros any slot where BOTH tries_remaining > 0 AND successful_boot != 0!
   * Therefore verified bootable slots MUST use (tries_remaining=0, successful_boot=1). */
  ZeroMem (MiscSec, 32U);
  MiscSec[0]  = 0x00U; MiscSec[1] = 'A'; MiscSec[2] = 'B'; MiscSec[3] = '0'; /* "\0AB0" magic */
  MiscSec[4]  = 1U;    /* version_major = 1 */
  MiscSec[5]  = 0U;    /* version_minor = 0 */
  MiscSec[8]  = 15U; MiscSec[9]  = 0U; MiscSec[10] = 1U; MiscSec[11] = 0U;   /* slots[0] (_a): prio=15 tries=0 ok=1 */
  MiscSec[12] = 14U; MiscSec[13] = 0U; MiscSec[14] = 1U; MiscSec[15] = 0U;   /* slots[1] (_b): prio=14 tries=0 ok=1 */
  {
    UINT32  Crc = MagiBcbCrc32 (MiscSec, 28U);
    MiscSec[28] = (UINT8)((Crc >> 24) & 0xFFU);
    MiscSec[29] = (UINT8)((Crc >> 16) & 0xFFU);
    MiscSec[30] = (UINT8)((Crc >>  8) & 0xFFU);
    MiscSec[31] = (UINT8)( Crc        & 0xFFU);
  }

  Status = RawDisk->WriteBlocks (RawDisk, RawDisk->Media->MediaId, MiscStartLba + 4ULL, 512U, MiscSec);
  FreePool (MiscRaw);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }
  if (RawDisk->FlushBlocks != NULL) {
    (VOID)RawDisk->FlushBlocks (RawDisk);
  }

  DEBUG ((DEBUG_WARN, "MAGI_DUALBOOT: switched misc AvbABData -> slot _a (Android 13); resetting...\n"));
  gBS->Stall (250000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  return TRUE;
}

/* Query active linear BGRA framebuffer geometry via GOP; fail closed (0) if none is present. */
STATIC
VOID
GetActiveFramebuffer (
  OUT UINT64  *OutFbBase,
  OUT UINTN   *OutFbSize,
  OUT UINT32  *OutW,
  OUT UINT32  *OutH,
  OUT UINT32  *OutStride
  )
{
  EFI_STATUS                    Status;
  EFI_HANDLE                    *Handles;
  UINTN                         HandleCount;
  UINTN                         Idx;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;

  *OutFbBase = 0ULL;
  *OutFbSize = 0U;
  *OutW      = 0U;
  *OutH      = 0U;
  *OutStride = 0U;

  Handles     = NULL;
  HandleCount = 0U;
  Status      = gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return;
  }

  for (Idx = 0U; Idx < HandleCount; Idx++) {
    Gop = NULL;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop)) &&
        (Gop != NULL) && (Gop->Mode != NULL) && (Gop->Mode->Info != NULL) &&
        (Gop->Mode->Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) &&
        (Gop->Mode->FrameBufferBase != 0ULL) &&
        ((Gop->Mode->FrameBufferBase & 3ULL) == 0ULL) &&
        (Gop->Mode->Info->HorizontalResolution > 0U) &&
        (Gop->Mode->Info->VerticalResolution > 0U) &&
        (Gop->Mode->Info->PixelsPerScanLine >= Gop->Mode->Info->HorizontalResolution) &&
        (((UINT64)Gop->Mode->Info->PixelsPerScanLine * (UINT64)Gop->Mode->Info->VerticalResolution) <=
         ((UINT64)Gop->Mode->FrameBufferSize / 4ULL))) {
      *OutFbBase = (UINT64)Gop->Mode->FrameBufferBase;
      *OutFbSize = Gop->Mode->FrameBufferSize;
      *OutW      = Gop->Mode->Info->HorizontalResolution;
      *OutH      = Gop->Mode->Info->VerticalResolution;
      *OutStride = Gop->Mode->Info->PixelsPerScanLine;
      break;
    }
  }

  FreePool (Handles);
}

/* Non-destructive live silicon probe logged to console-ramoops-0 (zero photos needed). */
STATIC
VOID
ProbeRk3562Hardware (
  VOID
  )
{
  UINTN    T;
  UINT32   PmuSt;
  UINT32   IdleAck;
  UINT32   IdleSt;
  BOOLEAN  PmuPowered;
  BOOLEAN  GpuUnidled;
  UINT32   GpuId;
  UINT32   L2Feat;
  UINT32   MmuFeat;
  UINT32   JsPres;
  UINT32   ShaderLo;
  UINT64   FbBase;
  UINTN    FbSize;
  UINT32   FbW;
  UINT32   FbH;
  UINT32   FbLo;
  UINT32   Off;
  UINT32   VopHitOff;
  UINT32   AdcCh1;

  PmuSt      = 0xFFFFFFFFU;
  PmuPowered = FALSE;
  GpuUnidled = FALSE;
  GpuId      = 0U;
  L2Feat     = 0U;
  MmuFeat    = 0U;
  JsPres     = 0U;
  ShaderLo   = 0U;

  /* 1. Power on PMU pd_gpu@8 (0xFF258000, +0x210 BIT0=0) and clear GPU BIU idle (+0x110 BIT1=0)
   *    before touching Mali-G52 MMIO (0xFF320000). Never read 0xFF320000 if power/BIU handshake fails. */
  MmioWrite32 ((UINTN)(RK3562_PMU_GPU_BASE + RK3562_PMU_GPU_PWR_CON), 0x00010000U);
  for (T = 0; T < 5000U; T++) {
    PmuSt = MmioRead32 ((UINTN)(RK3562_PMU_GPU_BASE + RK3562_PMU_GPU_PWR_ST));
    if ((PmuSt & 1U) == 0U) {
      PmuPowered = TRUE;
      break;
    }
    MicroSecondDelay (2);
  }

  if (PmuPowered) {
    MmioWrite32 ((UINTN)(RK3562_PMU_GPU_BASE + RK3562_PMU_BIU_IDLE_REQ), 0x00020000U);
    for (T = 0; T < 5000U; T++) {
      IdleAck = MmioRead32 ((UINTN)(RK3562_PMU_GPU_BASE + RK3562_PMU_BIU_IDLE_ACK));
      IdleSt  = MmioRead32 ((UINTN)(RK3562_PMU_GPU_BASE + RK3562_PMU_BIU_IDLE_ST));
      if (((IdleAck & 2U) == 0U) && ((IdleSt & 2U) == 0U)) {
        GpuUnidled = TRUE;
        break;
      }
      MicroSecondDelay (2);
    }
  }

  if (PmuPowered && GpuUnidled) {
    GpuId    = MmioRead32 ((UINTN)(RK3562_MALI_GPU_BASE + MALI_REG_GPU_ID));
    L2Feat   = MmioRead32 ((UINTN)(RK3562_MALI_GPU_BASE + MALI_REG_L2_FEATURES));
    MmuFeat  = MmioRead32 ((UINTN)(RK3562_MALI_GPU_BASE + MALI_REG_MMU_FEATURES));
    JsPres   = MmioRead32 ((UINTN)(RK3562_MALI_GPU_BASE + MALI_REG_JS_PRESENT));
    ShaderLo = MmioRead32 ((UINTN)(RK3562_MALI_GPU_BASE + MALI_REG_SHADER_PRESENT_LO));
  }

  /* 2. Scan RK3562 VOP2 (0xFF400000, +0x1000..+0x1FFC inclusive) for active GOP framebuffer base. */
  {
    UINT32  FbStride;
    GetActiveFramebuffer (&FbBase, &FbSize, &FbW, &FbH, &FbStride);
    if (FbBase == 0ULL) {
      FbBase = FixedPcdGet64 (PcdRk3562DisplayFallbackFbBase);
    }
    (VOID)FbStride;
  }
  FbLo      = (UINT32)FbBase;
  VopHitOff = 0U;
  for (Off = 0x1000U; Off <= 0x1FFCU; Off += 4U) {
    if (MmioRead32 ((UINTN)(RK3562_VOP_BASE + Off)) == FbLo) {
      VopHitOff = Off;
      break;
    }
  }

  /* 3. Read 10-bit SARADC v2 Volume key baseline (skip clock-gated DW-MMC SDIO 0xFF890000). */
  AdcCh1 = ReadRk3562SaradcCh1 ();

  DEBUG ((
    DEBUG_WARN,
    "MAGI_PROBE: PMU_ST=%08x GPU_RDY=%u GPU_ID=%08x L2=%08x MMU=%08x JS=%08x SHADER=%08x VOP_MST=+0x%x ADC1=%u\n",
    PmuSt,
    (PmuPowered && GpuUnidled) ? 1U : 0U,
    GpuId,
    L2Feat,
    MmuFeat,
    JsPres,
    ShaderLo,
    VopHitOff,
    AdcCh1
    ));
}

/* Graphical 800x1280 Dual-Boot Picker: returns to boot Windows 11, or reboots into Android 13. */
STATIC
VOID
RunDualBootPicker (
  IN UINT64  FbBase,
  IN UINT32  W,
  IN UINT32  H,
  IN UINT32  Stride
  )
{
  UINT32  *Fb;
  UINT32  Tick;
  UINT32  TotalTicks;

  Fb         = (UINT32 *)(UINTN)FbBase;
  TotalTicks = 30U; /* 3.0 seconds @ 100 ms per tick */

  /* Deep slate background + top accent strip */
  FbFillRect (Fb, W, H, Stride, 0, 0, W, H, 0xFF0D1117U);
  FbFillRect (Fb, W, H, Stride, 0, 0, W, 8U, 0xFF38BDF8U);

  /* Header */
  FbDrawText (Fb, W, H, Stride, 76U, 120U, 4U, 0xFFF8FAFCU, "MAGI DUAL-BOOT");
  FbDrawText (Fb, W, H, Stride, 150U, 175U, 3U, 0xFF94A3B8U, "DOOGEE U10 RK3562");

  /* Card 1: Windows 11 ARM64 (default selected) */
  FbFillRect (Fb, W, H, Stride, 60U, 310U, 680U, 190U, 0xFF1E293BU);
  FbFillRect (Fb, W, H, Stride, 60U, 310U, 10U, 190U, 0xFF38BDF8U);
  FbDrawText (Fb, W, H, Stride, 100U, 355U, 4U, 0xFFFFFFFFU, "WINDOWS 11 ARM64");
  FbDrawText (Fb, W, H, Stride, 100U, 425U, 3U, 0xFF38BDF8U, "VOL+ OR WAIT TO BOOT");

  /* Card 2: Android 13 */
  FbFillRect (Fb, W, H, Stride, 60U, 540U, 680U, 190U, 0xFF161B22U);
  FbFillRect (Fb, W, H, Stride, 60U, 540U, 10U, 190U, 0xFF22C55EU);
  FbDrawText (Fb, W, H, Stride, 100U, 585U, 4U, 0xFFE2E8F0U, "ANDROID 13");
  FbDrawText (Fb, W, H, Stride, 100U, 655U, 3U, 0xFF22C55EU, "HOLD VOL- TO SWITCH");

  /* Progress bar frame */
  FbFillRect (Fb, W, H, Stride, 60U, 790U, 680U, 14U, 0xFF1E293BU);
  WriteBackDataCacheRange (Fb, (UINTN)((UINT64)Stride * (UINT64)H * 4ULL));

  {
    UINT32  VolUpHits   = 0U;
    UINT32  VolDownHits = 0U;

    for (Tick = 0; Tick < TotalTicks; Tick++) {
      UINT32  Adc = ReadRk3562SaradcCh1 ();
      UINT32  BarW = (680U * (Tick + 1U)) / TotalTicks;
      FbFillRect (Fb, W, H, Stride, 60U, 790U, BarW, 14U, 0xFF38BDF8U);
      if (790U < H) {
        UINT32  Rows = ((790U + 14U) <= H) ? 14U : (H - 790U);
        WriteBackDataCacheRange (Fb + (UINTN)790U * (UINTN)Stride, (UINTN)Rows * (UINTN)Stride * 4U);
      }

      if ((Adc >= 550U) && (Adc <= 900U)) {
        VolDownHits++;
        VolUpHits = 0U;
        if (VolDownHits >= 2U) {
          /* Volume Down (~767 on 10-bit SARADC) -> switch to Android 13 */
          FbFillRect (Fb, W, H, Stride, 60U, 540U, 680U, 190U, 0xFF14532DU);
          FbDrawText (Fb, W, H, Stride, 100U, 610U, 4U, 0xFFFFFFFFU, "SWITCHING TO ANDROID");
          if (540U < H) {
            UINT32  Rows = ((540U + 190U) <= H) ? 190U : (H - 540U);
            WriteBackDataCacheRange (Fb + (UINTN)540U * (UINTN)Stride, (UINTN)Rows * (UINTN)Stride * 4U);
          }
          if (SwitchMiscToAndroidAndReboot ()) {
            break;
          }
          /* Switch failed: report visibly instead of silently claiming Android switch. */
          FbFillRect (Fb, W, H, Stride, 60U, 540U, 680U, 190U, 0xFF7F1D1DU);
          FbDrawText (Fb, W, H, Stride, 100U, 610U, 3U, 0xFFFFFFFFU, "ANDROID SWITCH FAILED");
          if (540U < H) {
            UINT32  Rows = ((540U + 190U) <= H) ? 190U : (H - 540U);
            WriteBackDataCacheRange (Fb + (UINTN)540U * (UINTN)Stride, (UINTN)Rows * (UINTN)Stride * 4U);
          }
          DEBUG ((DEBUG_ERROR, "MAGI_DUALBOOT: SwitchMiscToAndroidAndReboot failed in picker\n"));
          gBS->Stall (1500000);
          VolDownHits = 0U;
        }
      } else if ((Adc < 250U) && (Tick >= 5U)) {
        /* Volume Up (~1 on 10-bit SARADC): require 0.5s visible picker + 2 consecutive samples. */
        VolUpHits++;
        VolDownHits = 0U;
        if (VolUpHits >= 2U) {
          break;
        }
      } else {
        VolUpHits   = 0U;
        VolDownHits = 0U;
      }
      gBS->Stall (100000); /* 100 ms */
    }
  }
}

STATIC
VOID
ConfigureRockchipDwcmshc (
  VOID
  )
{
  UINT16  EmmcCtrl;

  if (mEmmcBase == 0) {
    return;
  }

  /* Mark slot as soldered eMMC. */
  EmmcCtrl = MmioRead16 ((UINTN)(mEmmcBase + mVendorBase + DWCMSHC_EMMC_CTRL_OFF));
  EmmcCtrl |= (UINT16)DWCMSHC_CARD_IS_EMMC;
  MmioWrite16 ((UINTN)(mEmmcBase + mVendorBase + DWCMSHC_EMMC_CTRL_OFF), EmmcCtrl);

  /* Disable CMD_CONFLICT_CHECK (BIT0 of 0x508) and configure RK3562 DLL bypass for <= 52 MHz. */
  MmioWrite32 ((UINTN)(mEmmcBase + RK3562_DWCMSHC_DLL_CTRL), 0U);
  MmioAnd32 ((UINTN)(mEmmcBase + mVendorBase + DWCMSHC_HOST_CTRL3_OFF), ~(UINT32)BIT0);
  MmioWrite32 ((UINTN)(mEmmcBase + RK3562_DWCMSHC_DLL_CTRL), RK3562_DLL_CTRL_BYPASS);
  MmioWrite32 ((UINTN)(mEmmcBase + RK3562_DWCMSHC_DLL_RXCLK), RK3562_DLL_RXCLK_ORI_GATE);
  MmioWrite32 ((UINTN)(mEmmcBase + RK3562_DWCMSHC_DLL_TXCLK), 0U);
  MmioWrite32 ((UINTN)(mEmmcBase + RK3562_DWCMSHC_DLL_CMDOUT), 0U);
  MmioWrite32 ((UINTN)(mEmmcBase + RK3562_DWCMSHC_DLL_STRBIN), RK3562_DLL_STRBIN_BYPASS);
}

STATIC
EFI_STATUS
EFIAPI
Rk3562SdMmcCapability (
  IN     EFI_HANDLE  ControllerHandle,
  IN     UINT8       Slot,
  IN OUT VOID        *SdMmcHcSlotCapability,
  IN OUT UINT32      *BaseClkFreq
  )
{
  UINT64  Cap;

  (VOID)Slot;

  if (SdMmcHcSlotCapability == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if ((mEmmcHandle == NULL) || (ControllerHandle != mEmmcHandle)) {
    return EFI_SUCCESS;
  }

  CopyMem (&Cap, SdMmcHcSlotCapability, sizeof (Cap));

  /*
   * Force EmbeddedSlot (01b) for soldered eMMC; disable ADMA2 and SDMA (use 100% cache-coherent
   * CPU PIO mode to avoid Synopsys V4_EN/high-DRAM DMA quirks); disable HighSpeed/HS200/HS400
   * so bring-up runs cleanly in 8-bit Legacy SDR at 24 MHz (24 MB/s).
   */
  Cap = (Cap & ~SD_CAP_SLOT_TYPE_MASK) | SD_CAP_SLOT_TYPE_EMBEDDED;
  Cap &= ~(SD_CAP_ADMA2 | SD_CAP_SDMA | SD_CAP_HIGH_SPEED |
           SD_CAP_SYS_BUS_64_V4 | SD_CAP_SYS_BUS_64_V3 |
           SD_CAP_SDR50 | SD_CAP_SDR104 | SD_CAP_DDR50 |
           SD_CAP_TUNING_SDR50 | SD_CAP_HS400);
  Cap |= SD_CAP_BUS_WIDTH8;

  CopyMem (SdMmcHcSlotCapability, &Cap, sizeof (Cap));

  if ((BaseClkFreq != NULL) && (*BaseClkFreq == 0)) {
    *BaseClkFreq = 200U;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SetRockchipEmmcClock (
  IN UINT32  CruClkSelVal
  )
{
  UINTN    Timeout;
  UINT16   Clk;
  BOOLEAN  Stable;

  if (mEmmcBase == 0) {
    return EFI_DEVICE_ERROR;
  }

  /* Stop SDHCI card clock and clear internal divider (CRU supplies exact cclk_emmc). */
  MmioWrite16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF), 0U);
  MmioWrite32 ((UINTN)RK3562_CRU_CCLK_EMMC_REG, CruClkSelVal);
  MicroSecondDelay (20);

  ConfigureRockchipDwcmshc ();

  /* Enable internal clock with DIV=0, wait for stable, then enable SDCLK (SDHCI Sec. 3.2.1). */
  MmioWrite16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF), (UINT16)SDHCI_CLOCK_INT_EN);
  Stable = FALSE;
  for (Timeout = 0; Timeout < 20000U; Timeout++) {
    Clk = MmioRead16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF));
    if ((Clk != 0xFFFFU) && ((Clk & SDHCI_CLOCK_INT_STABLE) != 0)) {
      Stable = TRUE;
      break;
    }
    MicroSecondDelay (1);
  }
  if (!Stable) {
    DEBUG ((DEBUG_ERROR, "Rk3562DevicesDxe: eMMC internal clock failed to stabilize (CRU=0x%x)\n", CruClkSelVal));
    return EFI_TIMEOUT;
  }
  MmioOr16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF), (UINT16)SDHCI_CLOCK_SDCLK_ENABLE);
  return EFI_SUCCESS;
}

STATIC
VOID
PulseEmmcHardwareReset (
  VOID
  )
{
  UINT16  EmmcCtrl;

  if (mEmmcBase == 0) {
    return;
  }

  /* Pulse eMMC RST_N low so the soldered device cleanly leaves U-Boot HS400 200 MHz mode. */
  EmmcCtrl = MmioRead16 ((UINTN)(mEmmcBase + mVendorBase + DWCMSHC_EMMC_CTRL_OFF));
  EmmcCtrl |= (UINT16)(DWCMSHC_CARD_IS_EMMC | DWCMSHC_EMMC_RST_N_OE);
  EmmcCtrl &= (UINT16)~DWCMSHC_EMMC_RST_N;
  MmioWrite16 ((UINTN)(mEmmcBase + mVendorBase + DWCMSHC_EMMC_CTRL_OFF), EmmcCtrl);
  MicroSecondDelay (50);
  EmmcCtrl |= (UINT16)DWCMSHC_EMMC_RST_N;
  MmioWrite16 ((UINTN)(mEmmcBase + mVendorBase + DWCMSHC_EMMC_CTRL_OFF), EmmcCtrl);
  MicroSecondDelay (500);
}

STATIC
EFI_STATUS
EFIAPI
Rk3562SdMmcNotifyPhase (
  IN     EFI_HANDLE               ControllerHandle,
  IN     UINT8                    Slot,
  IN     EDKII_SD_MMC_PHASE_TYPE  PhaseType,
  IN OUT VOID                     *PhaseData
  )
{
  EDKII_SD_MMC_OPERATING_PARAMETERS  *Op;
  EFI_STATUS                         Status;
  UINT32                             CruBefore;

  (VOID)Slot;

  if ((mEmmcHandle == NULL) || (ControllerHandle != mEmmcHandle)) {
    return EFI_SUCCESS;
  }

  switch (PhaseType) {
    case EdkiiSdMmcResetPost:
      ConfigureRockchipDwcmshc ();
      PulseEmmcHardwareReset ();
      return EFI_SUCCESS;

    case EdkiiSdMmcInitHostPre:
      /* Leave PERI_CRU at U-Boot's 200 MHz during SdMmcHcInitHost() so its internal
       * 400 KHz divider calculation does not divide an already-400 KHz clock down to ~800 Hz.
       * EdkiiSdMmcInitHostPost sets PERI_CRU to 400 KHz with SDHCI DIV=0 immediately after. */
      return EFI_SUCCESS;

    case EdkiiSdMmcInitHostPost:
      /*
       * On RK3562 DWCMSHC, cclk_emmc comes from PERI_CRU (0xFF130148), NOT the SDHCI
       * 0x2C divider. Ensure CRU is at 400 KHz (24 MHz / 60), DLL bypass + RXCLK_ORI_GATE
       * are configured, and SDCLK is enabled with DIV=0 after clock-stable lock.
       */
      CruBefore = MmioRead32 ((UINTN)RK3562_CRU_CCLK_EMMC_REG);
      Status    = SetRockchipEmmcClock (RK3562_CRU_CCLK_EMMC_400KHZ);
      DEBUG ((
        DEBUG_WARN,
        "INITHOSTPOST: st=%r CRU=%04x->%04x CLK=%04x PWR=%02x EMMC=%04x PRES=%08x\n",
        Status,
        CruBefore & 0xFFFFU,
        MmioRead32 ((UINTN)RK3562_CRU_CCLK_EMMC_REG) & 0xFFFFU,
        MmioRead16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF)),
        MmioRead8 ((UINTN)(mEmmcBase + 0x29U)),
        MmioRead16 ((UINTN)(mEmmcBase + mVendorBase + DWCMSHC_EMMC_CTRL_OFF)),
        MmioRead32 ((UINTN)(mEmmcBase + 0x24U))
        ));
      return Status;

    case EdkiiSdMmcSwitchClockFreqPost:
      /* Step CRU cclk_emmc according to requested bus mode (24 MHz for 8-bit Legacy/HS SDR). */
      {
        UINT32  TargetCru = RK3562_CRU_CCLK_EMMC_24MHZ;
        if (PhaseData != NULL) {
          SD_MMC_BUS_MODE  Mode = *(SD_MMC_BUS_MODE *)PhaseData;
          if ((Mode != SdMmcMmcLegacy) && (Mode != SdMmcMmcHsSdr) && (Mode != SdMmcSdDs)) {
            DEBUG ((DEBUG_WARN, "SWITCHCLKPOST: unsupported mode %u, staying at 400KHz\n", (UINT32)Mode));
            TargetCru = RK3562_CRU_CCLK_EMMC_400KHZ;
          }
        }
        Status = SetRockchipEmmcClock (TargetCru);
        DEBUG ((
          DEBUG_WARN,
          "SWITCHCLKPOST: st=%r CRU=%04x CLK=%04x\n",
          Status,
          MmioRead32 ((UINTN)RK3562_CRU_CCLK_EMMC_REG) & 0xFFFFU,
          MmioRead16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF))
          ));
        return Status;
      }

    case EdkiiSdMmcGetOperatingParam:
      if (PhaseData != NULL) {
        Op = (EDKII_SD_MMC_OPERATING_PARAMETERS *)PhaseData;
        Op->BusWidth            = 8;
        Op->ClockFreq           = 24;
        Op->DriverStrength.Emmc = EmmcDriverStrengthIgnore;
      }
      return EFI_SUCCESS;

    default:
      return EFI_SUCCESS;
  }
}

STATIC EDKII_SD_MMC_OVERRIDE  mRk3562SdMmcOverride = {
  EDKII_SD_MMC_OVERRIDE_PROTOCOL_VERSION,
  Rk3562SdMmcCapability,
  Rk3562SdMmcNotifyPhase
};

STATIC
BOOLEAN
FileExistsOnFs (
  IN EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs,
  IN CHAR16                           *Path
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *File;

  Root   = NULL;
  File   = NULL;
  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return FALSE;
  }

  Status = Root->Open (Root, &File, Path, EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (Status) && (File != NULL)) {
    File->Close (File);
    Root->Close (Root);
    return TRUE;
  }

  Root->Close (Root);
  return FALSE;
}

STATIC
BOOLEAN
DeleteFileOnFs (
  IN EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs,
  IN CHAR16                           *Path
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *File;

  Root   = NULL;
  File   = NULL;
  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return FALSE;
  }

  Status = Root->Open (Root, &File, Path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
  if (!EFI_ERROR (Status) && (File != NULL)) {
    Status = File->Delete (File);
    Root->Close (Root);
    return (Status == EFI_SUCCESS);
  }

  Root->Close (Root);
  return FALSE;
}

STATIC
BOOLEAN
CreateFlagFileOnFs (
  IN EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs,
  IN CHAR16                           *Path
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *File;
  UINT8              Marker;
  UINTN              Sz;

  Root   = NULL;
  File   = NULL;
  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return FALSE;
  }

  Status = Root->Open (
             Root,
             &File,
             Path,
             EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
             0
             );
  if (!EFI_ERROR (Status) && (File != NULL)) {
    BOOLEAN  Ok;

    Marker = '1';
    Sz     = 1;
    Status = File->Write (File, &Sz, &Marker);
    Ok     = (!EFI_ERROR (Status) && (Sz == 1U));
    if (Ok) {
      Status = File->Flush (File);
      Ok     = !EFI_ERROR (Status);
    }
    File->Close (File);
    Root->Close (Root);
    return Ok;
  }

  Root->Close (Root);
  return FALSE;
}

STATIC
VOID
DumpLogFileToRamoops (
  IN EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs,
  IN CHAR16                           *Path
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *File;
  CHAR8              Chunk[201];
  UINTN              Total;
  UINTN              ReadSz;

  Root   = NULL;
  File   = NULL;
  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return;
  }

  Status = Root->Open (Root, &File, Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    DEBUG ((DEBUG_WARN, "MAGI_WINPE_LOG: %s not present on ESP\n", Path));
    Root->Close (Root);
    return;
  }

  DEBUG ((DEBUG_WARN, "=== MAGI_WINPE_LOG_BEGIN ===\n"));
  Total = 0;
  while (Total < 49152U) {
    ReadSz = 200U;
    Status = File->Read (File, &ReadSz, Chunk);
    if (EFI_ERROR (Status) || (ReadSz == 0U)) {
      break;
    }
    if (ReadSz > 200U) {
      ReadSz = 200U;
    }
    Chunk[ReadSz] = '\0';
    DEBUG ((DEBUG_WARN, "%a", Chunk));
    Total += ReadSz;
  }
  DEBUG ((DEBUG_WARN, "\n=== MAGI_WINPE_LOG_END (%u bytes) ===\n", (UINT32)Total));
  File->Close (File);
  Root->Close (Root);
}

STATIC
VOID
EFIAPI
Rk3562ReadyToBootDiag (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            BlkCount;
  UINTN                            FsCount;
  UINTN                            Idx;
  EFI_BLOCK_IO_PROTOCOL            *BlkIo;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_HANDLE                       ChosenFs;
  UINT64                           FbBase;
  UINTN                            FbSize;
  UINT32                           W;
  UINT32                           H;

  (VOID)Event;
  (VOID)Context;

  if (mAutoBootAttempted) {
    return;
  }

  BlkCount = 0;
  Handles  = NULL;
  Status   = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &BlkCount, &Handles);
  DEBUG ((DEBUG_WARN, "MAGI_READY_TO_BOOT: BlkIo=%u (%r)\n", (UINT32)BlkCount, Status));
  if (!EFI_ERROR (Status) && (Handles != NULL)) {
    for (Idx = 0; Idx < BlkCount; Idx++) {
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiBlockIoProtocolGuid, (VOID **)&BlkIo)) &&
          (BlkIo != NULL) && (BlkIo->Media != NULL)) {
        DEBUG ((
          DEBUG_WARN,
          "  BLK[%u]: BlkSz=%u LastBlk=%lu Logical=%u\n",
          (UINT32)Idx,
          BlkIo->Media->BlockSize,
          BlkIo->Media->LastBlock,
          BlkIo->Media->LogicalPartition ? 1U : 0U
          ));
      }
    }
    FreePool (Handles);
  }

  FsCount  = 0;
  Handles  = NULL;
  ChosenFs = NULL;
  Status   = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &FsCount, &Handles);
  DEBUG ((DEBUG_WARN, "MAGI_READY_TO_BOOT: SimpleFs=%u (%r)\n", (UINT32)FsCount, Status));
  if (!EFI_ERROR (Status) && (Handles != NULL)) {
    for (Idx = 0; Idx < FsCount; Idx++) {
      Fs = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) && (Fs != NULL)) {
        if (FileExistsOnFs (Fs, L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi")) {
          ChosenFs = Handles[Idx];
          DEBUG ((DEBUG_WARN, "  FS[%u]: found \\EFI\\Microsoft\\Boot\\bootmgfw.efi\n", (UINT32)Idx));
          break;
        }
        if ((ChosenFs == NULL) && FileExistsOnFs (Fs, L"\\EFI\\BOOT\\BOOTAA64.EFI")) {
          ChosenFs = Handles[Idx];
          DEBUG ((DEBUG_WARN, "  FS[%u]: found \\EFI\\BOOT\\BOOTAA64.EFI\n", (UINT32)Idx));
        }
      }
    }
    FreePool (Handles);
  }

  if (ChosenFs != NULL) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *ChosenFsProto = NULL;

    mAutoBootAttempted = TRUE;
    if (!EFI_ERROR (gBS->HandleProtocol (ChosenFs, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&ChosenFsProto)) &&
        (ChosenFsProto != NULL)) {
      /* Echo any existing \magi_live_log.txt into ramoops once for zero-photo telemetry. */
      if (FileExistsOnFs (ChosenFsProto, L"\\magi_live_log.txt")) {
        DumpLogFileToRamoops (ChosenFsProto, L"\\magi_live_log.txt");
      }
      /* Zero-photo WinPE telemetry handoff: if previous WinPE run armed the dump flag,
       * consume the flag and autonomously return to Android 13. If switch fails, fall through
       * so FB overlay is still silenced and display is cleared cleanly before BDS boots. */
      if (FileExistsOnFs (ChosenFsProto, L"\\magi_dump_and_android.flag")) {
        BOOLEAN  Deleted = DeleteFileOnFs (ChosenFsProto, L"\\magi_dump_and_android.flag");
        if (!Deleted) {
          DEBUG ((DEBUG_ERROR, "MAGI_TELEMETRY_DUMP_DONE: failed to delete \\magi_dump_and_android.flag; skipping auto-return\n"));
        } else {
          DEBUG ((DEBUG_WARN, "MAGI_TELEMETRY_DUMP_DONE: switching back to Android 13...\n"));
          if (SwitchMiscToAndroidAndReboot ()) {
            return;
          }
          DEBUG ((DEBUG_ERROR, "MAGI_TELEMETRY_DUMP_DONE: SwitchMiscToAndroidAndReboot failed; continuing boot\n"));
        }
      }
      /* One-shot WinPE test arming: delete oneshot flag and pre-arm dump flag BEFORE WinPE boots,
       * so even if WinPE storage fails to mount, wpeutil reboot cleanly returns to Android 13. */
      if (FileExistsOnFs (ChosenFsProto, L"\\magi_oneshot_winpe.flag")) {
        BOOLEAN  DelOk = DeleteFileOnFs (ChosenFsProto, L"\\magi_oneshot_winpe.flag");
        BOOLEAN  ArmOk = CreateFlagFileOnFs (ChosenFsProto, L"\\magi_dump_and_android.flag");
        if (!DelOk) {
          DEBUG ((DEBUG_ERROR, "MAGI_ONESHOT: failed to delete \\magi_oneshot_winpe.flag\n"));
        }
        if (ArmOk) {
          DEBUG ((DEBUG_WARN, "MAGI_ONESHOT: armed auto-return telemetry dump for next reboot\n"));
        } else {
          DEBUG ((DEBUG_ERROR, "MAGI_ONESHOT: failed to create \\magi_dump_and_android.flag\n"));
        }
      }
    }
    DEBUG ((DEBUG_WARN, "MAGI_AUTOBOOT: silencing FB overlay and handing off to BDS at TPL_APPLICATION...\n"));
    {
      EFI_GUID    LogGuid = { 0x4D414749U, 0x0000U, 0x0000U, { 0, 0, 0, 0, 0, 0, 0, 1 } };
      CHAR8       Ping[12] = "MAGI_RT=OK\n";
      UINT32      StBefore = *(volatile UINT32 *)(UINTN)RK3562_RAMOOPS_RT_STATUS_ADDR;
      EFI_STATUS  RtSt     = gRT->SetVariable (
                                    L"MagiLog",
                                    &LogGuid,
                                    EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                                    11U,
                                    Ping
                                    );
      UINT32      StAfter  = *(volatile UINT32 *)(UINTN)RK3562_RAMOOPS_RT_STATUS_ADDR;
      DEBUG ((DEBUG_WARN, "MAGI_RT_SELFCHECK: SetVariable=%r fn=0x%lx st=%u->%u\n", RtSt, (UINT64)(UINTN)gRT->SetVariable, StBefore, StAfter));
    }

    /* Show Dual-Boot Picker on the active linear BGRA framebuffer and clear it before BDS handoff. */
    {
      UINT32  Stride;
      UINT64  FbPixels;
      UINT64  FbBytes;

      GetActiveFramebuffer (&FbBase, &FbSize, &W, &H, &Stride);
      FbPixels = (UINT64)Stride * (UINT64)H;
      if ((FbBase != 0ULL) && (Stride >= W) && (W > 0U) && (H > 0U) && (FbPixels <= ((UINT64)FbSize / 4ULL))) {
        FbBytes = FbPixels * 4ULL;
        RunDualBootPicker (FbBase, W, H, Stride);
        SetMem32 ((VOID *)(UINTN)FbBase, (UINTN)FbBytes, 0xFF000000u);
        WriteBackDataCacheRange ((VOID *)(UINTN)FbBase, (UINTN)FbBytes);
      }
    }
    /* Return cleanly so EfiBootManagerBoot() loads and starts \EFI\BOOT\BOOTAA64.EFI at TPL_APPLICATION. */
    return;
  }

  /*
   * Zero-photo USB telemetry: if no FAT32 bootable filesystem is mounted yet,
   * automatically warm-reboot to Android so the host reads full UEFI logs from
   * /sys/fs/pstore/console-ramoops-0 via ADB (and can immediately flash cache).
   */
  if (FsCount == 0) {
    mAutoBootAttempted = TRUE;
    DEBUG ((DEBUG_WARN, "MAGI_READY_TO_BOOT: no ESP yet -> switching to Android/pstore in 2s...\n"));
    gBS->Stall (2000000);
    if (!SwitchMiscToAndroidAndReboot ()) {
      gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
    }
  }
}

EFI_STATUS
EFIAPI
Rk3562DevicesInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  OverrideHandle;
  EFI_EVENT   ReadyEvent;
  UINT16      VendorPtr;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  /*
   * Prepare RK3562 Synopsys DWC3 (0xFE500000) for Windows inbox ufxsynopsys.sys (ACPI\INT3445):
   * - If GCTL == 0xFFFFFFFF (clock/power gated): skip all DWC3 writes cleanly.
   * - If already in Device mode (e.g. active U-Boot fastboot session): un-suspend UTMI PHY,
   *   mask DEVTEN & GEVNTSIZ(0), drain GEVNTCOUNT(0), clear DCTL.RUN_STOP/KEEP_CONNECT/ULSTCHNGREQ,
   *   poll DSTS.DEVCTRLHLT up to 500 ms while draining GEVNTCOUNT(0) (without forcing DCTL.CSFTRST).
   *   Only if Halted: set GEVNTSIZ(0)=BIT31 (size=0, masked), re-drain GEVNTCOUNT(0), then clear
   *   GEVNTADRLO/HI(0), force GCTL.PRTCAPDIR=2 (Device) and DCFG.DEVSPD=0 (HS 2.0).
   * - On cold boot (not in Device mode): never touch xHCI MMIO (0xFE500000) or DCTL.CSFTRST;
   *   only select GCTL.PRTCAPDIR=2 (Device), clear GUSB2PHYCFG(0).SUSPHY=0 (+100 us settle),
   *   and program DCFG.DEVSPD=0, leaving full core/PHY reset to Windows ufxsynopsys.sys.
   */
  {
    UINTN   UsbBase = (UINTN)FixedPcdGet64 (PcdRk3562UsbXhciBase);
    UINT32  Gctl;
    UINT32  Gsts;
    UINT32  PrtCap;
    UINT32  CurMod;
    UINT32  EvtRaw;
    UINTN   Timeout;

    DEBUG ((DEBUG_WARN, "DWC3_PRE\n"));
    if (UsbBase != 0U) {
      Gctl = MmioRead32 (UsbBase + 0xC110U);
      if (Gctl == 0xFFFFFFFFU) {
        DEBUG ((DEBUG_ERROR, "DWC3: GCTL=0xFFFFFFFF (clock/power gated); skipping DWC3 init\n"));
      } else {
        Gsts   = MmioRead32 (UsbBase + 0xC118U);
        PrtCap = (Gctl >> 12) & 0x3U;
        CurMod = Gsts & 0x3U;

        if ((PrtCap == 0x2U) || ((PrtCap == 0x3U) && (CurMod == 0x0U))) {
          BOOLEAN  Halted = FALSE;

          MmioAnd32 (UsbBase + 0xC200U, ~(UINT32)BIT6);
          MicroSecondDelay (100);
          MmioWrite32 (UsbBase + 0xC708U, 0U);
          MmioOr32 (UsbBase + 0xC408U, (UINT32)BIT31);
          EvtRaw = MmioRead32 (UsbBase + 0xC40CU) & ((UINT32)BIT31 | 0xFFFFU);
          if (EvtRaw != 0U) {
            MmioWrite32 (UsbBase + 0xC40CU, EvtRaw);
          }
          MmioAnd32 (UsbBase + 0xC704U, ~(UINT32)(BIT31 | BIT19 | (0xFU << 5)));
          for (Timeout = 0; Timeout < 500U; Timeout++) {
            EvtRaw = MmioRead32 (UsbBase + 0xC40CU) & ((UINT32)BIT31 | 0xFFFFU);
            if (EvtRaw != 0U) {
              MmioWrite32 (UsbBase + 0xC40CU, EvtRaw);
            }
            {
              UINT32  Dsts = MmioRead32 (UsbBase + 0xC70CU);
              if ((Dsts != 0xFFFFFFFFU) && ((Dsts & (UINT32)BIT22) != 0U)) {
                Halted = TRUE;
                break;
              }
            }
            MicroSecondDelay (1000);
          }
          if (Halted) {
            MmioWrite32 (UsbBase + 0xC408U, (UINT32)BIT31);
            EvtRaw = MmioRead32 (UsbBase + 0xC40CU) & ((UINT32)BIT31 | 0xFFFFU);
            if (EvtRaw != 0U) {
              MmioWrite32 (UsbBase + 0xC40CU, EvtRaw);
            }
            MmioWrite32 (UsbBase + 0xC400U, 0U);
            MmioWrite32 (UsbBase + 0xC404U, 0U);
            if (PrtCap != 0x2U) {
              MmioAndThenOr32 (UsbBase + 0xC110U, ~(UINT32)(0x3U << 12), (UINT32)(0x2U << 12));
            }
            MmioAnd32 (UsbBase + 0xC700U, ~(UINT32)0x7U);
          } else {
            DEBUG ((DEBUG_ERROR, "DWC3: DEVCTRLHLT timeout after 500 ms; preserving GEVNTADR0\n"));
          }
        } else {
          MmioAndThenOr32 (UsbBase + 0xC110U, ~(UINT32)(0x3U << 12), (UINT32)(0x2U << 12));
          MmioAnd32 (UsbBase + 0xC200U, ~(UINT32)BIT6);
          MicroSecondDelay (100);
          MmioAnd32 (UsbBase + 0xC700U, ~(UINT32)0x7U);
        }

        DEBUG ((
          DEBUG_WARN,
          "DWC3_POST GCTL=%08x GSTS=%08x\n",
          MmioRead32 (UsbBase + 0xC110U),
          MmioRead32 (UsbBase + 0xC118U)
          ));
      }
    }
  }

  /* Run non-destructive live silicon probe (PMU pd_gpu@8, Mali GPU_ID, VOP2 window, SDIO, SARADC). */
  ProbeRk3562Hardware ();

  mEmmcBase = FixedPcdGet64 (PcdRk3562EmmcBase);
  if (mEmmcBase == 0ULL) {
    DEBUG ((DEBUG_ERROR, "Rk3562DevicesDxe: PcdRk3562EmmcBase is 0; skipping eMMC registration\n"));
  } else {
    VendorPtr = MmioRead16 ((UINTN)(mEmmcBase + SDHCI_P_VENDOR_SPECIFIC_AREA)) & 0x0FFFU;
    if ((VendorPtr >= 0x100U) && (VendorPtr <= 0x700U)) {
      mVendorBase = VendorPtr;
    }

    DEBUG ((
      DEBUG_WARN,
      "EMMC@0x%lx VER=%x VOFF=%x CAP0=%08x CAP1=%08x PRES=%08x\n",
      mEmmcBase,
      MmioRead16 ((UINTN)(mEmmcBase + 0xFEU)),
      VendorPtr,
      MmioRead32 ((UINTN)(mEmmcBase + 0x40U)),
      MmioRead32 ((UINTN)(mEmmcBase + 0x44U)),
      MmioRead32 ((UINTN)(mEmmcBase + 0x24U))
      ));

    ConfigureRockchipDwcmshc ();

    /* Register internal eMMC Synopsys DW-MSHC SDHCI controller (0xFF870000, 64 KB). */
    Status = RegisterNonDiscoverableMmioDevice (
               NonDiscoverableDeviceTypeSdhci,
               NonDiscoverableDeviceDmaTypeNonCoherent,
               NULL,
               &mEmmcHandle,
               1,
               mEmmcBase,
               (UINTN)RK3562_EMMC_SDHCI_SIZE
               );
    if (EFI_ERROR (Status) || (mEmmcHandle == NULL)) {
      DEBUG ((DEBUG_ERROR, "Rk3562DevicesDxe: eMMC SDHCI registration returned %r; skipping SdMmcOverride\n", Status));
    } else {
      /* Install global SD/MMC override only after eMMC handle is valid so we never hijack other controllers. */
      OverrideHandle = NULL;
      Status = gBS->InstallMultipleProtocolInterfaces (
                      &OverrideHandle,
                      &gEdkiiSdMmcOverrideProtocolGuid,
                      &mRk3562SdMmcOverride,
                      NULL
                      );
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "Rk3562DevicesDxe: SdMmcOverride install failed: %r\n", Status));
      }
    }
  }

  ReadyEvent = NULL;
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  Rk3562ReadyToBootDiag,
                  NULL,
                  &gEfiEventReadyToBootGuid,
                  &ReadyEvent
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Rk3562DevicesDxe: CreateEventEx(ReadyToBoot) failed: %r\n", Status));
  }

  return EFI_SUCCESS;
}
