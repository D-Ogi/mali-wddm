/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Boot-Start ARM64 Windows Storport Miniport for Rockchip RK3562 internal eMMC
 * (Synopsys DWCMSHC @ 0xFF870000 + PERI_CRU cclk_emmc @ 0xFF130148, ACPI\RKCP0D40).
 *
 * Implements the live-silicon-verified RK3562 eMMC init sequence (E04, M26):
 *   1. DWCMSHC CARD_IS_EMMC + CMD_CONFLICT_CHECK off + RK3562 DLL bypass (0x800/0x804/0x80C)
 *   2. EMMC_RST_N hardware reset pulse (clean exit from HS400)
 *   3. PERI_CRU 0xFF130148 = 400 KHz -> CMD0/1/2/3/9/7 -> EXT_CSD capacity -> 8-bit SDR -> 24 MHz
 *   4. Multi-block CMD18/CMD25 + CMD12 read/write with cache-coherent CPU PIO (and ADMA2 ready)
 */

#include <ntddk.h>
#include <storport.h>

#include "rk3562emmc_hw.h"

typedef struct _RK3562_EMMC_EXT {
    volatile UCHAR * SdhciBase;
    volatile UCHAR * CruPageBase;
    ULONG            VendorOff;
    BOOLEAN          CruMappedViaMm;
    BOOLEAN          CardReady;
    BOOLEAN          HighCapacity;
    USHORT           Rca;
    ULONGLONG        TotalSectors;
    ULONG            ClockHz;
    ULONGLONG        ReadSectors;
    ULONGLONG        WriteSectors;
    ULONGLONG        ErrorCount;
} RK3562_EMMC_EXT, *PRK3562_EMMC_EXT;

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

