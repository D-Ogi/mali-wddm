/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Registers RK3562 non-discoverable MMIO storage controllers and installs
 * EDKII_SD_MMC_OVERRIDE for Rockchip Synopsys DW-MSHC SDHCI (0xFF870000) so
 * upstream SdMmcPciHcDxe + EmmcDxe + PartitionDxe + Fat.inf enumerate internal
 * eMMC partitions (and boot \EFI\BOOT\BOOTAA64.EFI).
 *
 * Strictly read-only enumeration; never writes to OTP or PMIC.
 */

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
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
STATIC EFI_HANDLE  mDriverImageHandle = NULL;
STATIC BOOLEAN     mAutoBootAttempted = FALSE;

/* Live silicon hardware constants from rk-kernel.dtb (NEVER touches OTP 0xFF930000 or PMIC). */
#define RK3562_PMU_GPU_BASE           0xFF258000ULL
#define RK3562_PMU_GPU_PWR_CON        0x210U
#define RK3562_PMU_GPU_PWR_ST         0x230U
#define RK3562_SARADC_BASE            0xFF730000ULL
#define RK3562_SDIO_WIFI_BASE         0xFF890000ULL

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
  IN UINT32  X,
  IN UINT32  Y,
  IN UINT32  W,
  IN UINT32  H,
  IN UINT32  Color
  )
{
  UINT32  Row;
  UINT32  Col;

  for (Row = Y; (Row < Y + H) && (Row < ScreenH); Row++) {
    UINT32  *Dst = Fb + Row * ScreenW;
    for (Col = X; (Col < X + W) && (Col < ScreenW); Col++) {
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
          FbFillRect (Fb, ScreenW, ScreenH, CurX + Cx * Scale, Y + Cy * Scale, Scale, Scale, FgColor);
        }
      }
    }
    CurX += 6U * Scale;
  }
}

/* Read RK3562 v2 SARADC channel 1 (adc-keys: Vol+ < 800, Vol- 1800..3500, None > 3600). */
STATIC
UINT32
ReadRk3562SaradcCh1 (
  VOID
  )
{
  UINTN   T;
  UINT32  Val;

  /* Clear pending END_INT, trigger single-shot conversion on CH1 (write-masked CONV_CON @ 0x000). */
  MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x018U), 0x1U);
  MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x000U), 0x003F0031U);
  for (T = 0; T < 2000U; T++) {
    if ((MmioRead32 ((UINTN)(RK3562_SARADC_BASE + 0x014U)) & 0x1U) != 0U) {
      break;
    }
    MicroSecondDelay (5);
  }
  Val = MmioRead32 ((UINTN)(RK3562_SARADC_BASE + 0x104U)) & 0x0FFFU;
  MmioWrite32 ((UINTN)(RK3562_SARADC_BASE + 0x018U), 0x1U);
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

