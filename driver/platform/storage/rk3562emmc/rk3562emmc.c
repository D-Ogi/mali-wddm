/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Boot-Start ARM64 Windows Storport Miniport for Rockchip RK3562 internal eMMC
 * (Synopsys DWCMSHC @ 0xFF870000 + PERI_CRU cclk_emmc @ 0xFF130148, ACPI\RKCP0D40).
 *
 * Implements the live-silicon-verified RK3562 eMMC init sequence (E04, M26) as a
 * strictly non-blocking Storport timer state machine (< 500 us per callback) with
 * zero ntoskrnl.exe / HAL.dll imports (imports exclusively storport.sys):
 *   1. DWCMSHC CARD_IS_EMMC + CMD_CONFLICT_CHECK off + RK3562 DLL bypass (0x800/0x804/0x80C)
 *   2. EMMC_RST_N hardware reset pulse (clean exit from HS400)
 *   3. PERI_CRU 0xFF130148 = 400 KHz -> async CMD0/1/2/3/9/7/8/6 -> 8-bit SDR -> 24 MHz
 *   4. Async chunked CMD17/18/24/25 + CMD13 ready poll (up to 500 ms JEDEC flash busy)
 */

#include <miniport.h>
#include <storport.h>
#include <srbhelper.h>

#include "rk3562emmc_hw.h"

/* Dedicated 16 KB ramoops slice (0x00180000..0x00184000, "KLGE") passed as MMC0 AccessRanges[2]. */
#define RK3562_RAMOOPS_BASE  0x00180000ULL
#define RK3562_RAMOOPS_SIZE  0x00004000u
#define RK3562_RAMOOPS_DATA  0x00003FC0u
#define RK3562_RAMOOPS_SIG   0x45474C4Bu /* "KLGE" */

/* Non-blocking timer state machine bounds:
 * - Up to 128 sectors (64 KB) per CMD18/CMD25 transaction, paced at <= 8 sectors (4 KB, ~170 us) per timer tick
 * - Up to 3000 x 1 ms timer ticks = 3.0 s JEDEC eMMC flash erase/write/flush busy timeout
 * - Every single DIRQL/DISPATCH_LEVEL callback stays strictly under 500 us. */
#define RK3562_EMMC_CHUNK_SECTORS      128u
#define RK3562_EMMC_PIO_MAX_PER_TICK   8u
#define RK3562_EMMC_IO_MAX_TICKS       3000u
#define RK3562_EMMC_INIT_MAX_TICKS     200u
#define RK3562_EMMC_INIT_MAX_RETRY     3u
#define RK3562_EMMC_MAX_ERR_LOGS       16u

typedef struct _RK3562_PRAM_BUF {
    ULONG Sig;
    ULONG Start;
    ULONG Size;
    UCHAR Data[1];
} RK3562_PRAM_BUF;

typedef enum _RK3562_INIT_STATE {
    EMMC_INIT_IDLE = 0,
    EMMC_INIT_WAIT_CMD,
    EMMC_INIT_CMD0,
    EMMC_INIT_CMD1_POLL,
    EMMC_INIT_CMD1_CHECK,
    EMMC_INIT_CMD2,
    EMMC_INIT_CMD3,
    EMMC_INIT_CMD9,
    EMMC_INIT_CMD7,
    EMMC_INIT_CMD8_START,
    EMMC_INIT_CMD8_DATA,
    EMMC_INIT_CMD8_XFER,
    EMMC_INIT_CMD6_BUSWIDTH,
    EMMC_INIT_CMD6_WAIT_XFER,
    EMMC_INIT_CMD6_WAIT_READY,
    EMMC_INIT_CMD6_CHECK_READY
} RK3562_INIT_STATE;

typedef enum _RK3562_IO_STATE {
    EMMC_IO_IDLE = 0,
    EMMC_IO_START_CHUNK,
    EMMC_IO_WAIT_DMA_IRQ,
    EMMC_IO_WAIT_CMD,
    EMMC_IO_PIO_CHUNK,
    EMMC_IO_WAIT_XFER,
    EMMC_IO_WAIT_CARD_READY
} RK3562_IO_STATE;

#define RK3562_EMMC_MAX_ADMA_DESCS 64u
#define RK3562_EMMC_DMA_WD_TICKS   6u   /* 6 x 500 ms = 3.0 s ADMA2 hardware watchdog */

typedef struct _RK3562_EMMC_EXT {
    volatile UCHAR *           SdhciBase;
    volatile UCHAR *           CruPageBase;
    volatile RK3562_PRAM_BUF * RamoopsBase;
    rk3562_adma2_desc32_t *    AdmaTable;
    ULONG                      AdmaTablePhys;
    BOOLEAN                    UseDmaMode;
    ULONG                      VendorOff;
    BOOLEAN                    IsRk3562Hw;
    BOOLEAN                    CardReady;
    BOOLEAN                    CacheEnabled;
    BOOLEAN                    HighCapacity;
    USHORT                     Rca;
    ULONGLONG                  TotalSectors;
    ULONG                      ClockHz;
    ULONGLONG                  ReadSectors;
    ULONGLONG                  WriteSectors;
    ULONGLONG                  ErrorCount;
    ULONG                      ErrLogCount;
    BOOLEAN                    LoggedLba1;

    /* Async non-blocking card initialization state machine. */
    RK3562_INIT_STATE          InitState;
    RK3562_INIT_STATE          InitWaitNextState;
    ULONG                      InitTicks;
    ULONG                      InitWaitCmdTicks;
    ULONG                      InitFailCount;
    BOOLEAN                    InitWaitAllowRetry;
    const char *               InitWaitErrTag;
    ULONG                      InitCmdResp[4];
    BOOLEAN                    AdapterPaused;
    BOOLEAN                    InitialBusNotified;
    PSCSI_REQUEST_BLOCK        ResetPendingSrb;
    UCHAR                      ExtCsdBuf[512];

    /* Async non-blocking read/write/flush SRB state machine. */
    PSCSI_REQUEST_BLOCK        ActiveSrb;
    RK3562_IO_STATE            IoState;
    BOOLEAN                    IoIsRead;
    BOOLEAN                    IoIsFlush;
    BOOLEAN                    IoIsDma;
    ULONGLONG                  IoLba;
    ULONG                      IoTotalSectors;
    ULONG                      IoRemainingSectors;
    ULONG                      IoNeedBytes;
    UCHAR *                    IoBufPtr;
    USHORT                     IoChunkSectors;
    USHORT                     IoChunkBlockIdx;
    ULONG                      IoWaitTicks;
} RK3562_EMMC_EXT, *PRK3562_EMMC_EXT;

static volatile LONG g_EmmcRamoopsBusy = 0;

static VOID EmmcZeroMemory(_Out_writes_bytes_all_(Len) PVOID Dst, _In_ SIZE_T Len)
{
    PUCHAR p = (PUCHAR)Dst;
    SIZE_T i;
    for (i = 0u; i < Len; i++) {
        p[i] = 0u;
    }
}

static VOID EmmcSetSense(_Inout_ PVOID Srb, _In_ UCHAR Key, _In_ UCHAR Asc);
static VOID NTAPI EmmcMasterTimerCallback(_In_ PVOID DeviceExtension);

static VOID EmmcRamoopsWriteBuf(_In_ PRK3562_EMMC_EXT Ext, _In_ volatile RK3562_PRAM_BUF * Buf, _In_z_ const char * Msg)
{
    SIZE_T i;
    ULONG  spin;
    ULONG  sig;
    ULONG  start;
    ULONG  size;
    if (!Ext || !Buf || !Msg) {
        return;
    }
    for (spin = 0u; spin < 1000u; spin++) {
        if (_InterlockedCompareExchange(&g_EmmcRamoopsBusy, 1, 0) == 0) {
            break;
        }
    }
    if (spin >= 1000u) {
        return;
    }
    sig   = StorPortReadRegisterUlong(Ext, (PULONG)&Buf->Sig);
    start = StorPortReadRegisterUlong(Ext, (PULONG)&Buf->Start);
    size  = StorPortReadRegisterUlong(Ext, (PULONG)&Buf->Size);
    if (sig != RK3562_RAMOOPS_SIG ||
        start > RK3562_RAMOOPS_DATA ||
        size > RK3562_RAMOOPS_DATA) {
        StorPortWriteRegisterUlong(Ext, (PULONG)&Buf->Sig, RK3562_RAMOOPS_SIG);
        start = 0u;
        size  = 0u;
        StorPortWriteRegisterUlong(Ext, (PULONG)&Buf->Start, start);
        StorPortWriteRegisterUlong(Ext, (PULONG)&Buf->Size, size);
    }
    for (i = 0u; Msg[i] != '\0'; i++) {
        ULONG pos = start;
        if (pos >= RK3562_RAMOOPS_DATA) {
            pos = 0u;
        }
        StorPortWriteRegisterUchar(Ext, (PUCHAR)&Buf->Data[pos], (UCHAR)Msg[i]);
        pos++;
        if (pos >= RK3562_RAMOOPS_DATA) {
            pos  = 0u;
            size = RK3562_RAMOOPS_DATA;
        } else if (size < pos) {
            size = pos;
        }
        start = pos;
        StorPortWriteRegisterUlong(Ext, (PULONG)&Buf->Size, size);
        StorPortWriteRegisterUlong(Ext, (PULONG)&Buf->Start, start);
    }
    _InterlockedExchange(&g_EmmcRamoopsBusy, 0);
}

static VOID EmmcRamoopsLog(_In_opt_ PRK3562_EMMC_EXT Ext, _In_z_ const char * Msg)
{
    /* Only write to RK3562 ramoops when FindAdapter verified RK3562 0xFF870000 and mapped AccessRanges[2]. */
    if (!Msg || !Ext || !Ext->IsRk3562Hw || !Ext->RamoopsBase) {
        return;
    }
    EmmcRamoopsWriteBuf(Ext, Ext->RamoopsBase, Msg);
}

static VOID EmmcLogHexTag(_In_ PRK3562_EMMC_EXT Ext, _In_z_ const char * Tag, _In_ ULONG Val0, _In_ ULONG Val1)
{
    static const char hex[] = "0123456789ABCDEF";
    char              buf[64];
    ULONG             pos = 0u;
    ULONG             i;

    if (!Ext || !Tag || Ext->ErrLogCount >= RK3562_EMMC_MAX_ERR_LOGS) {
        return;
    }
    Ext->ErrLogCount++;

    while (Tag[pos] != '\0' && pos < 36u) {
        buf[pos] = Tag[pos];
        pos++;
    }
    buf[pos++] = ' ';
    for (i = 0u; i < 8u; i++) {
        buf[pos++] = hex[(Val0 >> (28u - (i * 4u))) & 0xFu];
    }
    buf[pos++] = ' ';
    for (i = 0u; i < 8u; i++) {
        buf[pos++] = hex[(Val1 >> (28u - (i * 4u))) & 0xFu];
    }
    buf[pos++] = '\n';
    buf[pos]   = '\0';
    EmmcRamoopsLog(Ext, buf);
}