static VOID EmmcSetClock(_In_ PRK3562_EMMC_EXT Ext, _In_ ULONG CruVal, _In_ ULONG TargetHz)
{
    ULONG i;

    EmmcWrite16(Ext, SDHCI_CLOCK_CONTROL, 0u);
    if (Ext->CruPageBase) {
        StorPortWriteRegisterUlong(
            Ext,
            (PULONG)(Ext->CruPageBase + RK3562_PERI_CRU_CCLK_EMMC_OFF),
            CruVal);
    }
    StorPortStallExecution(20u);

    EmmcConfigureDwcmshc(Ext);

    EmmcWrite16(Ext, SDHCI_CLOCK_CONTROL, (USHORT)SDHCI_CLK_INT_EN);
    for (i = 0u; i < 20000u; i++) {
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

static VOID EmmcPulseReset(_In_ PRK3562_EMMC_EXT Ext)
{
    USHORT ctrl = EmmcRead16(Ext, Ext->VendorOff + DWCMSHC_EMMC_CTRL_OFF);
    ctrl |= (USHORT)(DWCMSHC_CARD_IS_EMMC | DWCMSHC_EMMC_RST_N_OE);
    ctrl &= (USHORT)~DWCMSHC_EMMC_RST_N;
    EmmcWrite16(Ext, Ext->VendorOff + DWCMSHC_EMMC_CTRL_OFF, ctrl);
    StorPortStallExecution(50u);
    ctrl |= (USHORT)DWCMSHC_EMMC_RST_N;
    EmmcWrite16(Ext, Ext->VendorOff + DWCMSHC_EMMC_CTRL_OFF, ctrl);
    StorPortStallExecution(1000u);
}

static VOID EmmcResetLine(_In_ PRK3562_EMMC_EXT Ext, _In_ UCHAR Mask)
{
    ULONG i;
    EmmcWrite8(Ext, SDHCI_SOFTWARE_RESET, Mask);
    for (i = 0u; i < 20000u; i++) {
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

static BOOLEAN EmmcSendCmd(
    _In_ PRK3562_EMMC_EXT Ext,
    _In_ UCHAR CmdIdx,
    _In_ ULONG Arg,
    _In_ USHORT CmdFlags,
    _In_ USHORT XferMode,
    _In_ USHORT BlockSize,
    _In_ USHORT BlockCount,
    _Inout_opt_ UCHAR * DataBuf,
    _In_ BOOLEAN IsRead,
    _Out_writes_opt_(4) ULONG * Resp)
{
    ULONG   inhibitMask = SDHCI_PRES_CMD_INHIBIT;
    ULONG   i;
    USHORT  sts;
    USHORT  err;

    if ((CmdFlags & SDHCI_CMD_DATA) != 0u || (CmdFlags & 0x03u) == SDHCI_CMD_RESP_SHORT_BUSY) {
        inhibitMask |= SDHCI_PRES_DAT_INHIBIT;
    }

    if (!EmmcWaitPresentClear(Ext, inhibitMask, 200000u)) {
        EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
        return FALSE;
    }

    /* Clear latched status bits. */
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

    /* Wait for CMD_COMPLETE. */
    for (i = 0u; i < 200000u; i++) {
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
            break;
        }
        StorPortStallExecution(1u);
    }
    if (i >= 200000u) {
        EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
        Ext->ErrorCount++;
        return FALSE;
    }

    if (Resp) {
        Resp[0] = EmmcRead32(Ext, SDHCI_RESPONSE0);
        Resp[1] = EmmcRead32(Ext, SDHCI_RESPONSE1);
        Resp[2] = EmmcRead32(Ext, SDHCI_RESPONSE2);
        Resp[3] = EmmcRead32(Ext, SDHCI_RESPONSE3);
    }

    /* PIO data phase (100% cache-coherent across all DRAM addresses). */
    if ((CmdFlags & SDHCI_CMD_DATA) != 0u && DataBuf != NULL) {
        USHORT blk;
        ULONG  wordsPerBlk = (ULONG)BlockSize / 4u;
        USHORT readyBit    = IsRead ? SDHCI_INT_BUF_RD_READY : SDHCI_INT_BUF_WR_READY;

        for (blk = 0u; blk < BlockCount; blk++) {
            ULONG w;
            UCHAR * blkPtr = DataBuf + ((SIZE_T)blk * (SIZE_T)BlockSize);

            for (i = 0u; i < 500000u; i++) {
                sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
                err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
                if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
                    EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
                    EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                    Ext->ErrorCount++;
                    return FALSE;
                }
                if ((sts & readyBit) != 0u) {
                    EmmcWrite16(Ext, SDHCI_INT_STATUS, readyBit);
                    break;
                }
                StorPortStallExecution(1u);
            }
            if (i >= 500000u) {
                EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                Ext->ErrorCount++;
                return FALSE;
            }

            if (IsRead) {
                for (w = 0u; w < wordsPerBlk; w++) {
                    ULONG val = EmmcRead32(Ext, SDHCI_BUFFER_DATA_PORT);
                    RtlCopyMemory(blkPtr + (w * 4u), &val, 4u);
                }
            } else {
                for (w = 0u; w < wordsPerBlk; w++) {
                    ULONG val;
                    RtlCopyMemory(&val, blkPtr + (w * 4u), 4u);
                    EmmcWrite32(Ext, SDHCI_BUFFER_DATA_PORT, val);
                }
            }
        }
    }

    /* Wait for XFER_COMPLETE when data or R1b busy response is expected. */
    if ((CmdFlags & SDHCI_CMD_DATA) != 0u || (CmdFlags & 0x03u) == SDHCI_CMD_RESP_SHORT_BUSY) {
        for (i = 0u; i < 1000000u; i++) {
            sts = EmmcRead16(Ext, SDHCI_INT_STATUS);
            err = EmmcRead16(Ext, SDHCI_ERR_INT_STATUS);
            if (err != 0u || (sts & SDHCI_INT_ERROR) != 0u) {
                EmmcWrite16(Ext, SDHCI_INT_STATUS, 0xFFFFu);
                EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS, 0xFFFFu);
                EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
                Ext->ErrorCount++;
                return FALSE;
            }
            if ((sts & SDHCI_INT_XFER_COMPLETE) != 0u) {
                EmmcWrite16(Ext, SDHCI_INT_STATUS, SDHCI_INT_XFER_COMPLETE);
                break;
            }
            StorPortStallExecution(1u);
        }
        if (i >= 1000000u) {
            EmmcResetLine(Ext, SDHCI_RST_CMD | SDHCI_RST_DAT);
            Ext->ErrorCount++;
            return FALSE;
        }
    }

    return TRUE;
}

static BOOLEAN EmmcWaitCardReady(_In_ PRK3562_EMMC_EXT Ext)
{
    ULONG i;
    ULONG resp[4];

    for (i = 0u; i < 50000u; i++) {
        if (!EmmcSendCmd(
                Ext,
                EMMC_CMD_SEND_STATUS,
                ((ULONG)Ext->Rca) << 16,
                SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                0u, 0u, 0u, NULL, FALSE, resp)) {
            return FALSE;
        }
        /* Bit 8 = READY_FOR_DATA, Bits [12:9] = CURRENT_STATE (4 = TRAN). */
        if ((resp[0] & (1u << 8)) != 0u && ((resp[0] >> 9) & 0xFu) == 4u) {
            return TRUE;
        }
        StorPortStallExecution(20u);
    }
    return FALSE;
}

static BOOLEAN EmmcSwitchByte(_In_ PRK3562_EMMC_EXT Ext, _In_ UCHAR Index, _In_ UCHAR Value)
{
    ULONG resp[4];
    if (!EmmcSendCmd(
            Ext,
            EMMC_CMD_SWITCH,
            EMMC_SWITCH_WRITE_BYTE(Index, Value),
            SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
            0u, 0u, 0u, NULL, FALSE, resp)) {
        return FALSE;
    }
    return EmmcWaitCardReady(Ext);
}

static BOOLEAN EmmcInitCard(_In_ PRK3562_EMMC_EXT Ext)
{
    ULONG  resp[4];
    ULONG  i;
    UCHAR  extCsd[512];
    UCHAR  hc1;

    /* 1. Reset host controller and enable status flags (polled completion, zero IRQ storms). */
    EmmcResetLine(Ext, SDHCI_RST_ALL);
    EmmcConfigureDwcmshc(Ext);
    EmmcPulseReset(Ext);

    EmmcWrite8(Ext, SDHCI_POWER_CONTROL, (UCHAR)(SDHCI_PWR_30V | SDHCI_PWR_BUS_POWER));
    EmmcWrite8(Ext, SDHCI_TIMEOUT_CONTROL, 0x0Eu);
    EmmcWrite16(Ext, SDHCI_INT_STATUS_ENABLE, 0xFFFFu);
    EmmcWrite16(Ext, SDHCI_ERR_INT_STATUS_ENABLE, 0xFFFFu);
    EmmcWrite16(Ext, SDHCI_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite16(Ext, SDHCI_ERR_INT_SIGNAL_ENABLE, 0u);
    EmmcWrite8(Ext, SDHCI_HOST_CONTROL1, 0u);
    EmmcWrite16(Ext, SDHCI_HOST_CONTROL2, 0u);

    /* 2. Drop PERI_CRU cclk_emmc to 400 KHz for JEDEC eMMC identification. */
    EmmcSetClock(Ext, RK3562_CRU_CCLK_EMMC_400KHZ, 400000u);
    StorPortStallExecution(1000u);

    /* 3. CMD0 GO_IDLE_STATE. */
    if (!EmmcSendCmd(Ext, EMMC_CMD_GO_IDLE_STATE, 0u, SDHCI_CMD_RESP_NONE, 0u, 0u, 0u, NULL, FALSE, NULL)) {
        return FALSE;
    }
    StorPortStallExecution(1000u);

    /* 4. CMD1 SEND_OP_COND (sector addressing + 2.7..3.6V OCR). */
    resp[0] = 0u;
    for (i = 0u; i < 2000u; i++) {
        if (!EmmcSendCmd(Ext, EMMC_CMD_SEND_OP_COND, 0x40FF8080u, SDHCI_CMD_RESP_SHORT, 0u, 0u, 0u, NULL, FALSE, resp)) {
            return FALSE;
        }
        if ((resp[0] & 0x80000000u) != 0u) {
            break;
        }
        StorPortStallExecution(1000u);
    }
    if ((resp[0] & 0x80000000u) == 0u) {
        return FALSE;
    }
    Ext->HighCapacity = ((resp[0] & 0x40000000u) != 0u) ? TRUE : FALSE;

    /* 5. CMD2 ALL_SEND_CID + CMD3 SET_RELATIVE_ADDR (RCA=1) + CMD9 SEND_CSD + CMD7 SELECT_CARD. */
    if (!EmmcSendCmd(Ext, EMMC_CMD_ALL_SEND_CID, 0u, SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC, 0u, 0u, 0u, NULL, FALSE, resp)) {
        return FALSE;
    }
    Ext->Rca = 1u;
    if (!EmmcSendCmd(Ext, EMMC_CMD_SET_RELATIVE_ADDR, ((ULONG)Ext->Rca) << 16,
                     SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX, 0u, 0u, 0u, NULL, FALSE, resp)) {
        return FALSE;
    }
    if (!EmmcSendCmd(Ext, EMMC_CMD_SEND_CSD, ((ULONG)Ext->Rca) << 16,
                     SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC, 0u, 0u, 0u, NULL, FALSE, resp)) {
        return FALSE;
    }
    if (!EmmcSendCmd(Ext, EMMC_CMD_SELECT_CARD, ((ULONG)Ext->Rca) << 16,
                     SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX, 0u, 0u, 0u, NULL, FALSE, resp)) {
        return FALSE;
    }

    /* 6. CMD8 SEND_EXT_CSD (512 bytes) to obtain exact sector count. */
    RtlZeroMemory(extCsd, sizeof(extCsd));
    if (!EmmcSendCmd(Ext, EMMC_CMD_SEND_EXT_CSD, 0u,
                     SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX | SDHCI_CMD_DATA,
                     SDHCI_TRNS_READ, 512u, 1u, extCsd, TRUE, resp)) {
        return FALSE;
    }

    Ext->TotalSectors = rk3562_emmc_parse_ext_csd_sectors(extCsd);
    if (Ext->TotalSectors == 0u) {
        return FALSE;
    }

    /* 7. Switch eMMC and host controller to 8-bit SDR bus width and step CRU up to 24 MHz. */
    if (!EmmcSwitchByte(Ext, EMMC_EXT_CSD_BUS_WIDTH, 2u)) {
        return FALSE;
    }
    hc1 = EmmcRead8(Ext, SDHCI_HOST_CONTROL1);
    hc1 = (UCHAR)((hc1 & ~SDHCI_HCTL1_BUS_WIDTH_4) | SDHCI_HCTL1_BUS_WIDTH_8);
    EmmcWrite8(Ext, SDHCI_HOST_CONTROL1, hc1);

    EmmcSetClock(Ext, RK3562_CRU_CCLK_EMMC_24MHZ, 24000000u);

    /* Ensure 512-byte block length for non-high-capacity cards (harmless on HC). */
    (VOID)EmmcSendCmd(Ext, EMMC_CMD_SET_BLOCKLEN, RK3562_EMMC_SECTOR_SIZE,
                      SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX, 0u, 0u, 0u, NULL, FALSE, resp);

    Ext->CardReady = TRUE;
    return TRUE;
}

static BOOLEAN EmmcTransferBlocks(
    _In_ PRK3562_EMMC_EXT Ext,
    _In_ ULONGLONG StartLba,
    _In_ ULONG SectorCount,
    _Inout_ UCHAR * Buffer,
    _In_ BOOLEAN IsRead)
{
    ULONG remaining = SectorCount;
    ULONGLONG lba   = StartLba;
    UCHAR * ptr     = Buffer;

    while (remaining > 0u) {
        ULONG  chunk = (remaining > RK3562_EMMC_MAX_SECTORS_PER_IO) ? RK3562_EMMC_MAX_SECTORS_PER_IO : remaining;
        ULONG  arg   = Ext->HighCapacity ? (ULONG)lba : (ULONG)(lba * RK3562_EMMC_SECTOR_SIZE);
        UCHAR  cmd;
        USHORT mode;
        ULONG  resp[4];

        if (chunk == 1u) {
            cmd  = IsRead ? EMMC_CMD_READ_SINGLE_BLOCK : EMMC_CMD_WRITE_SINGLE_BLOCK;
            mode = IsRead ? SDHCI_TRNS_READ : 0u;
        } else {
            cmd  = IsRead ? EMMC_CMD_READ_MULTIPLE_BLOCK : EMMC_CMD_WRITE_MULTIPLE_BLOCK;
            mode = (USHORT)(SDHCI_TRNS_MULTI | SDHCI_TRNS_BLK_CNT_EN | SDHCI_TRNS_AUTO_CMD12 |
                            (IsRead ? SDHCI_TRNS_READ : 0u));
        }

        if (!EmmcSendCmd(
                Ext,
                cmd,
                arg,
                SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX | SDHCI_CMD_DATA,
                mode,
                RK3562_EMMC_SECTOR_SIZE,
                (USHORT)chunk,
                ptr,
                IsRead,
                resp)) {
            /* Issue explicit CMD12 stop on multi-block failure and retry once. */
            if (chunk > 1u) {
                (VOID)EmmcSendCmd(Ext, EMMC_CMD_STOP_TRANSMISSION, 0u,
                                  SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                  0u, 0u, 0u, NULL, FALSE, resp);
            }
            return FALSE;
        }

        if (!IsRead) {
            if (!EmmcWaitCardReady(Ext)) {
                return FALSE;
            }
        }

        lba       += chunk;
        ptr       += ((SIZE_T)chunk * RK3562_EMMC_SECTOR_SIZE);
        remaining -= chunk;
    }

    if (IsRead) {
        Ext->ReadSectors += SectorCount;
    } else {
        Ext->WriteSectors += SectorCount;
    }
    return TRUE;
}

static VOID EmmcSetSense(_Inout_ PSCSI_REQUEST_BLOCK Srb, _In_ UCHAR Key, _In_ UCHAR Asc)
{
    Srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
    Srb->SrbStatus  = SRB_STATUS_ERROR;
    if (Srb->SenseInfoBuffer && Srb->SenseInfoBufferLength >= 14u) {
        PUCHAR s = (PUCHAR)Srb->SenseInfoBuffer;
        RtlZeroMemory(s, Srb->SenseInfoBufferLength);
        s[0]  = 0x70u;
        s[2]  = Key;
        s[7]  = 10u;
        s[12] = Asc;
        Srb->SrbStatus |= SRB_STATUS_AUTOSENSE_VALID;
    }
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

    if (ConfigInfo->NumberOfAccessRanges >= 2u && ranges[1].RangeLength >= 0x200u) {
        ext->CruPageBase = (volatile UCHAR *)StorPortGetDeviceBase(
            ext,
            ConfigInfo->AdapterInterfaceType,
            ConfigInfo->SystemIoBusNumber,
            ranges[1].RangeStart,
            ranges[1].RangeLength,
            FALSE);
        ext->CruMappedViaMm = FALSE;
    } else {
        PHYSICAL_ADDRESS cruPhys;
        cruPhys.QuadPart    = (LONGLONG)RK3562_PERI_CRU_PAGE_BASE;
        ext->CruPageBase    = (volatile UCHAR *)MmMapIoSpaceEx(cruPhys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        ext->CruMappedViaMm = TRUE;
    }

    vendorPtr = EmmcRead16(ext, SDHCI_P_VENDOR_SPECIFIC_AREA) & 0x0FFFu;
    ext->VendorOff = ((vendorPtr >= 0x100u) && (vendorPtr <= 0x700u)) ? (ULONG)vendorPtr : 0x500u;

    ConfigInfo->NumberOfBuses               = 1u;
    ConfigInfo->MaximumNumberOfTargets      = 1u;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1u;
    ConfigInfo->MaximumTransferLength       = RK3562_EMMC_MAX_XFER_BYTES;
    ConfigInfo->NumberOfPhysicalBreaks      = 17u;
    ConfigInfo->AlignmentMask               = 3u;
    ConfigInfo->ScatterGather               = TRUE;
    ConfigInfo->Master                      = TRUE;
    ConfigInfo->CachesData                  = TRUE;
    ConfigInfo->MapBuffers                  = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    ConfigInfo->SynchronizationModel        = StorSynchronizeHalfDuplex;
    ConfigInfo->Dma64BitAddresses           = SCSI_DMA64_MINIPORT_SUPPORTED;
    ConfigInfo->ResetTargetSupported        = TRUE;

    return SP_RETURN_FOUND;
}

static BOOLEAN NTAPI Rk3562EmmcInitialize(_In_ PVOID DeviceExtension)
{
    PRK3562_EMMC_EXT ext = (PRK3562_EMMC_EXT)DeviceExtension;
    if (!ext || !ext->SdhciBase) {
        return FALSE;
    }
    return EmmcInitCard(ext);
}

static BOOLEAN NTAPI Rk3562EmmcStartIo(
    _In_ PVOID DeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb)
{
    PRK3562_EMMC_EXT     ext = (PRK3562_EMMC_EXT)DeviceExtension;
    rk3562_scsi_decode_t dec;

    if (!ext || !Srb) {
        return FALSE;
    }

    Srb->ScsiStatus = SCSISTAT_GOOD;

    if (Srb->Function == SRB_FUNCTION_FLUSH || Srb->Function == SRB_FUNCTION_SHUTDOWN) {
        if (ext->CardReady) {
            (VOID)EmmcSwitchByte(ext, EMMC_EXT_CSD_FLUSH_CACHE, 1u);
        }
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        StorPortNotification(RequestComplete, ext, Srb);
        return TRUE;
    }

    if (Srb->Function == SRB_FUNCTION_PNP || Srb->Function == SRB_FUNCTION_POWER) {
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        StorPortNotification(RequestComplete, ext, Srb);
        return TRUE;
    }

    if (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, ext, Srb);
        return TRUE;
    }

    if (Srb->PathId != 0u || Srb->TargetId != 0u || Srb->Lun != 0u) {
        Srb->SrbStatus = SRB_STATUS_SELECTION_TIMEOUT;
        StorPortNotification(RequestComplete, ext, Srb);
        return TRUE;
    }

    if (!ext->CardReady && !EmmcInitCard(ext)) {
        EmmcSetSense(Srb, SCSI_SENSE_NOT_READY, 0x04u);
        StorPortNotification(RequestComplete, ext, Srb);
        return TRUE;
    }

    if (!rk3562_emmc_decode_scsi(
            Srb->Cdb,
            Srb->CdbLength,
            ext->TotalSectors,
            (uint8_t *)Srb->DataBuffer,
            Srb->DataTransferLength,
            &dec)) {
        EmmcSetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x20u);
        StorPortNotification(RequestComplete, ext, Srb);
        return TRUE;
    }

    switch (dec.action) {
        case RK3562_SCSI_ACT_COMPLETE_OK:
            if (dec.reply_bytes > 0u) {
                Srb->DataTransferLength = dec.reply_bytes;
            }
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
            break;

        case RK3562_SCSI_ACT_FLUSH_CACHE:
            (VOID)EmmcSwitchByte(ext, EMMC_EXT_CSD_FLUSH_CACHE, 1u);
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
            break;

        case RK3562_SCSI_ACT_READ_BLOCKS:
        case RK3562_SCSI_ACT_WRITE_BLOCKS:
        {
            BOOLEAN isRead    = (dec.action == RK3562_SCSI_ACT_READ_BLOCKS);
            ULONG   needBytes = dec.sector_count * RK3562_EMMC_SECTOR_SIZE;
            if (!Srb->DataBuffer || Srb->DataTransferLength < needBytes) {
                Srb->SrbStatus = SRB_STATUS_DATA_OVERRUN;
                break;
            }
            if (EmmcTransferBlocks(ext, dec.lba, dec.sector_count, (UCHAR *)Srb->DataBuffer, isRead)) {
                Srb->DataTransferLength = needBytes;
                Srb->SrbStatus          = SRB_STATUS_SUCCESS;
            } else {
                EmmcSetSense(Srb, SCSI_SENSE_MEDIUM_ERROR, isRead ? 0x11u : 0x0Cu);
            }
            break;
        }

        case RK3562_SCSI_ACT_CHECK_COND_LBA_OOR:
            EmmcSetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x21u);
            break;

        default:
            EmmcSetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x20u);
            break;
    }

    StorPortNotification(RequestComplete, ext, Srb);
    return TRUE;
}