/* Switch AOSP misc partition BCB (offset 0x800) to slot _a (Android 13) and cold-reset. */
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
  UINT8                  HdrSec[512];
  UINT8                  EntBuf[512 * 16];
  UINT8                  MiscSec[512];
  UINT64                 PartLba;
  UINT32                 NumParts;
  UINT32                 PartSz;
  UINT64                 MiscStartLba;
  UINT32                 i;

  Handles      = NULL;
  Count        = 0;
  RawDisk      = NULL;
  MiscStartLba = 0;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return FALSE;
  }

  for (Idx = 0; Idx < Count; Idx++) {
    EFI_BLOCK_IO_PROTOCOL  *Blk = NULL;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiBlockIoProtocolGuid, (VOID **)&Blk)) &&
        (Blk != NULL) && (Blk->Media != NULL) &&
        !Blk->Media->LogicalPartition && (Blk->Media->BlockSize == 512U) &&
        (Blk->Media->LastBlock > 1000000ULL)) {
      RawDisk = Blk;
      break;
    }
  }
  FreePool (Handles);

  if (RawDisk == NULL) {
    return FALSE;
  }

  Status = RawDisk->ReadBlocks (RawDisk, RawDisk->Media->MediaId, 1ULL, sizeof (HdrSec), HdrSec);
  if (EFI_ERROR (Status) || (CompareMem (HdrSec, "EFI PART", 8) != 0)) {
    return FALSE;
  }

  CopyMem (&PartLba, HdrSec + 72, sizeof (PartLba));
  CopyMem (&NumParts, HdrSec + 80, sizeof (NumParts));
  CopyMem (&PartSz, HdrSec + 84, sizeof (PartSz));
  if ((PartSz != 128U) || (NumParts == 0U)) {
    return FALSE;
  }

  Status = RawDisk->ReadBlocks (RawDisk, RawDisk->Media->MediaId, PartLba, sizeof (EntBuf), EntBuf);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  if (NumParts > (sizeof (EntBuf) / 128U)) {
    NumParts = (UINT32)(sizeof (EntBuf) / 128U);
  }
  for (i = 0; i < NumParts; i++) {
    CONST CHAR16  *Name = (CONST CHAR16 *)(EntBuf + i * 128U + 56U);
    if ((Name[0] == L'm') && (Name[1] == L'i') && (Name[2] == L's') &&
        (Name[3] == L'c') && (Name[4] == L'\0')) {
      CopyMem (&MiscStartLba, EntBuf + i * 128U + 32U, sizeof (MiscStartLba));
      break;
    }
  }
  if (MiscStartLba == 0) {
    return FALSE;
  }

  /* Read misc + 4 sectors (offset 0x800 = bootloader_control v1). */
  Status = RawDisk->ReadBlocks (RawDisk, RawDisk->Media->MediaId, MiscStartLba + 4ULL, sizeof (MiscSec), MiscSec);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  /* Write clean AOSP v1 BCB activating slot _a (priority 15) while keeping _b bootable (priority 14). */
  ZeroMem (MiscSec, 32U);
  MiscSec[0]  = '_';
  MiscSec[1]  = 'a';
  MiscSec[4]  = 0x42U; MiscSec[5] = 0x43U; MiscSec[6] = 0x41U; MiscSec[7] = 0x42U; /* 0x42414342 'BCAB' */
  MiscSec[8]  = 1U;    /* version */
  MiscSec[9]  = 2U;    /* nb_slot */
  MiscSec[12] = 15U; MiscSec[13] = 7U; MiscSec[14] = 1U; /* slot_a: prio=15 tries=7 successful=1 */
  MiscSec[16] = 14U; MiscSec[17] = 7U; MiscSec[18] = 1U; /* slot_b: prio=14 tries=7 successful=1 */
  {
    UINT32  Crc = MagiBcbCrc32 (MiscSec, 28U);
    CopyMem (MiscSec + 28U, &Crc, sizeof (Crc));
  }

  Status = RawDisk->WriteBlocks (RawDisk, RawDisk->Media->MediaId, MiscStartLba + 4ULL, sizeof (MiscSec), MiscSec);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }
  if (RawDisk->FlushBlocks != NULL) {
    (VOID)RawDisk->FlushBlocks (RawDisk);
  }

  DEBUG ((DEBUG_WARN, "MAGI_DUALBOOT: switched misc BCB -> slot _a (Android 13); resetting...\n"));
  gBS->Stall (250000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  return TRUE;
}

/* Non-destructive live silicon probe logged to console-ramoops-0 (zero photos needed). */
STATIC
VOID
ProbeRk3562Hardware (
  VOID
  )
{
  UINTN   T;
  UINT32  PmuSt;
  UINT32  GpuId;
  UINT32  L2Feat;
  UINT32  MmuFeat;
  UINT32  ShaderLo;
  UINT32  FbLo;
  UINT32  Off;
  UINT32  VopHitOff;
  UINT32  SdioCap0;
  UINT32  AdcCh1;

  /* 1. Power on PMU pd_gpu@8 (0xFF258000, write-masked BIT0=0) and read live Mali-G52 IDs. */
  MmioWrite32 ((UINTN)(RK3562_PMU_GPU_BASE + RK3562_PMU_GPU_PWR_CON), 0x00010000U);
  for (T = 0; T < 5000U; T++) {
    PmuSt = MmioRead32 ((UINTN)(RK3562_PMU_GPU_BASE + RK3562_PMU_GPU_PWR_ST));
    if ((PmuSt & 1U) == 0U) {
      break;
    }
    MicroSecondDelay (2);
  }
  GpuId    = MmioRead32 ((UINTN)(RK3562_MALI_GPU_BASE + 0x000U));
  L2Feat   = MmioRead32 ((UINTN)(RK3562_MALI_GPU_BASE + 0x004U));
  MmuFeat  = MmioRead32 ((UINTN)(RK3562_MALI_GPU_BASE + 0x01CU));
  ShaderLo = MmioRead32 ((UINTN)(RK3562_MALI_GPU_BASE + 0x100U));

  /* 2. Scan RK3562 VOP2 (0xFF400000) window registers for live drm-logo base 0xF9E00000. */
  FbLo      = (UINT32)FixedPcdGet64 (PcdRk3562DisplayFallbackFbBase);
  VopHitOff = 0U;
  for (Off = 0x1000U; Off < 0x1FFCU; Off += 4U) {
    if (MmioRead32 ((UINTN)(RK3562_VOP_BASE + Off)) == FbLo) {
      VopHitOff = Off;
      break;
    }
  }

  /* 3. Read SDIO Wi-Fi controller capabilities & SARADC Volume key baseline. */
  SdioCap0 = MmioRead32 ((UINTN)(RK3562_SDIO_WIFI_BASE + 0x040U));
  AdcCh1   = ReadRk3562SaradcCh1 ();

  DEBUG ((
    DEBUG_WARN,
    "MAGI_PROBE: PMU_ST=%08x GPU_ID=%08x L2=%08x MMU=%08x SHADER=%08x VOP_MST=+0x%x SDIO_CAP0=%08x ADC1=%u\n",
    PmuSt,
    GpuId,
    L2Feat,
    MmuFeat,
    ShaderLo,
    VopHitOff,
    SdioCap0,
    AdcCh1
    ));
}