static __inline UCHAR EmmcRead8(_In_ PRK3562_EMMC_EXT Ext, _In_ ULONG Off)
{
    return StorPortReadRegisterUchar(Ext, (PUCHAR)(Ext->SdhciBase + Off));
}

static __inline USHORT EmmcRead16(_In_ PRK3562_EMMC_EXT Ext, _In_ ULONG Off)
{
    return StorPortReadRegisterUshort(Ext, (PUSHORT)(Ext->SdhciBase + Off));
}

static __inline ULONG EmmcRead32(_In_ PRK3562_EMMC_EXT Ext, _In_ ULONG Off)
{
    return StorPortReadRegisterUlong(Ext, (PULONG)(Ext->SdhciBase + Off));
}

static __inline VOID EmmcWrite8(_In_ PRK3562_EMMC_EXT Ext, _In_ ULONG Off, _In_ UCHAR Val)
{
    StorPortWriteRegisterUchar(Ext, (PUCHAR)(Ext->SdhciBase + Off), Val);
}

static __inline VOID EmmcWrite16(_In_ PRK3562_EMMC_EXT Ext, _In_ ULONG Off, _In_ USHORT Val)
{
    StorPortWriteRegisterUshort(Ext, (PUSHORT)(Ext->SdhciBase + Off), Val);
}

static __inline VOID EmmcWrite32(_In_ PRK3562_EMMC_EXT Ext, _In_ ULONG Off, _In_ ULONG Val)
{
    StorPortWriteRegisterUlong(Ext, (PULONG)(Ext->SdhciBase + Off), Val);
}

static VOID EmmcConfigureDwcmshc(_In_ PRK3562_EMMC_EXT Ext)
{
    USHORT emmcCtrl;
    ULONG  hc3;

    emmcCtrl = EmmcRead16(Ext, Ext->VendorOff + DWCMSHC_EMMC_CTRL_OFF);
    emmcCtrl |= (USHORT)DWCMSHC_CARD_IS_EMMC;
    EmmcWrite16(Ext, Ext->VendorOff + DWCMSHC_EMMC_CTRL_OFF, emmcCtrl);

    EmmcWrite32(Ext, RK3562_DLL_CTRL, 0u);
    hc3 = EmmcRead32(Ext, Ext->VendorOff + DWCMSHC_HOST_CTRL3_OFF);
    hc3 &= ~1u;
    EmmcWrite32(Ext, Ext->VendorOff + DWCMSHC_HOST_CTRL3_OFF, hc3);

    EmmcWrite32(Ext, RK3562_DLL_CTRL, RK3562_DLL_CTRL_BYPASS);
    EmmcWrite32(Ext, RK3562_DLL_RXCLK, RK3562_DLL_RXCLK_ORI_GATE);
    EmmcWrite32(Ext, RK3562_DLL_TXCLK, 0u);
    EmmcWrite32(Ext, RK3562_DLL_CMDOUT, 0u);
    EmmcWrite32(Ext, RK3562_DLL_STRBIN, RK3562_DLL_STRBIN_BYPASS);
}

/* Bounded <= 220 us clock transition (safe at DIRQL/DISPATCH_LEVEL). */
static VOID EmmcSetClock(_In_ PRK3562_EMMC_EXT Ext, _In_ ULONG CruVal, _In_ ULONG TargetHz)
{
    ULONG i;

    EmmcWrite16(Ext, SDHCI_CLOCK_CONTROL, 0u);
    if (Ext->IsRk3562Hw && Ext->CruPageBase) {
        StorPortWriteRegisterUlong(
            Ext,
            (PULONG)(Ext->CruPageBase + RK3562_PERI_CRU_CCLK_EMMC_OFF),
            CruVal);
    }
    StorPortStallExecution(20u);

    EmmcConfigureDwcmshc(Ext);

    EmmcWrite16(Ext, SDHCI_CLOCK_CONTROL, (USHORT)SDHCI_CLK_INT_EN);
    for (i = 0u; i < 200u; i++) {
        if ((EmmcRead16(Ext, SDHCI_CLOCK_CONTROL) & SDHCI_CLK_INT_STABLE) != 0u) {
            break;
        }
        StorPortStallExecution(1u);
    }
    EmmcWrite16(
        Ext,
        SDHCI_CLOCK_CONTROL,
        (USHORT)(EmmcRead16(Ext, SDHCI_CLOCK_CONTROL) | SDHCI_CLK_SDCLK_EN));
    Ext->ClockHz = TargetHz;
}

/* Bounded <= 200 us SDHCI soft reset. */
static VOID EmmcResetLine(_In_ PRK3562_EMMC_EXT Ext, _In_ UCHAR Mask)
{
    ULONG i;
    EmmcWrite8(Ext, SDHCI_SOFTWARE_RESET, Mask);
    for (i = 0u; i < 200u; i++) {
        if ((EmmcRead8(Ext, SDHCI_SOFTWARE_RESET) & Mask) == 0u) {
            break;
        }
        StorPortStallExecution(1u);
    }
}

static BOOLEAN EmmcWaitPresentClear(_In_ PRK3562_EMMC_EXT Ext, _In_ ULONG Mask, _In_ ULONG TimeoutUs)
{
    ULONG i;
    for (i = 0u; i < TimeoutUs; i++) {
        if ((EmmcRead32(Ext, SDHCI_PRESENT_STATE) & Mask) == 0u) {
            return TRUE;
        }
        StorPortStallExecution(1u);
    }
    return FALSE;
}

/* Bounded non-data / command-phase helper (WaitUs <= 450 us, guaranteed < 500 us per tick). */
static BOOLEAN EmmcSendQuickCmd(
    _In_ PRK3562_EMMC_EXT Ext,
    _In_ UCHAR CmdIdx,
    _In_ ULONG Arg,
    _In_ USHORT CmdFlags,
    _In_ USHORT XferMode,
    _In_ USHORT BlockSize,
    _In_ USHORT BlockCount,
    _In_ ULONG WaitUs,
    _Out_writes_opt_(4) ULONG * Resp)
{
    ULONG  inhibitMask = SDHCI_PRES_CMD_INHIBIT;
    ULONG  i;
    USHORT sts;
    USHORT err;

    if ((CmdFlags & SDHCI_CMD_DATA) != 0u || (CmdFlags & 0x03u) == SDHCI_CMD_RESP_SHORT_BUSY) {
        inhibitMask |= SDHCI_PRES_DAT_INHIBIT;
    }

    if (!EmmcWaitPresentClear(Ext, inhibitMask, 100u)) {
        EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
        return FALSE;
    }

    EmmcWrite16(Ext, SDHCI_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(Ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
    EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);

    if ((CmdFlags & SDHCI_CMD_DATA) != 0u) {
        EmmcWrite16(Ext, SDHCI_BLOCK_SIZE, BlockSize);
        EmmcWrite16(Ext, SDHCI_BLOCK_COUNT, BlockCount);
        EmmcWrite16(Ext, SDHCI_TRANSFER_MODE, XferMode);
    } else {
        EmmcWrite16(Ext, SDHCI_TRANSFER_MODE, 0u);
    }

    EmmcWrite32(Ext, SDHCI_ARGUMENT, Arg);
    EmmcWrite16(Ext, SDHCI_COMMAND, SDHCI_MAKE_CMD(CmdIdx, CmdFlags));

    for (i = 0u; i < WaitUs; i++) {
        sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
        err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
        if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
            EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
            EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
            EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
            Ext->ErrorCount++;
            return FALSE;
        }
        if ((sts & SDHCI_INT_CMD_COMPLETE) != 0u) {
            EmmcWrite16(Ext, SDHCI_INT_STATUS, SDHCI_INT_CMD_COMPLETE);
            if (Resp) {
                Resp[0] = EmmcRead32(Ext, SDHCI_RESPONSE0);
                Resp[1] = EmmcRead32(Ext, SDHCI_RESPONSE1);
                Resp[2] = EmmcRead32(Ext, SDHCI_RESPONSE2);
                Resp[3] = EmmcRead32(Ext, SDHCI_RESPONSE3);
            }
            return TRUE;
        }
        StorPortStallExecution(1u);
    }

    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
    Ext->ErrorCount++;
    return FALSE;
}

static VOID EmmcFinishAsyncInit(_Inout_ PRK3562_EMMC_EXT Ext, _In_ BOOLEAN Success)
{
    PSCSI_REQUEST_BLOCK resetSrb   = Ext->ResetPendingSrb;
    BOOLEAN             firstReady = FALSE;

    Ext->InitState       = EMMC_INIT_IDLE;
    Ext->InitTicks       = 0u;
    Ext->ResetPendingSrb = NULL;

    if (Success) {
        Ext->CardReady     = TRUE;
        Ext->InitFailCount = 0u;
        if (!Ext->InitialBusNotified) {
            Ext->InitialBusNotified = TRUE;
            firstReady              = TRUE;
        }
        if (Ext->AdmaTable && Ext->AdmaTablePhys != 0u) {
            EmmcRamoopsLog(Ext, "RKEMMC: InitCard OK (8-bit 24MHz ADMA2)\n");
        } else {
            EmmcRamoopsLog(Ext, "RKEMMC: InitCard OK (8-bit 24MHz PIO)\n");
        }
    } else {
        Ext->CardReady = FALSE;
        Ext->InitFailCount++;
    }

    if (Ext->AdapterPaused) {
        Ext->AdapterPaused = FALSE;
        StorPortResume(Ext);
    }

    if (firstReady) {
        StorPortNotification(BusChangeDetected, Ext, 0u);
    }

    if (resetSrb) {
        SrbSetSrbStatus((PVOID)resetSrb, Success ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR);
        StorPortNotification(RequestComplete, Ext, resetSrb);
    }
}