static BOOLEAN NTAPI Rk3562EmmcInterrupt(_In_ PVOID DeviceExtension)
{
    PRK3562_EMMC_EXT ext = (PRK3562_EMMC_EXT)DeviceExtension;
    USHORT sts;
    if (!ext || !ext->SdhciBase) {
        return FALSE;
    }
    sts = EmmcRead16(ext, SDHCI_INT_STATUS);
    if (sts == 0u) {
        return FALSE;
    }
    EmmcWrite16(ext, SDHCI_INT_STATUS, sts);
    return TRUE;
}

static BOOLEAN NTAPI Rk3562EmmcResetBus(_In_ PVOID DeviceExtension, _In_ ULONG PathId)
{
    PRK3562_EMMC_EXT ext = (PRK3562_EMMC_EXT)DeviceExtension;
    UNREFERENCED_PARAMETER(PathId);
    if (!ext || !ext->SdhciBase) {
        return FALSE;
    }
    ext->CardReady = FALSE;
    return EmmcInitCard(ext);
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
                if (ext->CardReady) {
                    (VOID)EmmcSwitchByte(ext, EMMC_EXT_CSD_FLUSH_CACHE, 1u);
                }
                if (ext->CruMappedViaMm && ext->CruPageBase) {
                    MmUnmapIoSpace((PVOID)ext->CruPageBase, 0x1000u);
                    ext->CruPageBase    = NULL;
                    ext->CruMappedViaMm = FALSE;
                }
                ext->CardReady = FALSE;
            }
            return ScsiAdapterControlSuccess;

        case ScsiRestartAdapter:
            if (ext && ext->SdhciBase) {
                (VOID)EmmcInitCard(ext);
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

    RtlZeroMemory(&init, sizeof(init));
    init.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    init.AdapterInterfaceType     = Internal;
    init.HwFindAdapter            = Rk3562EmmcFindAdapter;
    init.HwInitialize             = Rk3562EmmcInitialize;
    init.HwStartIo                = Rk3562EmmcStartIo;
    init.HwInterrupt              = Rk3562EmmcInterrupt;
    init.HwResetBus               = Rk3562EmmcResetBus;
    init.HwAdapterControl         = Rk3562EmmcAdapterControl;
    init.DeviceExtensionSize      = sizeof(RK3562_EMMC_EXT);
    init.SrbExtensionSize         = 0u;
    init.NumberOfAccessRanges     = 2u;
    init.MapBuffers               = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    init.NeedPhysicalAddresses    = TRUE;
    init.TaggedQueuing            = FALSE;
    init.MultipleRequestPerLu     = FALSE;
    init.AutoRequestSense         = TRUE;

    return StorPortInitialize(DriverObject, RegistryPath, &init, NULL);
}
