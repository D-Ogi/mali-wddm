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

    /* Silence lower-half FB debug overlay and lift GOP y>=696 clip (ramoops stays active). */
    FbBase = FixedPcdGet64 (PcdRk3562DisplayFallbackFbBase);
    W      = FixedPcdGet32 (PcdRk3562DisplayWidth);
    H      = FixedPcdGet32 (PcdRk3562DisplayHeight);
    *(volatile UINT32 *)(UINTN)(FbBase + 0x007C0000ULL) = 0x57494E31u;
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