/* Kick off async eMMC initialization (< 300 us synchronous hardware reset, then timer-driven). */
static VOID EmmcStartAsyncInit(_Inout_ PRK3562_EMMC_EXT Ext, _In_opt_ PSCSI_REQUEST_BLOCK ResetSrb)
{
    USHORT ctrl;

    if (!Ext || !Ext->SdhciBase) {
        if (ResetSrb) {
            SrbSetSrbStatus((PVOID)ResetSrb, SRB_STATUS_ERROR);
            StorPortNotification(RequestComplete, Ext, ResetSrb);
        }
        return;
    }

    if (Ext->ResetPendingSrb && Ext->ResetPendingSrb != ResetSrb) {
        PSCSI_REQUEST_BLOCK oldSrb = Ext->ResetPendingSrb;
        Ext->ResetPendingSrb = NULL;
        SrbSetSrbStatus((PVOID)oldSrb, SRB_STATUS_BUS_RESET);
        StorPortNotification(RequestComplete, Ext, oldSrb);
    }

    if (!Ext->AdapterPaused) {
        Ext->AdapterPaused = TRUE;
        StorPortPause(Ext, 2u);
    }

    Ext->CardReady       = FALSE;
    Ext->ResetPendingSrb = ResetSrb;
    Ext->InitTicks       = 0u;

    /* 1. Bounded soft reset + DWCMSHC DLL bypass + 50 us EMMC_RST_N hardware reset pulse. */
    EmmcResetLine(Ext, SDHCI_RST_ALL);
    EmmcConfigureDwcmshc(Ext);

    ctrl = EmmcRead16(Ext, Ext->VendorOff + DWCMSHC_EMMC_CTRL_OFF);
    ctrl |= (USHORT)(DWCMSHC_CARD_IS_EMMC | DWCMSHC_EMMC_RST_N_OE);
    ctrl &= (USHORT)~DWCMSHC_EMMC_RST_N;
    EmmcWrite16(Ext, Ext->VendorOff + DWCMSHC_EMMC_CTRL_OFF, ctrl);
    StorPortStallExecution(50u); /* JEDEC tRSTW min 1 us */
    ctrl |= (USHORT)DWCMSHC_EMMC_RST_N;
    EmmcWrite16(Ext, Ext->VendorOff + DWCMSHC_EMMC_CTRL_OFF, ctrl);

    EmmcWrite8(Ext, SDHCI_POWER_CONTROL, (UCHAR)(SDHCI_PWR_30V | SDHCI_PWR_BUS_POWER));
    EmmcWrite8(Ext, SDHCI_TIMEOUT_CONTROL, 0x0Eu);
    EmmcWrite16(Ext, SDHCI_INT_STATUS_ENABLE, 0xFFFFu);
    EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS_ENABLE, 0xFFFFu);
    EmmcWrite16(Ext, SDHCI_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(Ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite8(Ext, SDHCI_HOST_CONTROL1, 0u);
    EmmcWrite16(Ext, SDHCI_HOST_CONTROL2, 0u);

    /* 2. Drop PERI_CRU cclk_emmc to 400 KHz, then yield 1 ms via timer (tRSCA >= 200 us). */
    EmmcSetClock(Ext, RK3562_CRU_CCLK_EMMC_400KHZ, 400000u);
    Ext->InitState = EMMC_INIT_CMD0;
    StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
}

/* Issue a 400 KHz init command and transition to EMMC_INIT_WAIT_CMD (<= 200 us/tick, 10 ms total).
 * Covers JEDEC JESD84-B51 R2 (465..620 us) and R1/R3 (245..400 us) wire times with full margin. */
static BOOLEAN EmmcStartInitCmd(
    _Inout_ PRK3562_EMMC_EXT Ext,
    _In_ UCHAR CmdIdx,
    _In_ ULONG Arg,
    _In_ USHORT CmdFlags,
    _In_ USHORT XferMode,
    _In_ USHORT BlockSize,
    _In_ USHORT BlockCount,
    _In_ RK3562_INIT_STATE NextState,
    _In_ BOOLEAN AllowRetryOnErr,
    _In_opt_z_ const char * ErrTag)
{
    ULONG inhibitMask = SDHCI_PRES_CMD_INHIBIT;
    if ((CmdFlags & SDHCI_CMD_DATA) != 0u || (CmdFlags & 0x03u) == SDHCI_CMD_RESP_SHORT_BUSY) {
        inhibitMask |= SDHCI_PRES_DAT_INHIBIT;
    }
    if (!EmmcWaitPresentClear(Ext, inhibitMask, 100u)) {
        EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
        return FALSE;
    }

    EmmcWrite16(Ext, SDHCI_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(Ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
    EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
    if ((CmdFlags & SDHCI_CMD_DATA) != 0u) {
        EmmcWrite16(Ext, SDHCI_BLOCK_SIZE, BlockSize);
        EmmcWrite16(Ext, SDHCI_BLOCK_COUNT, BlockCount);
        EmmcWrite16(Ext, SDHCI_TRANSFER_MODE, XferMode);
    } else {
        EmmcWrite16(Ext, SDHCI_TRANSFER_MODE, 0u);
    }

    EmmcWrite32(Ext, SDHCI_ARGUMENT, Arg);
    EmmcWrite16(Ext, SDHCI_COMMAND, SDHCI_MAKE_CMD(CmdIdx, CmdFlags));

    Ext->InitWaitNextState  = NextState;
    Ext->InitWaitCmdTicks   = 0u;
    Ext->InitWaitAllowRetry = AllowRetryOnErr;
    Ext->InitWaitErrTag     = ErrTag;
    Ext->InitCmdResp[0]     = 0u;
    Ext->InitCmdResp[1]     = 0u;
    Ext->InitCmdResp[2]     = 0u;
    Ext->InitCmdResp[3]     = 0u;
    Ext->InitState          = EMMC_INIT_WAIT_CMD;
    StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 500u);
    return TRUE;
}

/* Non-blocking eMMC init step (< 250 us per timer tick; 10 ms async budget per 400 KHz command). */
static VOID EmmcInitStep(_Inout_ PRK3562_EMMC_EXT Ext)
{
    ULONG  resp[4];
    ULONG  i;
    USHORT sts;
    USHORT err;

    switch (Ext->InitState) {
        case EMMC_INIT_WAIT_CMD:
        {
            BOOLEAN cmdDone = FALSE;
            for (i = 0u; i < 150u; i++) {
                sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
                err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
                if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
                    EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
                    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                    Ext->ErrorCount++;
                    if (Ext->InitWaitAllowRetry) {
                        Ext->InitCmdResp[0] = 0u;
                        Ext->InitState      = Ext->InitWaitNextState;
                        StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
                        return;
                    }
                    if (Ext->InitWaitErrTag) {
                        EmmcRamoopsLog(Ext, Ext->InitWaitErrTag);
                    }
                    EmmcFinishAsyncInit(Ext, FALSE);
                    return;
                }
                if ((sts & SDHCI_INT_CMD_COMPLETE) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, SDHCI_INT_CMD_COMPLETE);
                    Ext->InitCmdResp[0] = EmmcRead32(Ext, SDHCI_RESPONSE0);
                    Ext->InitCmdResp[1] = EmmcRead32(Ext, SDHCI_RESPONSE1);
                    Ext->InitCmdResp[2] = EmmcRead32(Ext, SDHCI_RESPONSE2);
                    Ext->InitCmdResp[3] = EmmcRead32(Ext, SDHCI_RESPONSE3);
                    cmdDone = TRUE;
                    break;
                }
                StorPortStallExecution(1u);
            }
            if (!cmdDone) {
                if (++Ext->InitWaitCmdTicks >= 20u) {
                    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                    Ext->ErrorCount++;
                    if (Ext->InitWaitAllowRetry) {
                        Ext->InitCmdResp[0] = 0u;
                        Ext->InitState      = Ext->InitWaitNextState;
                        StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
                        return;
                    }
                    if (Ext->InitWaitErrTag) {
                        EmmcRamoopsLog(Ext, Ext->InitWaitErrTag);
                    }
                    EmmcFinishAsyncInit(Ext, FALSE);
                    return;
                }
                StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 500u);
                return;
            }
            Ext->InitState = Ext->InitWaitNextState;
            StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
            return;
        }

        case EMMC_INIT_CMD0:
            Ext->InitTicks = 0u;
            if (!EmmcStartInitCmd(Ext, EMMC_CMD_GO_IDLE_STATE, 0u, SDHCI_CMD_RESP_NONE,
                                  0u, 0u, 0u, EMMC_INIT_CMD1_POLL, FALSE, "RKEMMC: FAIL CMD0\n")) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD0\n");
                EmmcFinishAsyncInit(Ext, FALSE);
            }
            return;

        case EMMC_INIT_CMD1_POLL:
            if (!EmmcStartInitCmd(Ext, EMMC_CMD_SEND_OP_COND, 0x40FF8080u, SDHCI_CMD_RESP_SHORT,
                                  0u, 0u, 0u, EMMC_INIT_CMD1_CHECK, FALSE, "RKEMMC: FAIL CMD1 send\n")) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD1 send\n");
                EmmcFinishAsyncInit(Ext, FALSE);
            }
            return;

        case EMMC_INIT_CMD1_CHECK:
            if ((Ext->InitCmdResp[0] & 0x80000000u) != 0u) {
                Ext->HighCapacity = ((Ext->InitCmdResp[0] & 0x40000000u) != 0u) ? TRUE : FALSE;
                Ext->InitTicks    = 0u;
                Ext->InitState    = EMMC_INIT_CMD2;
                StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
                return;
            }
            if (++Ext->InitTicks >= RK3562_EMMC_INIT_MAX_TICKS) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD1 timeout\n");
                EmmcFinishAsyncInit(Ext, FALSE);
                return;
            }
            Ext->InitState = EMMC_INIT_CMD1_POLL;
            StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
            return;

        case EMMC_INIT_CMD2:
            if (!EmmcStartInitCmd(Ext, EMMC_CMD_ALL_SEND_CID, 0u, SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC,
                                  0u, 0u, 0u, EMMC_INIT_CMD3, FALSE, "RKEMMC: FAIL CMD2\n")) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD2\n");
                EmmcFinishAsyncInit(Ext, FALSE);
            }
            return;

        case EMMC_INIT_CMD3:
            Ext->Rca = 1u;
            if (!EmmcStartInitCmd(Ext, EMMC_CMD_SET_RELATIVE_ADDR, ((ULONG)Ext->Rca) << 16,
                                  SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                  0u, 0u, 0u, EMMC_INIT_CMD9, FALSE, "RKEMMC: FAIL CMD3\n")) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD3\n");
                EmmcFinishAsyncInit(Ext, FALSE);
            }
            return;

        case EMMC_INIT_CMD9:
            if (!EmmcStartInitCmd(Ext, EMMC_CMD_SEND_CSD, ((ULONG)Ext->Rca) << 16,
                                  SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC,
                                  0u, 0u, 0u, EMMC_INIT_CMD7, FALSE, "RKEMMC: FAIL CMD9\n")) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD9\n");
                EmmcFinishAsyncInit(Ext, FALSE);
            }
            return;

        case EMMC_INIT_CMD7:
            /* Use R1 (non-busy) for stby->tran CMD7 so DWCMSHC never stalls waiting for XFER_COMPLETE. */
            if (!EmmcStartInitCmd(Ext, EMMC_CMD_SELECT_CARD, ((ULONG)Ext->Rca) << 16,
                                  SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                  0u, 0u, 0u, EMMC_INIT_CMD8_START, FALSE, "RKEMMC: FAIL CMD7\n")) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD7\n");
                EmmcFinishAsyncInit(Ext, FALSE);
            }
            return;

        case EMMC_INIT_CMD8_START:
            EmmcZeroMemory(Ext->ExtCsdBuf, sizeof(Ext->ExtCsdBuf));
            Ext->InitTicks = 0u;
            if (!EmmcStartInitCmd(Ext, EMMC_CMD_SEND_EXT_CSD, 0u,
                                  SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX | SDHCI_CMD_DATA,
                                  SDHCI_TRNS_READ, 512u, 1u, EMMC_INIT_CMD8_DATA, FALSE, "RKEMMC: FAIL CMD8 start\n")) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD8 start\n");
                EmmcFinishAsyncInit(Ext, FALSE);
            }
            return;

        case EMMC_INIT_CMD8_DATA:
        {
            BOOLEAN ready = FALSE;
            for (i = 0u; i < 200u; i++) {
                sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
                err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
                if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
                    EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
                    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                    EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD8 err\n");
                    EmmcFinishAsyncInit(Ext, FALSE);
                    return;
                }
                if ((sts & SDHCI_INT_BUF_RD_READY) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, SDHCI_INT_BUF_RD_READY);
                    ready = TRUE;
                    break;
                }
                StorPortStallExecution(1u);
            }
            if (!ready) {
                if (++Ext->InitTicks >= 100u) {
                    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                    EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD8 timeout\n");
                    EmmcFinishAsyncInit(Ext, FALSE);
                    return;
                }
                StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
                return;
            }
            for (i = 0u; i < (512u / 4u); i++) {
                ULONG val = EmmcRead32(Ext, SDHCI_BUFFER_DATA_PORT);
                StorPortCopyMemory(Ext->ExtCsdBuf + (i * 4u), &val, 4u);
            }
            Ext->InitTicks = 0u;
            Ext->InitState = EMMC_INIT_CMD8_XFER;
            StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
            return;
        }

        case EMMC_INIT_CMD8_XFER:
        {
            BOOLEAN done = FALSE;
            for (i = 0u; i < 200u; i++) {
                sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
                err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
                if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
                    EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
                    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                    EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD8 xfer\n");
                    EmmcFinishAsyncInit(Ext, FALSE);
                    return;
                }
                if ((sts & SDHCI_INT_XFER_COMPLETE) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, SDHCI_INT_XFER_COMPLETE);
                    done = TRUE;
                    break;
                }
                StorPortStallExecution(1u);
            }
            if (!done) {
                if (++Ext->InitTicks >= 50u) {
                    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                    EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD8 xfer timeout\n");
                    EmmcFinishAsyncInit(Ext, FALSE);
                    return;
                }
                StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
                return;
            }
            Ext->TotalSectors = rk3562_emmc_parse_ext_csd_sectors(Ext->ExtCsdBuf);
            {
                ULONG cacheSize =
                    (ULONG)Ext->ExtCsdBuf[249] |
                    ((ULONG)Ext->ExtCsdBuf[250] << 8) |
                    ((ULONG)Ext->ExtCsdBuf[251] << 16) |
                    ((ULONG)Ext->ExtCsdBuf[252] << 24);
                /* JEDEC JESD84-B51 Sec 6.6.11: only flush when CACHE_SIZE > 0 and CACHE_CTRL[33] bit 0 is set. */
                Ext->CacheEnabled = (cacheSize > 0u && (Ext->ExtCsdBuf[33] & 0x01u) != 0u) ? TRUE : FALSE;
            }
            if (Ext->TotalSectors == 0u) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL TotalSectors=0\n");
                EmmcFinishAsyncInit(Ext, FALSE);
                return;
            }
            Ext->InitState = EMMC_INIT_CMD6_BUSWIDTH;
            StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
            return;
        }

        case EMMC_INIT_CMD6_BUSWIDTH:
            Ext->InitTicks = 0u;
            if (!EmmcStartInitCmd(Ext, EMMC_CMD_SWITCH, EMMC_SWITCH_WRITE_BYTE(EMMC_EXT_CSD_BUS_WIDTH, 2u),
                                  SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                  0u, 0u, 0u, EMMC_INIT_CMD6_WAIT_XFER, FALSE, "RKEMMC: FAIL CMD6 8-bit\n")) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD6 8-bit\n");
                EmmcFinishAsyncInit(Ext, FALSE);
            }
            return;

        case EMMC_INIT_CMD6_WAIT_XFER:
        {
            BOOLEAN done = FALSE;
            for (i = 0u; i < 200u; i++) {
                sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
                err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
                if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
                    EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
                    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                    EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD6 busy err\n");
                    EmmcFinishAsyncInit(Ext, FALSE);
                    return;
                }
                if ((sts & SDHCI_INT_XFER_COMPLETE) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, SDHCI_INT_XFER_COMPLETE);
                    done = TRUE;
                    break;
                }
                StorPortStallExecution(1u);
            }
            if (!done) {
                if (++Ext->InitTicks >= RK3562_EMMC_INIT_MAX_TICKS) {
                    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                    EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD6 busy timeout\n");
                    EmmcFinishAsyncInit(Ext, FALSE);
                    return;
                }
                StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
                return;
            }
            Ext->InitTicks = 0u;
            Ext->InitState = EMMC_INIT_CMD6_WAIT_READY;
            StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
            return;
        }

        case EMMC_INIT_CMD6_WAIT_READY:
            if (!EmmcStartInitCmd(Ext, EMMC_CMD_SEND_STATUS, ((ULONG)Ext->Rca) << 16,
                                  SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                  0u, 0u, 0u, EMMC_INIT_CMD6_CHECK_READY, TRUE, NULL)) {
                if (++Ext->InitTicks >= RK3562_EMMC_INIT_MAX_TICKS) {
                    EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD6 ready timeout\n");
                    EmmcFinishAsyncInit(Ext, FALSE);
                    return;
                }
                StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
            }
            return;

        case EMMC_INIT_CMD6_CHECK_READY:
            if ((Ext->InitCmdResp[0] & (1u << 8)) != 0u && ((Ext->InitCmdResp[0] >> 9) & 0xFu) == 4u) {
                UCHAR hc1 = EmmcRead8(Ext, SDHCI_HOST_CONTROL1);
                hc1 = (UCHAR)((hc1 & ~SDHCI_HCTL1_BUS_WIDTH_4) | SDHCI_HCTL1_BUS_WIDTH_8);
                EmmcWrite8(Ext, SDHCI_HOST_CONTROL1, hc1);
                EmmcSetClock(Ext, RK3562_CRU_CCLK_EMMC_24MHZ, 24000000u);
                (VOID)EmmcSendQuickCmd(Ext, EMMC_CMD_SET_BLOCKLEN, RK3562_EMMC_SECTOR_SIZE,
                                       SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                       0u, 0u, 0u, 150u, resp);
                EmmcFinishAsyncInit(Ext, TRUE);
                return;
            }
            if (++Ext->InitTicks >= RK3562_EMMC_INIT_MAX_TICKS) {
                EmmcRamoopsLog(Ext, "RKEMMC: FAIL CMD6 ready timeout\n");
                EmmcFinishAsyncInit(Ext, FALSE);
                return;
            }
            Ext->InitState = EMMC_INIT_CMD6_WAIT_READY;
            StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
            return;

        default:
            return;
    }
}