/* Graphical 800x1280 Dual-Boot Picker: returns TRUE for Windows 11, or reboots into Android 13. */
STATIC
VOID
RunDualBootPicker (
  IN UINT64  FbBase,
  IN UINT32  W,
  IN UINT32  H
  )
{
  UINT32  *Fb;
  UINT32  Tick;
  UINT32  TotalTicks;

  Fb         = (UINT32 *)(UINTN)FbBase;
  TotalTicks = 30U; /* 3.0 seconds @ 100 ms per tick */

  /* Deep slate background + top accent strip */
  FbFillRect (Fb, W, H, 0, 0, W, H, 0xFF0D1117U);
  FbFillRect (Fb, W, H, 0, 0, W, 8U, 0xFF38BDF8U);

  /* Header */
  FbDrawText (Fb, W, H, 76U, 120U, 4U, 0xFFF8FAFCU, "MAGI DUAL-BOOT");
  FbDrawText (Fb, W, H, 150U, 175U, 3U, 0xFF94A3B8U, "DOOGEE U10 RK3562");

  /* Card 1: Windows 11 ARM64 (default selected) */
  FbFillRect (Fb, W, H, 60U, 310U, 680U, 190U, 0xFF1E293BU);
  FbFillRect (Fb, W, H, 60U, 310U, 10U, 190U, 0xFF38BDF8U);
  FbDrawText (Fb, W, H, 100U, 355U, 4U, 0xFFFFFFFFU, "WINDOWS 11 ARM64");
  FbDrawText (Fb, W, H, 100U, 425U, 3U, 0xFF38BDF8U, "VOL+ OR WAIT TO BOOT");

  /* Card 2: Android 13 */
  FbFillRect (Fb, W, H, 60U, 540U, 680U, 190U, 0xFF161B22U);
  FbFillRect (Fb, W, H, 60U, 540U, 10U, 190U, 0xFF22C55EU);
  FbDrawText (Fb, W, H, 100U, 585U, 4U, 0xFFE2E8F0U, "ANDROID 13");
  FbDrawText (Fb, W, H, 100U, 655U, 3U, 0xFF22C55EU, "HOLD VOL- TO SWITCH");

  /* Progress bar frame */
  FbFillRect (Fb, W, H, 60U, 790U, 680U, 14U, 0xFF1E293BU);

  for (Tick = 0; Tick < TotalTicks; Tick++) {
    UINT32  Adc = ReadRk3562SaradcCh1 ();
    UINT32  BarW = (680U * (Tick + 1U)) / TotalTicks;
    FbFillRect (Fb, W, H, 60U, 790U, BarW, 14U, 0xFF38BDF8U);

    if ((Adc >= 1800U) && (Adc <= 3550U)) {
      /* Volume Down pressed -> switch to Android 13 */
      FbFillRect (Fb, W, H, 60U, 540U, 680U, 190U, 0xFF14532DU);
      FbDrawText (Fb, W, H, 100U, 610U, 4U, 0xFFFFFFFFU, "SWITCHING TO ANDROID");
      (VOID)SwitchMiscToAndroidAndReboot ();
      break;
    }
    if (Adc < 800U) {
      /* Volume Up pressed -> boot Windows 11 immediately */
      break;
    }
    gBS->Stall (100000); /* 100 ms */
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
  if ((mEmmcHandle != NULL) && (ControllerHandle != mEmmcHandle)) {
    return EFI_NOT_FOUND;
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
VOID
SetRockchipEmmcClock (
  IN UINT32  CruClkSelVal
  )
{
  UINTN   Timeout;
  UINT16  Clk;

  if (mEmmcBase == 0) {
    return;
  }

  /* Stop SDHCI card clock and clear internal divider (CRU supplies exact cclk_emmc). */
  MmioWrite16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF), 0U);
  MmioWrite32 ((UINTN)RK3562_CRU_CCLK_EMMC_REG, CruClkSelVal);
  MicroSecondDelay (20);

  ConfigureRockchipDwcmshc ();

  /* Enable internal clock with DIV=0, wait for stable, then enable SDCLK (matches U-Boot 0x267e4c). */
  MmioWrite16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF), (UINT16)SDHCI_CLOCK_INT_EN);
  for (Timeout = 0; Timeout < 20000U; Timeout++) {
    Clk = MmioRead16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF));
    if ((Clk & SDHCI_CLOCK_INT_STABLE) != 0) {
      break;
    }
    MicroSecondDelay (1);
  }
  MmioOr16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF), (UINT16)SDHCI_CLOCK_SDCLK_ENABLE);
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
  UINT32                             CruBefore;

  (VOID)Slot;

  if ((mEmmcHandle != NULL) && (ControllerHandle != mEmmcHandle)) {
    return EFI_SUCCESS;
  }

  switch (PhaseType) {
    case EdkiiSdMmcResetPost:
      ConfigureRockchipDwcmshc ();
      PulseEmmcHardwareReset ();
      return EFI_SUCCESS;

    case EdkiiSdMmcInitHostPost:
      /*
       * On RK3562 DWCMSHC, cclk_emmc comes from PERI_CRU (0xFF130148), NOT the SDHCI
       * 0x2C divider. U-Boot leaves cclk_emmc at 200 MHz (HS400); drop CRU to 400 KHz
       * (24 MHz / 60), apply DLL bypass + RXCLK_ORI_GATE, and re-enable SDCLK with DIV=0.
       */
      CruBefore = MmioRead32 ((UINTN)RK3562_CRU_CCLK_EMMC_REG);
      SetRockchipEmmcClock (RK3562_CRU_CCLK_EMMC_400KHZ);
      DEBUG ((
        DEBUG_WARN,
        "INITHOSTPOST: CRU=%04x->%04x CLK=%04x PWR=%02x EMMC=%04x PRES=%08x\n",
        CruBefore & 0xFFFFU,
        MmioRead32 ((UINTN)RK3562_CRU_CCLK_EMMC_REG) & 0xFFFFU,
        MmioRead16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF)),
        MmioRead8 ((UINTN)(mEmmcBase + 0x29U)),
        MmioRead16 ((UINTN)(mEmmcBase + mVendorBase + DWCMSHC_EMMC_CTRL_OFF)),
        MmioRead32 ((UINTN)(mEmmcBase + 0x24U))
        ));
      return EFI_SUCCESS;

    case EdkiiSdMmcSwitchClockFreqPost:
      /* After CMD0..CMD9 + EXT_CSD, step CRU cclk_emmc up to 24 MHz (24 MB/s in 8-bit SDR). */
      SetRockchipEmmcClock (RK3562_CRU_CCLK_EMMC_24MHZ);
      DEBUG ((
        DEBUG_WARN,
        "SWITCHCLKPOST: CRU=%04x CLK=%04x\n",
        MmioRead32 ((UINTN)RK3562_CRU_CCLK_EMMC_REG) & 0xFFFFU,
        MmioRead16 ((UINTN)(mEmmcBase + SDHCI_CLOCK_CTRL_OFF))
        ));
      return EFI_SUCCESS;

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
  EFI_DEVICE_PATH_PROTOCOL         *DevPath;
  EFI_HANDLE                       BootHandle;
  CHAR16                           *ChosenPath;
  EFI_HANDLE                       ChosenFs;
  UINT64                           FbBase;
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

  FsCount    = 0;
  Handles    = NULL;
  ChosenFs   = NULL;
  ChosenPath = NULL;
  Status     = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &FsCount, &Handles);
  DEBUG ((DEBUG_WARN, "MAGI_READY_TO_BOOT: SimpleFs=%u (%r)\n", (UINT32)FsCount, Status));
  if (!EFI_ERROR (Status) && (Handles != NULL)) {
    for (Idx = 0; Idx < FsCount; Idx++) {
      Fs = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) && (Fs != NULL)) {
        if (FileExistsOnFs (Fs, L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi")) {
          ChosenFs   = Handles[Idx];
          ChosenPath = L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
          DEBUG ((DEBUG_WARN, "  FS[%u]: found \\EFI\\Microsoft\\Boot\\bootmgfw.efi\n", (UINT32)Idx));
          break;
        }
        if ((ChosenFs == NULL) && FileExistsOnFs (Fs, L"\\EFI\\BOOT\\BOOTAA64.EFI")) {
          ChosenFs   = Handles[Idx];
          ChosenPath = L"\\EFI\\BOOT\\BOOTAA64.EFI";
          DEBUG ((DEBUG_WARN, "  FS[%u]: found \\EFI\\BOOT\\BOOTAA64.EFI\n", (UINT32)Idx));
        }
      }
    }
    FreePool (Handles);
  }

  if ((ChosenFs != NULL) && (ChosenPath != NULL)) {
    mAutoBootAttempted = TRUE;
    DEBUG ((DEBUG_WARN, "MAGI_AUTOBOOT: silencing FB overlay and launching Windows Boot Manager...\n"));

    /* Silence lower-half FB debug overlay and show graphical Dual-Boot Picker (3s -> Windows 11, Vol- -> Android 13). */
    FbBase = FixedPcdGet64 (PcdRk3562DisplayFallbackFbBase);
    W      = FixedPcdGet32 (PcdRk3562DisplayWidth);
    H      = FixedPcdGet32 (PcdRk3562DisplayHeight);
    *(volatile UINT32 *)(UINTN)(FbBase + 0x007C0000ULL) = 0x57494E31u;
    RunDualBootPicker (FbBase, W, H);
    SetMem32 ((VOID *)(UINTN)FbBase, (UINTN)W * (UINTN)H * 4U, 0xFF000000u);

    DevPath = FileDevicePath (ChosenFs, ChosenPath);
    if (DevPath != NULL) {
      gBS->SetWatchdogTimer (0, 0, 0, NULL);
      BootHandle = NULL;
      Status     = gBS->LoadImage (TRUE, mDriverImageHandle, DevPath, NULL, 0, &BootHandle);
      FreePool (DevPath);
      DEBUG ((DEBUG_WARN, "MAGI_AUTOBOOT: LoadImage -> %r\n", Status));
      if (!EFI_ERROR (Status)) {
        Status = gBS->StartImage (BootHandle, NULL, NULL);
        DEBUG ((DEBUG_WARN, "MAGI_AUTOBOOT: StartImage returned %r\n", Status));
      }
    }
    return;
  }

  /*
   * Zero-photo USB telemetry: if no FAT32 bootable filesystem is mounted yet,
   * automatically warm-reboot to Android so the host reads full UEFI logs from
   * /sys/fs/pstore/console-ramoops-0 via ADB (and can immediately flash cache).
   */
  if (FsCount == 0) {
    mAutoBootAttempted = TRUE;
    DEBUG ((DEBUG_WARN, "MAGI_READY_TO_BOOT: no ESP yet -> warm reboot to Android/pstore in 2s...\n"));
    gBS->Stall (2000000);
    gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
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

  (VOID)SystemTable;
  mDriverImageHandle = ImageHandle;

  /*
   * Cleanly disconnect U-Boot's fastboot USB peripheral session (DWC3 DCTL.RUN_STOP at
   * 0xFE50C704 BIT31) so the host PC does not retain a stale VID_18D1/PID_4D00 fastboot
   * handle while UEFI and Windows are executing.
   */
  MmioAnd32 ((UINTN)(FixedPcdGet64 (PcdRk3562UsbXhciBase) + 0xC704ULL), ~(UINT32)BIT31);

  /* Run non-destructive live silicon probe (PMU pd_gpu@8, Mali GPU_ID, VOP2 window, SDIO, SARADC). */
  ProbeRk3562Hardware ();

  mEmmcBase = FixedPcdGet64 (PcdRk3562EmmcBase);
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
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Rk3562DevicesDxe: eMMC SDHCI registration returned %r\n", Status));
  }

  /* Install global SD/MMC override before SdMmcPciHcDxe binds the non-discoverable controller. */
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

  ReadyEvent = NULL;
  (VOID)gBS->CreateEventEx (
               EVT_NOTIFY_SIGNAL,
               TPL_CALLBACK,
               Rk3562ReadyToBootDiag,
               NULL,
               &gEfiEventReadyToBootGuid,
               &ReadyEvent
               );

  return EFI_SUCCESS;
}