static VOID EmmcCompleteActiveIo(_Inout_ PRK3562_EMMC_EXT Ext, _In_ BOOLEAN Success, _In_ UCHAR ForcedSrbStatus)
{
    PSCSI_REQUEST_BLOCK legacySrb = Ext->ActiveSrb;
    PVOID               srb       = (PVOID)legacySrb;
    BOOLEAN             isRead    = Ext->IoIsRead;
    BOOLEAN             isFlush   = Ext->IoIsFlush;
    ULONG               needBytes = Ext->IoNeedBytes;
    ULONG               totalSec  = Ext->IoTotalSectors;

    Ext->ActiveSrb          = NULL;
    Ext->IoState            = EMMC_IO_IDLE;
    Ext->IoIsDma            = FALSE;
    Ext->IoRemainingSectors = 0u;
    Ext->IoChunkSectors     = 0u;
    Ext->IoChunkBlockIdx    = 0u;
    Ext->IoWaitTicks        = 0u;

    if (!legacySrb) {
        return;
    }

    if (ForcedSrbStatus != 0u) {
        SrbSetSrbStatus(srb, ForcedSrbStatus);
    } else if (Success) {
        if (!isFlush) {
            if (isRead) {
                Ext->ReadSectors += totalSec;
            } else {
                Ext->WriteSectors += totalSec;
            }
            SrbSetDataTransferLength(srb, needBytes);
        }
        SrbSetSrbStatus(srb, SRB_STATUS_SUCCESS);
    } else if (isFlush) {
        SrbSetSrbStatus(srb, SRB_STATUS_ERROR);
    } else {
        EmmcSetSense(srb, SCSI_SENSE_MEDIUM_ERROR, isRead ? 0x11u : 0x0Cu);
    }

    StorPortNotification(RequestComplete, Ext, legacySrb);
}

static VOID EmmcAbortAllAsync(_Inout_ PRK3562_EMMC_EXT Ext, _In_ UCHAR SrbStatus)
{
    StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 0u);
    Ext->InitState = EMMC_INIT_IDLE;
    Ext->InitTicks = 0u;
    if (Ext->AdapterPaused) {
        Ext->AdapterPaused = FALSE;
        StorPortResume(Ext);
    }
    if (Ext->ResetPendingSrb) {
        PSCSI_REQUEST_BLOCK resetSrb = Ext->ResetPendingSrb;
        Ext->ResetPendingSrb = NULL;
        SrbSetSrbStatus((PVOID)resetSrb, SrbStatus);
        StorPortNotification(RequestComplete, Ext, resetSrb);
    }
    if (Ext->ActiveSrb) {
        if (Ext->SdhciBase) {
            EmmcWrite16(Ext, SDHCI_INT_SIGNAL_ENABLE, 0u);
            EmmcWrite16(Ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0u);
            EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
        }
        EmmcCompleteActiveIo(Ext, FALSE, SrbStatus);
    }
}

static VOID EmmcIoFailChunk(_Inout_ PRK3562_EMMC_EXT Ext)
{
    ULONG  resp[4];
    USHORT sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
    USHORT err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
    ULONG  meta = ((ULONG)Ext->IoState << 24) |
                  ((Ext->IoIsFlush ? 2u : (Ext->IoIsRead ? 0u : 1u)) << 16) |
                  (ULONG)Ext->IoChunkSectors;
    EmmcLogHexTag(Ext, "RKEMMC: IOFAIL", meta, (((ULONG)err) << 16) | (ULONG)sts);
    EmmcWrite16(Ext, SDHCI_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(Ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
    EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
    if (!Ext->IoIsFlush && Ext->IoChunkSectors > 1u) {
        /* 24 MHz CMD12 takes ~7 us; bound wait to 50 us to respect DIRQL latency budget. */
        (VOID)EmmcSendQuickCmd(
            Ext,
            EMMC_CMD_STOP_TRANSMISSION,
            0u,
            SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
            0u, 0u, 0u, 50u, resp);
    }
    Ext->ErrorCount++;
    EmmcCompleteActiveIo(Ext, FALSE, 0u);
}

/* Non-coherent ARM64 (_CCA=0): clean+invalidate CPU D-cache lines covering an ADMA2 data buffer. */
static VOID EmmcCacheMaintRange(_In_opt_ const VOID * Buf, _In_ ULONG Len)
{
    ULONG_PTR start;
    ULONG_PTR end;
    ULONG_PTR line;

    if (!Buf || Len == 0u) {
        return;
    }
    start = ((ULONG_PTR)Buf) & ~(ULONG_PTR)63u;
    end   = (ULONG_PTR)Buf + (ULONG_PTR)Len;
    for (line = start; line < end; line += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(line) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* Build 32-bit ADMA2 descriptor table for a full SRB when SG segments are 4-byte aligned and < 4 GiB. */
static BOOLEAN EmmcPrepareAdma2(_Inout_ PRK3562_EMMC_EXT Ext)
{
    PSTOR_SCATTER_GATHER_LIST sg;
    rk3562_sg_seg_t           segs[32];
    ULONG                     rem;
    ULONG                     count = 0u;
    ULONG                     i;
    uint32_t                  descCount;

    if (!Ext || !Ext->AdmaTable || Ext->AdmaTablePhys == 0u || !Ext->ActiveSrb || Ext->IoIsFlush) {
        return FALSE;
    }
    if (Ext->IoRemainingSectors != Ext->IoTotalSectors || Ext->IoRemainingSectors > RK3562_EMMC_CHUNK_SECTORS) {
        return FALSE;
    }

    sg = StorPortGetScatterGatherList(Ext, Ext->ActiveSrb);
    if (!sg || sg->NumberOfElements == 0u || sg->NumberOfElements > 32u) {
        return FALSE;
    }

    rem = Ext->IoNeedBytes;
    for (i = 0u; i < sg->NumberOfElements && rem > 0u; i++) {
        ULONGLONG pa  = (ULONGLONG)sg->List[i].PhysicalAddress.QuadPart;
        ULONG     len = sg->List[i].Length;
        if (len > rem) {
            len = rem;
        }
        if (len == 0u) {
            continue;
        }
        segs[count].phys_addr = pa;
        segs[count].length    = len;
        count++;
        rem -= len;
    }
    if (rem != 0u || count == 0u) {
        return FALSE;
    }

    descCount = rk3562_emmc_build_adma2_32(segs, count, Ext->AdmaTable, RK3562_EMMC_MAX_ADMA_DESCS);
    if (descCount == 0u) {
        return FALSE;
    }

    /* Guarantee uncached ADMA2 descriptors and non-coherent (_CCA=0) data buffer lines are synced to DRAM. */
    EmmcCacheMaintRange(Ext->IoBufPtr, Ext->IoNeedBytes);
    __asm__ volatile("dsb sy" ::: "memory");
    return TRUE;
}

/* Non-blocking Storport I/O state machine:
 * - Fast path: 32-bit ADMA2 hardware DMA + GSIV 95 interrupt (1 IRQ per 64 KB SRB, ~22 MB/s, <15 us CPU)
 * - Fallback path: PIO with shared per-callback stall budget <= 240 us and <= 8 sectors per tick. */
static VOID EmmcIoStep(_Inout_ PRK3562_EMMC_EXT Ext)
{
    ULONG  stallBudgetUs = 240u;
    USHORT sts;
    USHORT err;

    if (!Ext || !Ext->ActiveSrb || !Ext->SdhciBase) {
        return;
    }

    for (;;) {
        switch (Ext->IoState) {
            case EMMC_IO_START_CHUNK:
            {
                ULONG inhibitMask = SDHCI_PRES_CMD_INHIBIT | SDHCI_PRES_DAT_INHIBIT;
                ULONG waitUs      = (stallBudgetUs > 80u) ? 80u : stallBudgetUs;
                BOOLEAN cleared   = FALSE;
                while (waitUs > 0u) {
                    if ((EmmcRead32(Ext, SDHCI_PRESENT_STATE) & inhibitMask) == 0u) {
                        cleared = TRUE;
                        break;
                    }
                    StorPortStallExecution(1u);
                    waitUs--;
                    stallBudgetUs--;
                }
                if (!cleared) {
                    if (++Ext->IoWaitTicks >= RK3562_EMMC_IO_MAX_TICKS) {
                        EmmcIoFailChunk(Ext);
                        return;
                    }
                    StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
                    return;
                }

                Ext->IoWaitTicks = 0u;
                EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
                EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);

                if (Ext->IoIsFlush) {
                    EmmcWrite16(Ext, SDHCI_TRANSFER_MODE, 0u);
                    EmmcWrite32(Ext, SDHCI_ARGUMENT, EMMC_SWITCH_WRITE_BYTE(EMMC_EXT_CSD_FLUSH_CACHE, 1u));
                    EmmcWrite16(
                        Ext,
                        SDHCI_COMMAND,
                        SDHCI_MAKE_CMD(
                            EMMC_CMD_SWITCH,
                            SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX));
                } else {
                    ULONG  chunk = (Ext->IoRemainingSectors > RK3562_EMMC_CHUNK_SECTORS)
                                       ? RK3562_EMMC_CHUNK_SECTORS
                                       : Ext->IoRemainingSectors;
                    ULONG  arg   = Ext->HighCapacity
                                       ? (ULONG)Ext->IoLba
                                       : (ULONG)(Ext->IoLba * RK3562_EMMC_SECTOR_SIZE);
                    UCHAR  cmd;
                    USHORT mode;

                    Ext->IoChunkSectors  = (USHORT)chunk;
                    Ext->IoChunkBlockIdx = 0u;
                    Ext->IoIsDma         = Ext->UseDmaMode;
                    if (chunk == 1u) {
                        cmd  = Ext->IoIsRead ? EMMC_CMD_READ_SINGLE_BLOCK : EMMC_CMD_WRITE_SINGLE_BLOCK;
                        mode = Ext->IoIsRead ? SDHCI_TRNS_READ : 0u;
                    } else {
                        cmd  = Ext->IoIsRead ? EMMC_CMD_READ_MULTIPLE_BLOCK : EMMC_CMD_WRITE_MULTIPLE_BLOCK;
                        mode = (USHORT)(SDHCI_TRNS_MULTI | SDHCI_TRNS_BLK_CNT_EN | SDHCI_TRNS_AUTO_CMD12 |
                                        (Ext->IoIsRead ? SDHCI_TRNS_READ : 0u));
                    }

                    if (Ext->UseDmaMode) {
                        UCHAR hc1;
                        /* Never silently fall back to PIO under Storport HAL DMA on non-coherent ARM64 (_CCA=0),
                         * because HalPutScatterGatherList would bounce/invalidate CPU-written PIO buffers. */
                        if (!EmmcPrepareAdma2(Ext)) {
                            EmmcLogHexTag(Ext, "RKEMMC: DMA_UNMAP", (ULONG)Ext->IoLba, Ext->IoNeedBytes);
                            Ext->ErrorCount++;
                            EmmcCompleteActiveIo(Ext, FALSE, SRB_STATUS_ERROR);
                            return;
                        }
                        hc1 = EmmcRead8(Ext, SDHCI_HOST_CONTROL1);
                        hc1 = (UCHAR)((hc1 & ~(UCHAR)(3u << 3)) | SDHCI_HCTL1_DMA_ADMA2_32);
                        EmmcWrite8(Ext, SDHCI_HOST_CONTROL1, hc1);
                        EmmcWrite32(Ext, SDHCI_ADMA_ADDRESS_LO, Ext->AdmaTablePhys);
                        EmmcWrite32(Ext, SDHCI_ADMA_ADDRESS_HI, 0u);
                        EmmcWrite16(Ext, SDHCI_BLOCK_SIZE, (USHORT)(0x7000u | RK3562_EMMC_SECTOR_SIZE));
                        EmmcWrite16(Ext, SDHCI_BLOCK_COUNT, Ext->IoChunkSectors);
                        EmmcWrite16(Ext, SDHCI_TRANSFER_MODE, (USHORT)(mode | SDHCI_TRNS_DMA));

                        Ext->IoWaitTicks = 0u;
                        Ext->IoState     = EMMC_IO_WAIT_DMA_IRQ;
                        StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 500000u);
                        EmmcWrite16(Ext, SDHCI_INT_SIGNAL_ENABLE, SDHCI_INT_XFER_COMPLETE);
                        EmmcWrite16(Ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0xFFFFu);
                        EmmcWrite32(Ext, SDHCI_ARGUMENT, arg);
                        EmmcWrite16(
                            Ext,
                            SDHCI_COMMAND,
                            SDHCI_MAKE_CMD(cmd, SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX | SDHCI_CMD_DATA));
                        return;
                    }

                    EmmcWrite16(Ext, SDHCI_BLOCK_SIZE, RK3562_EMMC_SECTOR_SIZE);
                    EmmcWrite16(Ext, SDHCI_BLOCK_COUNT, Ext->IoChunkSectors);
                    EmmcWrite16(Ext, SDHCI_TRANSFER_MODE, mode);
                    EmmcWrite32(Ext, SDHCI_ARGUMENT, arg);
                    EmmcWrite16(
                        Ext,
                        SDHCI_COMMAND,
                        SDHCI_MAKE_CMD(cmd, SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX | SDHCI_CMD_DATA));
                }

                Ext->IoState = EMMC_IO_WAIT_CMD;
                break;
            }

            case EMMC_IO_WAIT_DMA_IRQ:
            {
                /* 500 ms ADMA2 hardware watchdog: recovers if XFER_COMPLETE arrived without IRQ delivery. */
                sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
                err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
                if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
                    EmmcLogHexTag(Ext, "RKEMMC: DMAERR_WD", EmmcRead32(Ext, SDHCI_ADMA_ERROR), (((ULONG)err) << 16) | (ULONG)sts);
                    EmmcIoFailChunk(Ext);
                    return;
                }
                if ((sts & SDHCI_INT_XFER_COMPLETE) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_SIGNAL_ENABLE, 0u);
                    EmmcWrite16(Ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0u);
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, SDHCI_INT_XFER_COMPLETE);
                    Ext->IoWaitTicks = 0u;
                    if (!Ext->IoIsRead) {
                        Ext->IoState = EMMC_IO_WAIT_CARD_READY;
                        break;
                    }
                    EmmcCacheMaintRange(Ext->IoBufPtr, Ext->IoNeedBytes);
                    if (!Ext->LoggedLba1 && Ext->IoLba <= 1ULL && Ext->IoLba + Ext->IoChunkSectors > 1ULL && Ext->IoBufPtr) {
                        ULONG off = (ULONG)(1ULL - Ext->IoLba) * RK3562_EMMC_SECTOR_SIZE;
                        ULONG w0 = 0u, w1 = 0u;
                        StorPortCopyMemory(&w0, Ext->IoBufPtr + off, 4u);
                        StorPortCopyMemory(&w1, Ext->IoBufPtr + off + 4u, 4u);
                        Ext->LoggedLba1 = TRUE;
                        EmmcLogHexTag(Ext, "RKEMMC: LBA1", w0, w1);
                    }
                    Ext->IoLba              += Ext->IoChunkSectors;
                    Ext->IoRemainingSectors -= Ext->IoChunkSectors;
                    EmmcCompleteActiveIo(Ext, TRUE, 0u);
                    return;
                }
                if (++Ext->IoWaitTicks >= RK3562_EMMC_DMA_WD_TICKS) {
                    EmmcLogHexTag(Ext, "RKEMMC: DMA_TMO", (ULONG)Ext->IoLba, (((ULONG)err) << 16) | (ULONG)sts);
                    EmmcIoFailChunk(Ext);
                    return;
                }
                StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 500000u);
                return;
            }

            case EMMC_IO_WAIT_CMD:
            {
                BOOLEAN cmdDone = FALSE;
                ULONG   waitUs  = (stallBudgetUs > 80u) ? 80u : stallBudgetUs;
                while (waitUs > 0u) {
                    sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
                    err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
                    if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
                        EmmcIoFailChunk(Ext);
                        return;
                    }
                    if ((sts & SDHCI_INT_CMD_COMPLETE) != 0u) {
                        EmmcWrite16(Ext, SDHCI_INT_STATUS, SDHCI_INT_CMD_COMPLETE);
                        cmdDone = TRUE;
                        break;
                    }
                    StorPortStallExecution(1u);
                    waitUs--;
                    stallBudgetUs--;
                }
                if (!cmdDone) {
                    if (++Ext->IoWaitTicks >= RK3562_EMMC_IO_MAX_TICKS) {
                        EmmcIoFailChunk(Ext);
                        return;
                    }
                    StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
                    return;
                }
                Ext->IoWaitTicks = 0u;
                Ext->IoState     = Ext->IoIsFlush ? EMMC_IO_WAIT_XFER : EMMC_IO_PIO_CHUNK;
                if (stallBudgetUs < 40u) {
                    StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
                    return;
                }
                break;
            }

            case EMMC_IO_PIO_CHUNK:
            {
                USHORT readyBit = Ext->IoIsRead ? SDHCI_INT_BUF_RD_READY : SDHCI_INT_BUF_WR_READY;
                ULONG  presBit  = Ext->IoIsRead ? SDHCI_PRES_BUF_RD_EN : SDHCI_PRES_BUF_WR_EN;
                ULONG  sectorsThisTick = 0u;

                while (Ext->IoChunkBlockIdx < Ext->IoChunkSectors) {
                    BOOLEAN blkReady = FALSE;
                    if (sectorsThisTick >= RK3562_EMMC_PIO_MAX_PER_TICK) {
                        StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
                        return;
                    }
                    while (stallBudgetUs > 0u) {
                        sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
                        err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
                        if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
                            EmmcIoFailChunk(Ext);
                            return;
                        }
                        /* SDHCI 3.0 Sec 3.7.2: BUF_RD/WR_READY is edge-latched on 0->1 of PRESENT_STATE,
                         * so check PRESENT_STATE level as well when >= 2 blocks buffer in the FIFO. */
                        if ((sts & readyBit) != 0u || (EmmcRead32(Ext, SDHCI_PRESENT_STATE) & presBit) != 0u) {
                            if ((sts & readyBit) != 0u) {
                                EmmcWrite16(Ext, SDHCI_INT_STATUS, readyBit);
                            }
                            blkReady = TRUE;
                            break;
                        }
                        StorPortStallExecution(1u);
                        stallBudgetUs--;
                    }
                    if (!blkReady) {
                        if (++Ext->IoWaitTicks >= RK3562_EMMC_IO_MAX_TICKS) {
                            EmmcIoFailChunk(Ext);
                            return;
                        }
                        StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
                        return;
                    }

                    {
                        UCHAR * blkPtr = Ext->IoBufPtr + ((SIZE_T)Ext->IoChunkBlockIdx * RK3562_EMMC_SECTOR_SIZE);
                        ULONG   w;
                        if (Ext->IoIsRead) {
                            for (w = 0u; w < (RK3562_EMMC_SECTOR_SIZE / 4u); w++) {
                                ULONG val = EmmcRead32(Ext, SDHCI_BUFFER_DATA_PORT);
                                StorPortCopyMemory(blkPtr + (w * 4u), &val, 4u);
                            }
                        } else {
                            for (w = 0u; w < (RK3562_EMMC_SECTOR_SIZE / 4u); w++) {
                                ULONG val;
                                StorPortCopyMemory(&val, blkPtr + (w * 4u), 4u);
                                EmmcWrite32(Ext, SDHCI_BUFFER_DATA_PORT, val);
                            }
                        }
                    }
                    Ext->IoChunkBlockIdx++;
                    Ext->IoWaitTicks = 0u;
                    sectorsThisTick++;
                }

                Ext->IoState = EMMC_IO_WAIT_XFER;
                if (stallBudgetUs < 40u) {
                    StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
                    return;
                }
                break;
            }

            case EMMC_IO_WAIT_XFER:
            {
                BOOLEAN xferDone = FALSE;
                while (stallBudgetUs > 0u) {
                    sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
                    err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
                    if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
                        EmmcIoFailChunk(Ext);
                        return;
                    }
                    if ((sts & SDHCI_INT_XFER_COMPLETE) != 0u) {
                        EmmcWrite16(Ext, SDHCI_INT_STATUS, SDHCI_INT_XFER_COMPLETE);
                        xferDone = TRUE;
                        break;
                    }
                    StorPortStallExecution(1u);
                    stallBudgetUs--;
                }
                if (!xferDone) {
                    if (++Ext->IoWaitTicks >= RK3562_EMMC_IO_MAX_TICKS) {
                        EmmcIoFailChunk(Ext);
                        return;
                    }
                    StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
                    return;
                }

                Ext->IoWaitTicks = 0u;
                if (Ext->IoIsFlush || !Ext->IoIsRead) {
                    Ext->IoState = EMMC_IO_WAIT_CARD_READY;
                    StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
                    return;
                }

                Ext->IoLba              += Ext->IoChunkSectors;
                Ext->IoBufPtr           += ((SIZE_T)Ext->IoChunkSectors * RK3562_EMMC_SECTOR_SIZE);
                Ext->IoRemainingSectors -= Ext->IoChunkSectors;
                if (Ext->IoRemainingSectors == 0u) {
                    EmmcCompleteActiveIo(Ext, TRUE, 0u);
                    return;
                }
                Ext->IoState = EMMC_IO_START_CHUNK;
                StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
                return;
            }

            case EMMC_IO_WAIT_CARD_READY:
            {
                ULONG resp[4];
                if (EmmcSendQuickCmd(Ext, EMMC_CMD_SEND_STATUS, ((ULONG)Ext->Rca) << 16,
                                     SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                     0u, 0u, 0u, 200u, resp)) {
                    /* Bit 8 = READY_FOR_DATA, Bits [12:9] = CURRENT_STATE (4 = TRAN). */
                    if ((resp[0] & (1u << 8)) != 0u && ((resp[0] >> 9) & 0xFu) == 4u) {
                        Ext->IoWaitTicks = 0u;
                        if (Ext->IoIsFlush) {
                            EmmcCompleteActiveIo(Ext, TRUE, 0u);
                            return;
                        }
                        Ext->IoLba              += Ext->IoChunkSectors;
                        Ext->IoBufPtr           += ((SIZE_T)Ext->IoChunkSectors * RK3562_EMMC_SECTOR_SIZE);
                        Ext->IoRemainingSectors -= Ext->IoChunkSectors;
                        if (Ext->IoRemainingSectors == 0u) {
                            EmmcCompleteActiveIo(Ext, TRUE, 0u);
                            return;
                        }
                        Ext->IoState = EMMC_IO_START_CHUNK;
                        StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 100u);
                        return;
                    }
                }

                if (++Ext->IoWaitTicks >= RK3562_EMMC_IO_MAX_TICKS) {
                    EmmcLogHexTag(Ext, "RKEMMC: BUSY_TMO", (ULONG)Ext->IoLba, Ext->IoRemainingSectors);
                    Ext->ErrorCount++;
                    EmmcCompleteActiveIo(Ext, FALSE, 0u);
                    return;
                }
                StorPortNotification(RequestTimerCall, Ext, EmmcMasterTimerCallback, 1000u);
                return;
            }

            default:
                return;
        }
    }
}

static VOID NTAPI EmmcMasterTimerCallback(_In_ PVOID DeviceExtension)
{
    PRK3562_EMMC_EXT ext = (PRK3562_EMMC_EXT)DeviceExtension;
    if (!ext || !ext->SdhciBase) {
        return;
    }
    if (ext->InitState != EMMC_INIT_IDLE) {
        EmmcInitStep(ext);
        return;
    }
    if (ext->ActiveSrb != NULL) {
        EmmcIoStep(ext);
    }
}

static VOID EmmcSetSense(_Inout_ PVOID Srb, _In_ UCHAR Key, _In_ UCHAR Asc)
{
    PVOID senseBuf = SrbGetSenseInfoBuffer(Srb);
    UCHAR senseLen = SrbGetSenseInfoBufferLength(Srb);
    UCHAR status   = SRB_STATUS_ERROR;

    SrbSetScsiStatus(Srb, SCSISTAT_CHECK_CONDITION);
    if (senseBuf && senseLen >= 14u) {
        PUCHAR s = (PUCHAR)senseBuf;
        EmmcZeroMemory(s, senseLen);
        s[0]  = 0x70u;
        s[2]  = Key;
        s[7]  = 10u;
        s[12] = Asc;
        status |= SRB_STATUS_AUTOSENSE_VALID;
    }
    SrbSetSrbStatus(Srb, status);
}

static ULONG NTAPI Rk3562EmmcFindAdapter(
    _In_ PVOID DeviceExtension,
    _In_ PVOID HwContext,
    _In_ PVOID BusInformation,
    _In_ PCHAR ArgumentString,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _Out_ PBOOLEAN Again)
{
    PRK3562_EMMC_EXT ext = (PRK3562_EMMC_EXT)DeviceExtension;
    PACCESS_RANGE    ranges;
    USHORT           vendorPtr;

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(ArgumentString);

    *Again = FALSE;
    if (!ext || !ConfigInfo || ConfigInfo->NumberOfAccessRanges == 0u || !ConfigInfo->AccessRanges) {
        return SP_RETURN_NOT_FOUND;
    }

    ranges = *(ConfigInfo->AccessRanges);
    if (!ranges || ranges[0].RangeLength < 0x1000u) {
        return SP_RETURN_NOT_FOUND;
    }

    ext->SdhciBase = (volatile UCHAR *)StorPortGetDeviceBase(
        ext,
        ConfigInfo->AdapterInterfaceType,
        ConfigInfo->SystemIoBusNumber,
        ranges[0].RangeStart,
        ranges[0].RangeLength,
        FALSE);
    if (!ext->SdhciBase) {
        return SP_RETURN_ERROR;
    }

    ext->IsRk3562Hw = (ranges[0].RangeStart.QuadPart == 0xFF870000LL) ? TRUE : FALSE;

    /* Map RK3562 PERI_CRU (0xFF130000) via Storport-managed AccessRanges[1]. */
    if (ext->IsRk3562Hw && ConfigInfo->NumberOfAccessRanges >= 2u && ranges[1].RangeLength >= 0x200u) {
        ext->CruPageBase = (volatile UCHAR *)StorPortGetDeviceBase(
            ext,
            ConfigInfo->AdapterInterfaceType,
            ConfigInfo->SystemIoBusNumber,
            ranges[1].RangeStart,
            ranges[1].RangeLength,
            FALSE);
    } else {
        ext->CruPageBase = NULL;
    }

    /* Map RK3562 ramoops (0x00180000, 16 KB) via Storport-managed AccessRanges[2] (zero ntoskrnl MmMapIoSpace). */
    if (ext->IsRk3562Hw && ConfigInfo->NumberOfAccessRanges >= 3u &&
        ranges[2].RangeStart.QuadPart == (LONGLONG)RK3562_RAMOOPS_BASE &&
        ranges[2].RangeLength >= RK3562_RAMOOPS_SIZE) {
        ext->RamoopsBase = (volatile RK3562_PRAM_BUF *)StorPortGetDeviceBase(
            ext,
            ConfigInfo->AdapterInterfaceType,
            ConfigInfo->SystemIoBusNumber,
            ranges[2].RangeStart,
            ranges[2].RangeLength,
            FALSE);
    } else {
        ext->RamoopsBase = NULL;
    }

    vendorPtr = EmmcRead16(ext, SDHCI_P_VENDOR_SPECIFIC_AREA) & 0x0FFFu;
    ext->VendorOff = ((vendorPtr >= 0x100u) && (vendorPtr <= 0x700u)) ? (ULONG)vendorPtr : 0x500u;

    /* Mask all SDHCI interrupt signals and clear stale normal/error status bits before Storport connects GSIV 95. */
    EmmcWrite16(ext, SDHCI_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
    EmmcWrite16(ext, SDHCI_INT_STATUS, 0xFFFFu);

    ConfigInfo->NumberOfBuses               = 1u;
    ConfigInfo->MaximumNumberOfTargets      = 1u;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1u;
    ConfigInfo->MaximumTransferLength       = RK3562_EMMC_MAX_XFER_BYTES;
    ConfigInfo->NumberOfPhysicalBreaks      = 17u;
    ConfigInfo->AlignmentMask               = 3u;
    ConfigInfo->ScatterGather               = TRUE;
    ConfigInfo->Master                      = TRUE;
    ConfigInfo->CachesData                  = FALSE;
    ConfigInfo->MapBuffers                  = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    ConfigInfo->SynchronizationModel        = StorSynchronizeHalfDuplex;
    ConfigInfo->Dma32BitAddresses           = TRUE; /* Full 32-bit ADMA2 (0..4 GiB; avoids 24-bit 16 MiB ISA bounce) */
    ConfigInfo->Dma64BitAddresses           = 0u;
    ConfigInfo->ResetTargetSupported        = TRUE;

    /* Allocate 4 KB uncached ADMA2 descriptor page (must happen AFTER DMA ConfigInfo fields are set). */
    ext->AdmaTable     = NULL;
    ext->AdmaTablePhys = 0u;
    ext->UseDmaMode    = FALSE;
    {
        PVOID uncached = StorPortGetUncachedExtension(ext, ConfigInfo, 4096u);
        if (uncached) {
            ULONG                 physLen = 0u;
            STOR_PHYSICAL_ADDRESS pa      = StorPortGetPhysicalAddress(ext, NULL, uncached, &physLen);
            if (pa.QuadPart != 0LL &&
                ((ULONGLONG)pa.QuadPart & 3ULL) == 0ULL &&
                ((ULONGLONG)pa.QuadPart + 4096ULL) <= 0x100000000ULL &&
                physLen >= 4096u) {
                EmmcZeroMemory(uncached, 4096u);
                ext->AdmaTable     = (rk3562_adma2_desc32_t *)uncached;
                ext->AdmaTablePhys = (ULONG)pa.QuadPart;
                ext->UseDmaMode    = TRUE;
            }
        }
    }
    if (!ext->UseDmaMode) {
        /* Pure PIO mode: disable Storport HAL DMA so HalPutScatterGatherList never bounces/invalidates PIO reads. */
        ConfigInfo->Master            = FALSE;
        ConfigInfo->ScatterGather     = FALSE;
        ConfigInfo->Dma32BitAddresses = FALSE;
    }

    EmmcRamoopsLog(ext, "RKEMMC: FindAdapter OK\n");
    return SP_RETURN_FOUND;
}

static BOOLEAN NTAPI Rk3562EmmcInitialize(_In_ PVOID DeviceExtension)
{
    PRK3562_EMMC_EXT ext = (PRK3562_EMMC_EXT)DeviceExtension;
    EmmcRamoopsLog(ext, "RKEMMC: HwInitialize enter\n");
    if (!ext || !ext->SdhciBase) {
        return FALSE;
    }
    EmmcStartAsyncInit(ext, NULL);
    return TRUE;
}

static BOOLEAN NTAPI Rk3562EmmcStartIo(
    _In_ PVOID DeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK LegacySrb)
{
    PRK3562_EMMC_EXT     ext = (PRK3562_EMMC_EXT)DeviceExtension;
    PVOID                srb = (PVOID)LegacySrb;
    ULONG                func;
    UCHAR                pathId = 0u;
    UCHAR                targetId = 0u;
    UCHAR                lun = 0u;
    PCDB                 cdb;
    UCHAR                cdbLen;
    PVOID                dataBuf;
    ULONG                dataLen;
    rk3562_scsi_decode_t dec;

    if (!ext || !srb) {
        return FALSE;
    }

    func = SrbGetSrbFunction(srb);
    SrbSetScsiStatus(srb, SCSISTAT_GOOD);

    if (func == SRB_FUNCTION_PNP) {
        STOR_PNP_ACTION pnpAction = StorStartDevice;
        if (((PSTORAGE_REQUEST_BLOCK)srb)->Function == SRB_FUNCTION_STORAGE_REQUEST_BLOCK) {
            PSRBEX_DATA_PNP pnpData = (PSRBEX_DATA_PNP)SrbGetSrbExDataByType(
                (PSTORAGE_REQUEST_BLOCK)srb, SrbExDataTypePnP);
            if (pnpData) {
                pnpAction = pnpData->PnPAction;
            }
        } else {
            pnpAction = ((PSCSI_PNP_REQUEST_BLOCK)srb)->PnPAction;
        }
        if (pnpAction == StorQueryCapabilities) {
            SrbSetSrbStatus(srb, SRB_STATUS_INVALID_REQUEST);
        } else {
            SrbSetSrbStatus(srb, SRB_STATUS_SUCCESS);
        }
        StorPortNotification(RequestComplete, ext, LegacySrb);
        return TRUE;
    }

    if (func == SRB_FUNCTION_POWER) {
        SrbSetSrbStatus(srb, SRB_STATUS_SUCCESS);
        StorPortNotification(RequestComplete, ext, LegacySrb);
        return TRUE;
    }

    if (func == SRB_FUNCTION_RESET_DEVICE ||
        func == SRB_FUNCTION_RESET_LOGICAL_UNIT ||
        func == SRB_FUNCTION_RESET_BUS) {
        EmmcAbortAllAsync(ext, SRB_STATUS_BUS_RESET);
        EmmcStartAsyncInit(ext, LegacySrb);
        return TRUE;
    }

    if (func == SRB_FUNCTION_FLUSH || func == SRB_FUNCTION_SHUTDOWN) {
        if (ext->InitState != EMMC_INIT_IDLE || ext->ActiveSrb != NULL) {
            SrbSetSrbStatus(srb, SRB_STATUS_BUSY);
            StorPortNotification(RequestComplete, ext, LegacySrb);
            return TRUE;
        }
        if (ext->CardReady && ext->CacheEnabled) {
            ext->ActiveSrb          = LegacySrb;
            ext->IoIsFlush          = TRUE;
            ext->IoIsRead           = FALSE;
            ext->IoTotalSectors     = 0u;
            ext->IoRemainingSectors = 0u;
            ext->IoNeedBytes        = 0u;
            ext->IoBufPtr           = NULL;
            ext->IoWaitTicks        = 0u;
            ext->IoState            = EMMC_IO_START_CHUNK;
            EmmcIoStep(ext);
            return TRUE;
        }
        SrbSetSrbStatus(srb, SRB_STATUS_SUCCESS);
        StorPortNotification(RequestComplete, ext, LegacySrb);
        return TRUE;
    }

    if (func == SRB_FUNCTION_FLUSH_QUEUE ||
        func == SRB_FUNCTION_RELEASE_QUEUE ||
        func == SRB_FUNCTION_LOCK_QUEUE ||
        func == SRB_FUNCTION_UNLOCK_QUEUE) {
        SrbSetSrbStatus(srb, SRB_STATUS_SUCCESS);
        StorPortNotification(RequestComplete, ext, LegacySrb);
        return TRUE;
    }

    if (func != SRB_FUNCTION_EXECUTE_SCSI) {
        EmmcLogHexTag(ext, "RKEMMC: UNSUPP_FUNC", func, SrbGetDataTransferLength(srb));
        SrbSetSrbStatus(srb, SRB_STATUS_INVALID_REQUEST);
        StorPortNotification(RequestComplete, ext, LegacySrb);
        return TRUE;
    }

    SrbGetPathTargetLun(srb, &pathId, &targetId, &lun);
    if (pathId != 0u || targetId != 0u || lun != 0u) {
        SrbSetSrbStatus(srb, SRB_STATUS_SELECTION_TIMEOUT);
        StorPortNotification(RequestComplete, ext, LegacySrb);
        return TRUE;
    }

    if (ext->InitState != EMMC_INIT_IDLE || ext->ActiveSrb != NULL) {
        SrbSetSrbStatus(srb, SRB_STATUS_BUSY);
        StorPortNotification(RequestComplete, ext, LegacySrb);
        return TRUE;
    }

    if (!ext->CardReady) {
        if (ext->InitFailCount < RK3562_EMMC_INIT_MAX_RETRY) {
            EmmcStartAsyncInit(ext, NULL);
            SrbSetSrbStatus(srb, SRB_STATUS_BUSY);
        } else {
            EmmcSetSense(srb, SCSI_SENSE_NOT_READY, 0x04u);
        }
        StorPortNotification(RequestComplete, ext, LegacySrb);
        return TRUE;
    }

    cdb     = SrbGetCdb(srb);
    cdbLen  = SrbGetCdbLength(srb);
    dataBuf = SrbGetDataBuffer(srb);
    dataLen = SrbGetDataTransferLength(srb);

    if (!cdb || !rk3562_emmc_decode_scsi(
            (const uint8_t *)cdb,
            cdbLen,
            ext->TotalSectors,
            (uint8_t *)dataBuf,
            dataLen,
            &dec)) {
        EmmcSetSense(srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x20u);
        StorPortNotification(RequestComplete, ext, LegacySrb);
        return TRUE;
    }

    switch (dec.action) {
        case RK3562_SCSI_ACT_COMPLETE_OK:
            if (dec.reply_bytes > 0u) {
                SrbSetDataTransferLength(srb, dec.reply_bytes);
            }
            SrbSetSrbStatus(srb, SRB_STATUS_SUCCESS);
            break;

        case RK3562_SCSI_ACT_FLUSH_CACHE:
            if (!ext->CacheEnabled) {
                SrbSetSrbStatus(srb, SRB_STATUS_SUCCESS);
                break;
            }
            ext->ActiveSrb          = LegacySrb;
            ext->IoIsFlush          = TRUE;
            ext->IoIsRead           = FALSE;
            ext->IoTotalSectors     = 0u;
            ext->IoRemainingSectors = 0u;
            ext->IoNeedBytes        = 0u;
            ext->IoBufPtr           = NULL;
            ext->IoWaitTicks        = 0u;
            ext->IoState            = EMMC_IO_START_CHUNK;
            EmmcIoStep(ext);
            return TRUE;

        case RK3562_SCSI_ACT_READ_BLOCKS:
        case RK3562_SCSI_ACT_WRITE_BLOCKS:
        {
            BOOLEAN   isRead      = (dec.action == RK3562_SCSI_ACT_READ_BLOCKS);
            ULONGLONG needBytes64 = (ULONGLONG)dec.sector_count * (ULONGLONG)RK3562_EMMC_SECTOR_SIZE;
            if (!dataBuf || needBytes64 == 0ULL || needBytes64 > 0xFFFFFFFFULL || (ULONGLONG)dataLen < needBytes64) {
                EmmcLogHexTag(ext, "RKEMMC: OVERRUN", dec.sector_count, dataLen);
                SrbSetSrbStatus(srb, SRB_STATUS_DATA_OVERRUN);
                break;
            }
            ext->ActiveSrb          = LegacySrb;
            ext->IoIsFlush          = FALSE;
            ext->IoIsRead           = isRead;
            ext->IoLba              = dec.lba;
            ext->IoTotalSectors     = dec.sector_count;
            ext->IoRemainingSectors = dec.sector_count;
            ext->IoNeedBytes        = (ULONG)needBytes64;
            ext->IoBufPtr           = (UCHAR *)dataBuf;
            ext->IoChunkSectors     = 0u;
            ext->IoChunkBlockIdx    = 0u;
            ext->IoWaitTicks        = 0u;
            ext->IoState            = EMMC_IO_START_CHUNK;
            EmmcIoStep(ext);
            return TRUE;
        }

        case RK3562_SCSI_ACT_CHECK_COND_LBA_OOR:
            EmmcLogHexTag(ext, "RKEMMC: LBA_OOR", (ULONG)dec.lba, dec.sector_count);
            EmmcSetSense(srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x21u);
            break;

        default:
        {
            const UCHAR * rawCdb = (const UCHAR *)cdb;
            ULONG         w0 = ((ULONG)rawCdb[0] << 24) |
                               ((cdbLen > 1u ? (ULONG)rawCdb[1] : 0u) << 16) |
                               ((cdbLen > 2u ? (ULONG)rawCdb[2] : 0u) << 8) |
                               (cdbLen > 3u ? (ULONG)rawCdb[3] : 0u);
            EmmcLogHexTag(ext, "RKEMMC: UNSUPP_CDB", w0, ((ULONG)cdbLen << 16) | (dataLen & 0xFFFFu));
            EmmcSetSense(srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x20u);
            break;
        }
    }

    StorPortNotification(RequestComplete, ext, LegacySrb);
    return TRUE;
}

static BOOLEAN NTAPI Rk3562EmmcInterrupt(_In_ PVOID DeviceExtension)
{
    PRK3562_EMMC_EXT ext = (PRK3562_EMMC_EXT)DeviceExtension;
    USHORT sigEn;
    USHORT errSigEn;
    USHORT sts;
    USHORT err;
    if (!ext || !ext->SdhciBase) {
        return FALSE;
    }
    /* Do not consume polled status bits when all SDHCI interrupt signals are masked. */
    sigEn    = EmmcRead16(ext, SDHCI_INT_SIGNAL_ENABLE);
    errSigEn = EmmcRead16(ext, SDHCI_ERR_INT_SIGNAL_ENABLE);
    if (sigEn == 0u && errSigEn == 0u) {
        return FALSE;
    }
    sts = EmmcRead16(ext, SDHCI_INT_STATUS);
    err = EmmcRead16(ext, SDHCI_ERR_INT_STATUS);
    if (sts == 0u && err == 0u) {
        return FALSE;
    }
    /* Clear SDHCI_ERR_INT_STATUS before SDHCI_INT_STATUS so read-only INT_ERROR (bit 15) deasserts. */
    EmmcWrite16(ext, SDHCI_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0u);
    if (err != 0u) {
        EmmcWrite16(ext, SDHCI_ERR_INT_STATUS, err);
    }
    if (sts != 0u) {
        EmmcWrite16(ext, SDHCI_INT_STATUS, sts);
    }

    if (ext->ActiveSrb != NULL && ext->IoState == EMMC_IO_WAIT_DMA_IRQ) {
        StorPortNotification(RequestTimerCall, ext, EmmcMasterTimerCallback, 0u);
        if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
            EmmcLogHexTag(ext, "RKEMMC: DMAERR", EmmcRead32(ext, SDHCI_ADMA_ERROR), (((ULONG)err) << 16) | (ULONG)sts);
            EmmcIoFailChunk(ext);
            return TRUE;
        }
        if ((sts & SDHCI_INT_XFER_COMPLETE) != 0u) {
            ext->IoWaitTicks = 0u;
            if (ext->IoIsRead) {
                EmmcCacheMaintRange(ext->IoBufPtr, ext->IoNeedBytes);
                if (!ext->LoggedLba1 && ext->IoLba <= 1ULL && ext->IoLba + ext->IoChunkSectors > 1ULL && ext->IoBufPtr) {
                    ULONG off = (ULONG)(1ULL - ext->IoLba) * RK3562_EMMC_SECTOR_SIZE;
                    ULONG w0 = 0u, w1 = 0u;
                    StorPortCopyMemory(&w0, ext->IoBufPtr + off, 4u);
                    StorPortCopyMemory(&w1, ext->IoBufPtr + off + 4u, 4u);
                    ext->LoggedLba1 = TRUE;
                    EmmcLogHexTag(ext, "RKEMMC: LBA1", w0, w1);
                }
                ext->IoLba              += ext->IoChunkSectors;
                ext->IoRemainingSectors -= ext->IoChunkSectors;
                EmmcCompleteActiveIo(ext, TRUE, 0u);
                return TRUE;
            }
            ext->IoState = EMMC_IO_WAIT_CARD_READY;
            EmmcIoStep(ext);
            return TRUE;
        }
        /* Spurious non-completion normal IRQ while DMA still active: re-arm signal + watchdog. */
        StorPortNotification(RequestTimerCall, ext, EmmcMasterTimerCallback, 500000u);
        EmmcWrite16(ext, SDHCI_INT_SIGNAL_ENABLE, SDHCI_INT_XFER_COMPLETE);
        EmmcWrite16(ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0xFFFFu);
    }
    return TRUE;
}

static BOOLEAN NTAPI Rk3562EmmcResetBus(_In_ PVOID DeviceExtension, _In_ ULONG PathId)
{
    PRK3562_EMMC_EXT ext = (PRK3562_EMMC_EXT)DeviceExtension;
    UNREFERENCED_PARAMETER(PathId);
    if (!ext || !ext->SdhciBase) {
        return FALSE;
    }
    EmmcAbortAllAsync(ext, SRB_STATUS_BUS_RESET);
    EmmcStartAsyncInit(ext, NULL);
    return TRUE;
}

static SCSI_ADAPTER_CONTROL_STATUS NTAPI Rk3562EmmcAdapterControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters)
{
    PRK3562_EMMC_EXT ext = (PRK3562_EMMC_EXT)DeviceExtension;

    switch (ControlType) {
        case ScsiQuerySupportedControlTypes:
        {
            PSCSI_SUPPORTED_CONTROL_TYPE_LIST list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
            if (list && list->MaxControlType > ScsiRestartAdapter) {
                list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
                list->SupportedTypeList[ScsiStopAdapter]                = TRUE;
                list->SupportedTypeList[ScsiRestartAdapter]             = TRUE;
            }
            return ScsiAdapterControlSuccess;
        }

        case ScsiStopAdapter:
            if (ext) {
                /* All MMIO windows (SdhciBase, CruPageBase, RamoopsBase) are Storport-managed
                 * via AccessRanges[0..2]; zero MmUnmapIoSpace calls and zero DIRQL spins. */
                EmmcAbortAllAsync(ext, SRB_STATUS_BUS_RESET);
                if (ext->SdhciBase) {
                    EmmcWrite16(ext, SDHCI_INT_SIGNAL_ENABLE, 0u);
                    EmmcWrite16(ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0u);
                    EmmcWrite16(ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
                    EmmcWrite16(ext, SDHCI_INT_STATUS, 0xFFFFu);
                }
                ext->CardReady = FALSE;
            }
            return ScsiAdapterControlSuccess;

        case ScsiRestartAdapter:
            if (ext && ext->SdhciBase) {
                EmmcAbortAllAsync(ext, SRB_STATUS_BUS_RESET);
                EmmcStartAsyncInit(ext, NULL);
            }
            return ScsiAdapterControlSuccess;

        default:
            return ScsiAdapterControlUnsuccessful;
    }
}

ULONG DriverEntry(
    _In_ PVOID DriverObject,
    _In_ PVOID RegistryPath)
{
    HW_INITIALIZATION_DATA init;

    EmmcZeroMemory(&init, sizeof(init));
    init.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    init.AdapterInterfaceType     = ACPIBus;
    init.HwFindAdapter            = Rk3562EmmcFindAdapter;
    init.HwInitialize             = Rk3562EmmcInitialize;
    init.HwStartIo                = Rk3562EmmcStartIo;
    init.HwInterrupt              = Rk3562EmmcInterrupt;
    init.HwResetBus               = Rk3562EmmcResetBus;
    init.HwAdapterControl         = Rk3562EmmcAdapterControl;
    init.DeviceExtensionSize      = sizeof(RK3562_EMMC_EXT);
    init.SrbExtensionSize         = 0u;
    init.NumberOfAccessRanges     = 3u;
    init.MapBuffers               = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    init.NeedPhysicalAddresses    = TRUE;
    init.TaggedQueuing            = FALSE;
    init.MultipleRequestPerLu     = FALSE;
    init.AutoRequestSense         = TRUE;
    init.FeatureSupport           = STOR_FEATURE_SET_ADAPTER_INTERFACE_TYPE;
    init.SrbTypeFlags             = SRB_TYPE_FLAG_STORAGE_REQUEST_BLOCK | SRB_TYPE_FLAG_SCSI_REQUEST_BLOCK;
    init.AddressTypeFlags         = ADDRESS_TYPE_FLAG_BTL8;

    return StorPortInitialize(DriverObject, RegistryPath, &init, NULL);
}
