/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 KMDF 1.33 Shared SDIO Bus Driver (magisdio.sys) for SeekWave
 * SWT6621S Wi-Fi 6 + Bluetooth 5.x on Rockchip RK3562 DW-MSHC SDIO (0xFF890000,
 * GSIV 89, ACPI\RKCP6621).
 *
 * Owns DW-MSHC MMIO, GSIV 89, RK3562 PERICRU/GPIO1_IOC/GPIO0 power-on, SWT6621S
 * firmware download (IRAM/DRAM/optional NV), CP service ref-counting, and CMD52/CMD53
 * logical-port mux/demux. Enumerates two dynamic child PDOs:
 *   - MAGISDIO\SKW6621_WIFI (ports 1, 4, 6; service 0)
 *   - MAGISDIO\SKW6621_BT   (ports 2, 3, 5; service 1)
 */

#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata"
#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>

#include "magisdio.h"

#define MAGI_SDIO_POOL_TAG       ((ULONG)'DSGM')
#define MAGI_SDIO_TX_RING_SLOTS  16u
#define MAGI_SDIO_CHILD_WIFI     0u
#define MAGI_SDIO_CHILD_BT       1u

/* Dedicated 16 KB ramoops slice (0x0018C000..0x00190000, "KLGW") inside Android console-ramoops-0. */
#define MAGI_SDIO_RAMOOPS_BASE   0x0018C000ULL
#define MAGI_SDIO_RAMOOPS_SIZE   0x00004000u
#define MAGI_SDIO_RAMOOPS_DATA   0x00003FC0u
#define MAGI_SDIO_RAMOOPS_SIG    0x57474C4Bu /* "KLGW" */

typedef struct _MAGI_SDIO_PRAM {
    ULONG Sig;
    ULONG Start;
    ULONG Size;
    UCHAR Data[1];
} MAGI_SDIO_PRAM;

static KSPIN_LOCK g_MagiSdioRamoopsLock = 0;

typedef struct _MAGI_SDIO_CHILD_IDENT {
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER Header;
    ULONG                                       ChildKind;
} MAGI_SDIO_CHILD_IDENT, *PMAGI_SDIO_CHILD_IDENT;

typedef struct _MAGI_SDIO_PORT_SLOT {
    PFN_MAGI_SDIO_RX_CALLBACK Callback;
    PVOID                     ClientCtx;
    PVOID                     OwnerPdoCtx;
    BOOLEAN                   Active;
    BOOLEAN                   Unregistering;
    EX_RUNDOWN_REF            Rundown;
} MAGI_SDIO_PORT_SLOT;

typedef struct _MAGI_SDIO_TX_SLOT {
    UCHAR Port;
    ULONG Length;
    UCHAR Data[MAGI_SDIO_MAX_PACKET_BYTES];
} MAGI_SDIO_TX_SLOT;

typedef struct _MAGI_SDIO_TX_RING {
    ULONG             Head;
    ULONG             Tail;
    ULONG             Count;
    MAGI_SDIO_TX_SLOT Slots[MAGI_SDIO_TX_RING_SLOTS];
} MAGI_SDIO_TX_RING, *PMAGI_SDIO_TX_RING;

typedef struct _MAGI_SDIO_FDO_CTX {
    WDFDEVICE             Device;
    WDFINTERRUPT          Interrupt;
    KMUTEX                BusIoLock;
    KMUTEX                PortRegLock;
    KMUTEX                RxWorkLock;
    KMUTEX                TxWorkLock;
    KSPIN_LOCK            PortLock;
    WDFWORKITEM           RxWorkItem;
    WDFWORKITEM           TxWorkItem;
    WDFTIMER              RxPollTimer;
    volatile LONG         BusActive;
    volatile LONG         InterruptConnected;
    volatile LONG         InterruptEnabled;
    volatile UCHAR *      SdioBase;
    SIZE_T                SdioLen;
    volatile UCHAR *      Gpio0Base;
    SIZE_T                Gpio0Len;
    BOOLEAN               IsRk3562Hw;
    BOOLEAN               HasInterruptResource;
    BOOLEAN               SdioDetected;
    BOOLEAN               FirmwareLoaded;
    BOOLEAN               ChildrenEnumerated;
    USHORT                SdioVid;
    USHORT                SdioPid;
    ULONG                 ClockKhz;
    UCHAR                 BusWidth;
    UCHAR                 MacAddr[6];
    magisdio_svc_state_t  SvcState;
    MAGI_SDIO_PORT_SLOT   Ports[MAGI_SDIO_MAX_PORTS];
    PMAGI_SDIO_TX_RING    TxRing;
    PUCHAR                TxFrameBuf;
    PUCHAR                RxFrameBuf;
    PUCHAR                TxDrainBuf;
} MAGI_SDIO_FDO_CTX, *PMAGI_SDIO_FDO_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_SDIO_FDO_CTX, MagiSdioGetFdoCtx)

typedef struct _MAGI_SDIO_PDO_CTX {
    WDFDEVICE          Pdo;
    PMAGI_SDIO_FDO_CTX Parent;
    ULONG              ChildKind;
    ULONG              AllowedPortMask;
    MAGI_SDIO_SERVICE  AllowedService;
    volatile LONG      InterfaceRefs;
} MAGI_SDIO_PDO_CTX, *PMAGI_SDIO_PDO_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_SDIO_PDO_CTX, MagiSdioGetPdoCtx)

static VOID SdioSleepMs(_In_ ULONG Ms)
{
    LARGE_INTEGER delay;
    if (Ms == 0u || KeGetCurrentIrql() > APC_LEVEL) {
        return;
    }
    delay.QuadPart = -(LONGLONG)Ms * 10000LL;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

static VOID SdioRamoopsLog(_In_opt_ PMAGI_SDIO_FDO_CTX Fdo, _In_z_ const char * Msg)
{
    PHYSICAL_ADDRESS phys;
    volatile MAGI_SDIO_PRAM * buf;
    KIRQL oldIrql;
    SIZE_T i;

    if (!Fdo || !Fdo->IsRk3562Hw || !Msg || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }
    phys.QuadPart = (LONGLONG)MAGI_SDIO_RAMOOPS_BASE;
    buf = (volatile MAGI_SDIO_PRAM *)MmMapIoSpaceEx(
        phys, MAGI_SDIO_RAMOOPS_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (!buf) {
        return;
    }
    KeAcquireSpinLock(&g_MagiSdioRamoopsLock, &oldIrql);
    {
        ULONG sig   = READ_REGISTER_ULONG((volatile ULONG *)&buf->Sig);
        ULONG start = READ_REGISTER_ULONG((volatile ULONG *)&buf->Start);
        ULONG size  = READ_REGISTER_ULONG((volatile ULONG *)&buf->Size);
        if (sig != MAGI_SDIO_RAMOOPS_SIG ||
            start > MAGI_SDIO_RAMOOPS_DATA ||
            size > MAGI_SDIO_RAMOOPS_DATA) {
            WRITE_REGISTER_ULONG((volatile ULONG *)&buf->Sig, MAGI_SDIO_RAMOOPS_SIG);
            start = 0u;
            size  = 0u;
            WRITE_REGISTER_ULONG((volatile ULONG *)&buf->Start, 0u);
            WRITE_REGISTER_ULONG((volatile ULONG *)&buf->Size, 0u);
        }
        for (i = 0u; Msg[i] != '\0'; i++) {
            ULONG pos = start;
            if (pos >= MAGI_SDIO_RAMOOPS_DATA) {
                pos = 0u;
            }
            WRITE_REGISTER_UCHAR((volatile UCHAR *)&buf->Data[pos], (UCHAR)Msg[i]);
            pos++;
            if (pos >= MAGI_SDIO_RAMOOPS_DATA) {
                pos  = 0u;
                size = MAGI_SDIO_RAMOOPS_DATA;
            } else if (size < pos) {
                size = pos;
            }
            start = pos;
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)&buf->Size, size);
        WRITE_REGISTER_ULONG((volatile ULONG *)&buf->Start, start);
    }
    KeReleaseSpinLock(&g_MagiSdioRamoopsLock, oldIrql);
    MmUnmapIoSpace((PVOID)buf, MAGI_SDIO_RAMOOPS_SIZE);
}

static VOID SdioLogHex32(_In_opt_ PMAGI_SDIO_FDO_CTX Fdo, _In_z_ const char * Prefix, _In_ ULONG Val)
{
    static const char hex[] = "0123456789ABCDEF";
    char buf[64];
    ULONG n = 0u;
    ULONG i;

    if (!Prefix) {
        return;
    }
    while (Prefix[n] != '\0' && n < (sizeof(buf) - 12u)) {
        buf[n] = Prefix[n];
        n++;
    }
    buf[n++] = '0';
    buf[n++] = 'x';
    for (i = 0u; i < 8u; i++) {
        buf[n++] = hex[(Val >> (28u - i * 4u)) & 0xFu];
    }
    buf[n++] = '\n';
    buf[n]   = '\0';
    SdioRamoopsLog(Fdo, buf);
}

static VOID SdioSetGpio0(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_ ULONG Pin, _In_ BOOLEAN High)
{
    ULONG bit  = 1u << (Pin & 15u);
    ULONG mask = bit << 16;
    ULONG ddrOff = (Pin >= 16u) ? RK_GPIO_DDR_H : RK_GPIO_DDR_L;
    ULONG drOff  = (Pin >= 16u) ? RK_GPIO_DR_H  : RK_GPIO_DR_L;
    if (!Fdo->Gpio0Base) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0Base + ddrOff), mask | bit);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0Base + drOff), mask | (High ? bit : 0u));
}

static BOOLEAN DwMmcUpdateClockLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    ULONG i;
    if (!Fdo->SdioBase) {
        return FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMDARG), 0u);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD),
        DWMMC_CMD_START | DWMMC_CMD_UPD_CLK | DWMMC_CMD_WAIT_PRV);
    for (i = 0u; i < 50u; i++) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD)) & DWMMC_CMD_START) == 0u) {
            return TRUE;
        }
        KeStallExecutionProcessor(1u);
    }
    for (i = 0u; i < 50u; i++) {
        SdioSleepMs(1u);
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD)) & DWMMC_CMD_START) == 0u) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN DwMmcSendCmdLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ ULONG CmdReg,
    _In_ ULONG Arg,
    _Out_opt_ ULONG * Resp0)
{
    ULONG i;
    if (!Fdo->SdioBase) {
        return FALSE;
    }
    /* Preserve SDIO card interrupt status bit (BIT16) while clearing command status bits. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMDARG), Arg);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD), CmdReg | DWMMC_CMD_START | DWMMC_CMD_USE_HOLD);

    for (i = 0u; i < 25u; i++) {
        ULONG st = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
        if ((st & DWMMC_INT_CD) != 0u) {
            if (Resp0) {
                *Resp0 = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
            }
            return ((st & DWMMC_INT_ERR_MASK) == 0u) ? TRUE : FALSE;
        }
        KeStallExecutionProcessor(2u);
    }
    for (i = 0u; i < 100u; i++) {
        ULONG st;
        SdioSleepMs(1u);
        st = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
        if ((st & DWMMC_INT_CD) != 0u) {
            if (Resp0) {
                *Resp0 = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
            }
            return ((st & DWMMC_INT_ERR_MASK) == 0u) ? TRUE : FALSE;
        }
    }
    return FALSE;
}

static BOOLEAN SdioCmd52Locked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ BOOLEAN Write,
    _In_ UCHAR Fn,
    _In_ ULONG Addr,
    _In_ UCHAR Val,
    _Out_opt_ UCHAR * OutVal)
{
    ULONG arg  = magisdio_cmd52_arg(Write ? true : false, Fn, false, Addr, Val);
    ULONG resp = 0u;
    if (!DwMmcSendCmdLocked(Fdo, 52u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC, arg, &resp)) {
        return FALSE;
    }
    /* Reject bus fault or SDIO R5 error flags (COM_CRC/ILLEGAL_CMD/ERROR/FUNCTION_NUMBER/OUT_OF_RANGE). */
    if (resp == 0xFFFFFFFFu || (resp & 0xCB00u) != 0u) {
        return FALSE;
    }
    if (OutVal) {
        *OutVal = (UCHAR)(resp & 0xFFu);
    }
    return TRUE;
}

static BOOLEAN DwMmcResetFifoLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    ULONG guard;
    ULONG ctrl;

    if (Fdo->Interrupt && InterlockedCompareExchange(&Fdo->InterruptConnected, 1, 1) != 0) {
        WdfInterruptAcquireLock(Fdo->Interrupt);
        ctrl = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL));
        if (ctrl != 0xFFFFFFFFu) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL), ctrl | 0x02u);
        }
        WdfInterruptReleaseLock(Fdo->Interrupt);
        if (ctrl == 0xFFFFFFFFu) {
            return FALSE;
        }
    } else {
        ctrl = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL));
        if (ctrl == 0xFFFFFFFFu) {
            return FALSE;
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL), ctrl | 0x02u);
    }
    for (guard = 0u; guard < 50u; guard++) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL)) & 0x02u) == 0u) {
            return TRUE;
        }
        KeStallExecutionProcessor(1u);
    }
    for (guard = 0u; guard < 10u; guard++) {
        SdioSleepMs(1u);
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL)) & 0x02u) == 0u) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN SdioCmd53WriteLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ UCHAR Fn,
    _In_ ULONG RegAddr,
    _In_reads_bytes_(TotalBytes) const UCHAR * Buf,
    _In_ ULONG TotalBytes,
    _In_ BOOLEAN BlockMode)
{
    ULONG  totalWords;
    ULONG  arg;
    ULONG  w = 0u;
    ULONG  guard;
    USHORT count;

    if (!Fdo->SdioBase || !Buf || TotalBytes == 0u || (TotalBytes & 3u) != 0u) {
        return FALSE;
    }
    if (BlockMode) {
        if ((TotalBytes % MAGI_SDIO_BLOCK_BYTES) != 0u || TotalBytes > (64u * MAGI_SDIO_BLOCK_BYTES)) {
            return FALSE;
        }
        count = (USHORT)(TotalBytes / MAGI_SDIO_BLOCK_BYTES);
    } else {
        if (TotalBytes > MAGI_SDIO_BLOCK_BYTES) {
            return FALSE;
        }
        count = (USHORT)(TotalBytes & 0x1FFu);
    }

    if (!DwMmcResetFifoLocked(Fdo)) {
        return FALSE;
    }

    totalWords = TotalBytes / 4u;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_BLKSIZ), BlockMode ? MAGI_SDIO_BLOCK_BYTES : TotalBytes);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_BYTCNT), TotalBytes);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);

    arg = magisdio_cmd53_arg(true, Fn, BlockMode ? true : false, false, RegAddr, count);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMDARG), arg);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD),
        53u | DWMMC_CMD_START | DWMMC_CMD_USE_HOLD | DWMMC_CMD_RESP_EXP |
        DWMMC_CMD_CHK_CRC | DWMMC_CMD_DATA_EXP | DWMMC_CMD_WRITE);

    guard = 0u;
    {
        BOOLEAN cdChecked = FALSE;
        while (w < totalWords && guard < 200u) {
            ULONG st = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS));
            if (st == 0xFFFFFFFFu) {
                return FALSE;
            }
            if (!cdChecked) {
                ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                if (ints == 0xFFFFFFFFu || (ints & DWMMC_INT_ERR_MASK) != 0u) {
                    if (ints != 0xFFFFFFFFu) {
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ints & ~DWMMC_INT_SDIO);
                    }
                    return FALSE;
                }
                if ((ints & DWMMC_INT_CD) != 0u) {
                    ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                    cdChecked = TRUE;
                    if (resp == 0xFFFFFFFFu || (resp & 0xCB00u) != 0u) {
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
                        return FALSE;
                    }
                }
            }
            if ((st & (1u << 3)) == 0u) { /* FIFO not full */
                ULONG val;
                RtlCopyMemory(&val, Buf + (w * 4u), sizeof(val));
                WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_DATA), val);
                w++;
                guard = 0u;
            } else {
                ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                if (ints == 0xFFFFFFFFu || (ints & DWMMC_INT_ERR_MASK) != 0u) {
                    if (ints != 0xFFFFFFFFu) {
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ints & ~DWMMC_INT_SDIO);
                    }
                    return FALSE;
                }
                guard++;
                if (guard <= 40u) {
                    KeStallExecutionProcessor(1u);
                } else {
                    SdioSleepMs(1u);
                }
            }
        }
    }
    if (w < totalWords) {
        return FALSE;
    }

    for (guard = 0u; guard < 25u; guard++) {
        ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
        if (ints == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ints & ~DWMMC_INT_SDIO);
            return FALSE;
        }
        if ((ints & DWMMC_INT_DTO) != 0u) {
            ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
            return (resp != 0xFFFFFFFFu && (resp & 0xCB00u) == 0u) ? TRUE : FALSE;
        }
        KeStallExecutionProcessor(2u);
    }
    for (guard = 0u; guard < 400u; guard++) {
        ULONG ints;
        SdioSleepMs(1u);
        ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
        if (ints == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ints & ~DWMMC_INT_SDIO);
            return FALSE;
        }
        if ((ints & DWMMC_INT_DTO) != 0u) {
            ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
            return (resp != 0xFFFFFFFFu && (resp & 0xCB00u) == 0u) ? TRUE : FALSE;
        }
    }
    return FALSE;
}

static BOOLEAN SdioCmd53ReadLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ UCHAR Fn,
    _In_ ULONG RegAddr,
    _Out_writes_bytes_(TotalBytes) UCHAR * Buf,
    _In_ ULONG TotalBytes,
    _In_ BOOLEAN BlockMode)
{
    ULONG  totalWords;
    ULONG  arg;
    ULONG  w = 0u;
    ULONG  guard;
    USHORT count;

    if (!Fdo->SdioBase || !Buf || TotalBytes == 0u || (TotalBytes & 3u) != 0u) {
        return FALSE;
    }
    if (BlockMode) {
        if ((TotalBytes % MAGI_SDIO_BLOCK_BYTES) != 0u || TotalBytes > (64u * MAGI_SDIO_BLOCK_BYTES)) {
            return FALSE;
        }
        count = (USHORT)(TotalBytes / MAGI_SDIO_BLOCK_BYTES);
    } else {
        if (TotalBytes > MAGI_SDIO_BLOCK_BYTES) {
            return FALSE;
        }
        count = (USHORT)(TotalBytes & 0x1FFu);
    }

    if (!DwMmcResetFifoLocked(Fdo)) {
        return FALSE;
    }

    totalWords = TotalBytes / 4u;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_BLKSIZ), BlockMode ? MAGI_SDIO_BLOCK_BYTES : TotalBytes);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_BYTCNT), TotalBytes);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);

    arg = magisdio_cmd53_arg(false, Fn, BlockMode ? true : false, false, RegAddr, count);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMDARG), arg);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD),
        53u | DWMMC_CMD_START | DWMMC_CMD_USE_HOLD | DWMMC_CMD_RESP_EXP |
        DWMMC_CMD_CHK_CRC | DWMMC_CMD_DATA_EXP);

    guard = 0u;
    {
        BOOLEAN cdChecked = FALSE;
        while (w < totalWords && guard < 200u) {
            ULONG st = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS));
            if (st == 0xFFFFFFFFu) {
                return FALSE;
            }
            if (!cdChecked) {
                ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                if (ints == 0xFFFFFFFFu || (ints & DWMMC_INT_ERR_MASK) != 0u) {
                    if (ints != 0xFFFFFFFFu) {
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ints & ~DWMMC_INT_SDIO);
                    }
                    return FALSE;
                }
                if ((ints & DWMMC_INT_CD) != 0u) {
                    ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                    cdChecked = TRUE;
                    if (resp == 0xFFFFFFFFu || (resp & 0xCB00u) != 0u) {
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
                        return FALSE;
                    }
                }
            }
            if ((st & (1u << 2)) == 0u) { /* FIFO not empty */
                ULONG val = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_DATA));
                RtlCopyMemory(Buf + (w * 4u), &val, sizeof(val));
                w++;
                guard = 0u;
            } else {
                ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                if (ints == 0xFFFFFFFFu || (ints & DWMMC_INT_ERR_MASK) != 0u) {
                    if (ints != 0xFFFFFFFFu) {
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ints & ~DWMMC_INT_SDIO);
                    }
                    return FALSE;
                }
                guard++;
                if (guard <= 40u) {
                    KeStallExecutionProcessor(1u);
                } else {
                    SdioSleepMs(1u);
                }
            }
        }
    }
    if (w < totalWords) {
        return FALSE;
    }

    for (guard = 0u; guard < 25u; guard++) {
        ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
        if (ints == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ints & ~DWMMC_INT_SDIO);
            return FALSE;
        }
        if ((ints & DWMMC_INT_DTO) != 0u) {
            ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
            return (resp != 0xFFFFFFFFu && (resp & 0xCB00u) == 0u) ? TRUE : FALSE;
        }
        KeStallExecutionProcessor(2u);
    }
    for (guard = 0u; guard < 100u; guard++) {
        ULONG ints;
        SdioSleepMs(1u);
        ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
        if (ints == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ints & ~DWMMC_INT_SDIO);
            return FALSE;
        }
        if ((ints & DWMMC_INT_DTO) != 0u) {
            ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
            return (resp != 0xFFFFFFFFu && (resp & 0xCB00u) == 0u) ? TRUE : FALSE;
        }
    }
    return FALSE;
}

static BOOLEAN SkwDownloadBlobLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ PCWSTR Path,
    _In_ ULONG TargetAddr,
    _Out_ ULONG * OutBytes)
{
    UNICODE_STRING            uPath;
    OBJECT_ATTRIBUTES         oa;
    IO_STATUS_BLOCK           iosb;
    HANDLE                    hFile = NULL;
    FILE_STANDARD_INFORMATION fsi;
    PUCHAR                    buf = NULL;
    NTSTATUS                  st;
    ULONG                     len;
    ULONG                     padded;
    ULONG                     off;
    BOOLEAN                   ok = FALSE;

    *OutBytes = 0u;
    RtlInitUnicodeString(&uPath, Path);
    InitializeObjectAttributes(&oa, &uPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(
        &hFile,
        GENERIC_READ | SYNCHRONIZE,
        &oa,
        &iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
        NULL,
        0u);
    if (!NT_SUCCESS(st)) {
        return FALSE;
    }

    RtlZeroMemory(&fsi, sizeof(fsi));
    st = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (NT_SUCCESS(st) && fsi.EndOfFile.QuadPart > 0 && fsi.EndOfFile.QuadPart <= 512 * 1024) {
        len    = (ULONG)fsi.EndOfFile.QuadPart;
        padded = (len + 511u) & ~511u;
        buf    = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, padded, MAGI_SDIO_POOL_TAG);
        if (buf) {
            st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, buf, len, NULL, NULL);
            if (NT_SUCCESS(st) && iosb.Information == len) {
                ok = TRUE;
                for (off = 0u; off < padded; off += 16384u) {
                    ULONG chunk = ((padded - off) > 16384u) ? 16384u : (padded - off);
                    ULONG addr  = TargetAddr + off;
                    if (!SdioCmd52Locked(Fdo, TRUE, 1u, SKW_FN1_SRAM_ADDR0_REG, (UCHAR)(addr & 0xFFu), NULL) ||
                        !SdioCmd52Locked(Fdo, TRUE, 1u, SKW_FN1_SRAM_ADDR1_REG, (UCHAR)((addr >> 8) & 0xFFu), NULL) ||
                        !SdioCmd52Locked(Fdo, TRUE, 1u, SKW_FN1_SRAM_ADDR2_REG, (UCHAR)((addr >> 16) & 0xFFu), NULL) ||
                        !SdioCmd52Locked(Fdo, TRUE, 1u, SKW_FN1_SRAM_ADDR3_REG, (UCHAR)((addr >> 24) & 0xFFu), NULL) ||
                        !SdioCmd53WriteLocked(Fdo, 1u, SKW_FN1_DATA_FIFO_REG, buf + off, chunk, TRUE)) {
                        ok = FALSE;
                        break;
                    }
                }
                if (ok) {
                    *OutBytes = len;
                }
            }
            ExFreePoolWithTag(buf, MAGI_SDIO_POOL_TAG);
        }
    }
    ZwClose(hFile);
    return ok;
}

static VOID SdioEnableRk3562ClocksAndPins(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    PHYSICAL_ADDRESS phys;
    volatile UCHAR * periCru;
    volatile UCHAR * gpio1Ioc;

    if (!Fdo->IsRk3562Hw) {
        return;
    }

    phys.QuadPart = (LONGLONG)RK3562_PERICRU_PHYS;
    periCru = (volatile UCHAR *)MmMapIoSpaceEx(phys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    if (periCru) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(periCru + RK3562_PERIGATE_CON04), 0x000C0000u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(periCru + RK3562_PERICLKSEL_CON17), 0xC0FF8000u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(periCru + RK3562_PERISOFTRST_CON04), 0x00040004u);
        SdioSleepMs(1u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(periCru + RK3562_PERISOFTRST_CON04), 0x00040000u);
        SdioSleepMs(1u);
        MmUnmapIoSpace((PVOID)periCru, 0x1000u);
    }

    phys.QuadPart = (LONGLONG)RK3562_GPIO1_IOC_PHYS;
    gpio1Ioc = (volatile UCHAR *)MmMapIoSpaceEx(phys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    if (gpio1Ioc) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(gpio1Ioc + RK3562_GPIO1C_IOMUX_SEL_L), 0xFFF01110u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(gpio1Ioc + RK3562_GPIO1C_IOMUX_SEL_H), 0x0FFF0111u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(gpio1Ioc + RK3562_GPIO1C_PULL), 0x3FFC1554u);
        MmUnmapIoSpace((PVOID)gpio1Ioc, 0x1000u);
    }
}

static VOID SdioResetDwMmcForProbeLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    ULONG i;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL), 0x07u);
    for (i = 0u; i < 50u; i++) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL)) & 0x07u) == 0u) {
            break;
        }
        KeStallExecutionProcessor(1u);
    }
    for (i = 0u; i < 10u && (READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL)) & 0x07u) != 0u; i++) {
        SdioSleepMs(1u);
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK), 0u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), 0xFFFFFFFFu);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_PWREN), 1u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_TMOUT), 0xFFFFFFFFu);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTYPE), 0u);

    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKENA), 0u);
    (VOID)DwMmcUpdateClockLocked(Fdo);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKDIV), 30u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKSRC), 0u);
    (VOID)DwMmcUpdateClockLocked(Fdo);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKENA), 1u);
    (VOID)DwMmcUpdateClockLocked(Fdo);
    Fdo->ClockKhz = 400u;
    Fdo->BusWidth = 1u;
}

static VOID SdioPowerAndProbeLocked(_Inout_ PMAGI_SDIO_FDO_CTX Fdo)
{
    ULONG   resp = 0u;
    ULONG   i;
    BOOLEAN cmd5Ok = FALSE;

    if (!Fdo->SdioBase) {
        SdioRamoopsLog(Fdo, "MAGISDIO: no SDIO MMIO resource\n");
        return;
    }

    {
        ULONG verId;
        SdioEnableRk3562ClocksAndPins(Fdo);
        verId = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_VERID));
        SdioLogHex32(Fdo, "MAGISDIO: DWMMC_VERID=", verId);
        if (verId == 0x00000000u || verId == 0xFFFFFFFFu) {
            SdioRamoopsLog(Fdo, "MAGISDIO: invalid DWMMC_VERID\n");
            return;
        }
    }

    SdioSetGpio0(Fdo, SKW_WIFI_VBAT_PIN, TRUE);
    SdioSetGpio0(Fdo, SKW_WIFI_RST_PIN, FALSE);
    SdioSleepMs(20u);
    SdioSetGpio0(Fdo, SKW_WIFI_RST_PIN, TRUE);
    SdioSleepMs(200u);

    SdioResetDwMmcForProbeLocked(Fdo);

    cmd5Ok = DwMmcSendCmdLocked(Fdo, 5u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_INIT, 0u, &resp) &&
             (resp != 0u) && (resp != 0xFFFFFFFFu);
    if (!cmd5Ok && Fdo->IsRk3562Hw && Fdo->Gpio0Base) {
        SdioSetGpio0(Fdo, SKW_WIFI_VBAT_PIN, FALSE);
        SdioSetGpio0(Fdo, SKW_WIFI_RST_PIN, FALSE);
        SdioSleepMs(20u);
        SdioSetGpio0(Fdo, SKW_WIFI_RST_PIN, TRUE);
        SdioSleepMs(200u);
        SdioResetDwMmcForProbeLocked(Fdo);
        cmd5Ok = DwMmcSendCmdLocked(Fdo, 5u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_INIT, 0u, &resp) &&
                 (resp != 0u) && (resp != 0xFFFFFFFFu);
    }

    if (!cmd5Ok) {
        SdioLogHex32(Fdo, "MAGISDIO: CMD5 fail RINTSTS=", READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS)));
        SdioRamoopsLog(Fdo, "MAGISDIO: CMD5 probe no response\n");
        return;
    }

    {
        ULONG   cardOcr = resp & 0x00FF8000u;
        BOOLEAN ocrReady = FALSE;
        if (cardOcr == 0u) {
            cardOcr = 0x00300000u;
        }
        SdioLogHex32(Fdo, "MAGISDIO: CMD5_R4=", resp);
        for (i = 0u; i < 50u; i++) {
            if (DwMmcSendCmdLocked(Fdo, 5u | DWMMC_CMD_RESP_EXP, cardOcr, &resp) &&
                resp != 0xFFFFFFFFu &&
                (resp & 0x80000000u) != 0u) {
                ocrReady = TRUE;
                break;
            }
            SdioSleepMs(10u);
        }
        if (!ocrReady) {
            SdioLogHex32(Fdo, "MAGISDIO: CMD5_OCR_FAIL=", resp);
            return;
        }
        if (!DwMmcSendCmdLocked(Fdo, 3u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC, 0u, &resp) ||
            resp == 0xFFFFFFFFu || (resp & 0xE000u) != 0u || (resp & 0xFFFF0000u) == 0u) {
            SdioRamoopsLog(Fdo, "MAGISDIO: CMD3 failed\n");
            return;
        }

        {
            ULONG rca = resp & 0xFFFF0000u;
            UCHAR c0 = 0u, c1 = 0u, c2 = 0u;
            UCHAR cisBuf[64];
            ULONG cisPtr = 0u;
            ULONG cisRead = 0u;
            uint16_t vid = SKW6621S_SDIO_VENDOR_ID;
            uint16_t pid = SKW6621S_SDIO_DEVICE_ID;
            BOOLEAN fn1Ready = FALSE;
            ULONG iramBytes = 0u, dramBytes = 0u, nvBytes = 0u;

            SdioLogHex32(Fdo, "MAGISDIO: CMD3_RCA=", rca);
            if (!DwMmcSendCmdLocked(Fdo, 7u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC, rca, &resp) ||
                resp == 0xFFFFFFFFu || (resp & 0xFDF90008u) != 0u) {
                SdioRamoopsLog(Fdo, "MAGISDIO: CMD7 failed\n");
                return;
            }

            RtlZeroMemory(cisBuf, sizeof(cisBuf));
            if (SdioCmd52Locked(Fdo, FALSE, 0u, 0x09u, 0u, &c0) &&
                SdioCmd52Locked(Fdo, FALSE, 0u, 0x0Au, 0u, &c1) &&
                SdioCmd52Locked(Fdo, FALSE, 0u, 0x0Bu, 0u, &c2)) {
                cisPtr = (ULONG)c0 | ((ULONG)c1 << 8) | ((ULONG)c2 << 16);
                if (cisPtr >= 0x1000u && cisPtr <= 0x17F00u) {
                    for (i = 0u; i < sizeof(cisBuf); i++) {
                        if (!SdioCmd52Locked(Fdo, FALSE, 0u, cisPtr + i, 0u, &cisBuf[i])) {
                            break;
                        }
                        cisRead++;
                    }
                    if (cisRead > 0u) {
                        (VOID)magisdio_parse_cis_manfid(cisBuf, cisRead, &vid, &pid);
                    }
                }
            }

            if (SdioCmd52Locked(Fdo, TRUE, 0u, 0x02u, 0x02u, NULL)) {
                for (i = 0u; i < 100u; i++) {
                    UCHAR ior = 0u;
                    if (SdioCmd52Locked(Fdo, FALSE, 0u, 0x03u, 0u, &ior) && (ior & 0x02u) != 0u) {
                        fn1Ready = TRUE;
                        break;
                    }
                    SdioSleepMs(1u);
                }
            }

            if (!fn1Ready || !SdioCmd52Locked(Fdo, TRUE, 0u, 0x07u, 0x02u, NULL)) {
                SdioRamoopsLog(Fdo, "MAGISDIO: SDIO Fn1 enable/bus-width failed\n");
                return;
            }

            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTYPE), 1u);
            Fdo->BusWidth = 4u;

            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKENA), 0u);
            (VOID)DwMmcUpdateClockLocked(Fdo);
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKDIV), 1u);
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKSRC), 0u);
            (VOID)DwMmcUpdateClockLocked(Fdo);
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKENA), 1u);
            (VOID)DwMmcUpdateClockLocked(Fdo);
            Fdo->ClockKhz = 12000u;

            if (!SdioCmd52Locked(Fdo, TRUE, 0u, 0x110u, 0x00u, NULL) ||
                !SdioCmd52Locked(Fdo, TRUE, 0u, 0x111u, 0x02u, NULL)) {
                SdioRamoopsLog(Fdo, "MAGISDIO: SDIO Fn1 block-size setup failed\n");
                return;
            }

            Fdo->SdioDetected = TRUE;
            Fdo->SdioVid      = vid;
            Fdo->SdioPid      = pid;
            SdioRamoopsLog(Fdo, "MAGISDIO: SDIO Fn1 ready\n");

            if (SkwDownloadBlobLocked(
                    Fdo,
                    L"\\SystemRoot\\System32\\drivers\\MagiFw\\SWT6621S_IRAM_SDIO.bin",
                    0x00100000u,
                    &iramBytes) &&
                SkwDownloadBlobLocked(
                    Fdo,
                    L"\\SystemRoot\\System32\\drivers\\MagiFw\\SWT6621S_DRAM_SDIO.bin",
                    0x20200000u,
                    &dramBytes)) {
                /* Optional NV calibration table (non-fatal if absent). */
                (VOID)SkwDownloadBlobLocked(
                    Fdo,
                    L"\\SystemRoot\\System32\\drivers\\MagiFw\\SWT6621S_NV_SDIO.bin",
                    0x2023F000u,
                    &nvBytes);
                /* Kick CP boot and enable CCCR IENM + IEN1 for SDIO card IRQ (GSIV 89). */
                if (SdioCmd52Locked(Fdo, TRUE, 1u, SKW_FN1_CP_BOOT_KICK_REG, 0x01u, NULL) &&
                    SdioCmd52Locked(Fdo, TRUE, 0u, 0x04u, 0x03u, NULL)) {
                    Fdo->FirmwareLoaded = TRUE;
                    SdioRamoopsLog(Fdo, "MAGISDIO: SWT6621S FW booted\n");
                } else {
                    SdioRamoopsLog(Fdo, "MAGISDIO: CP boot-kick/IEN failed\n");
                }
            } else {
                SdioRamoopsLog(Fdo, "MAGISDIO: FW blob skipped/failed\n");
            }
        }
    }
}

/* Dispatch a decoded RX payload to the registered child callback OUTSIDE BusIoLock & PortLock. */
static VOID MagiSdioDispatchRx(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Payload,
    _In_ ULONG Length)
{
    PFN_MAGI_SDIO_RX_CALLBACK cb = NULL;
    PVOID                     clientCtx = NULL;
    BOOLEAN                   acquired = FALSE;
    KIRQL                     oldIrql;

    if (!Fdo || Port >= MAGI_SDIO_MAX_PORTS || !Payload || Length == 0u) {
        return;
    }

    KeAcquireSpinLock(&Fdo->PortLock, &oldIrql);
    {
        MAGI_SDIO_PORT_SLOT * slot = &Fdo->Ports[Port];
        if (slot->Active && slot->Callback && ExAcquireRundownProtection(&slot->Rundown)) {
            cb        = slot->Callback;
            clientCtx = slot->ClientCtx;
            acquired  = TRUE;
        }
    }
    KeReleaseSpinLock(&Fdo->PortLock, oldIrql);

    if (acquired) {
        cb(clientCtx, Port, Payload, Length);
        ExReleaseRundownProtection(&Fdo->Ports[Port].Rundown);
    }
}

/* Encode and transmit one packet synchronously under BusIoLock (PASSIVE_LEVEL). */
static NTSTATUS MagiSdioTransmitLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Data,
    _In_ ULONG Length)
{
    ULONG   encLen;
    BOOLEAN blockMode;

    if (!Fdo->SdioBase || !Fdo->SdioDetected || !Fdo->FirmwareLoaded || !Fdo->TxFrameBuf) {
        return STATUS_DEVICE_NOT_READY;
    }
    blockMode = ((MAGI_SDIO_PKT_HDR_BYTES + Length) > MAGI_SDIO_BLOCK_BYTES) ? TRUE : FALSE;
    encLen = magisdio_frame_encode(
        Port,
        MAGI_SDIO_PKT_FLAG_EOF,
        Data,
        Length,
        Fdo->TxFrameBuf,
        MAGI_SDIO_MAX_FRAME_BYTES,
        blockMode ? true : false);
    if (encLen == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!SdioCmd53WriteLocked(Fdo, 1u, SKW_FN1_DATA_FIFO_REG, Fdo->TxFrameBuf, encLen, blockMode)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_SUCCESS;
}

static VOID MagiSdioReenableCardIrq(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_ BOOLEAN DrainedAny)
{
    if (!Fdo->Interrupt ||
        InterlockedCompareExchange(&Fdo->InterruptConnected, 1, 1) == 0 ||
        InterlockedCompareExchange(&Fdo->InterruptEnabled, 1, 1) == 0 ||
        InterlockedCompareExchange(&Fdo->BusActive, 1, 1) == 0) {
        return;
    }
    WdfInterruptAcquireLock(Fdo->Interrupt);
    if (Fdo->SdioBase && InterlockedCompareExchange(&Fdo->BusActive, 1, 1) != 0) {
        BOOLEAN keepMasked = FALSE;
        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
        if (!DrainedAny) {
            ULONG rint = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
            if (rint == 0xFFFFFFFFu || (rint & DWMMC_INT_SDIO) != 0u) {
                /* DAT1 remains actively asserted despite no drained packets; let RxPollTimer retry. */
                keepMasked = TRUE;
            }
        }
        if (!keepMasked) {
            ULONG mask = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK));
            if (mask != 0xFFFFFFFFu) {
                WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK), mask | DWMMC_INT_SDIO);
            }
        }
    }
    WdfInterruptReleaseLock(Fdo->Interrupt);
}

static NTSTATUS MagiSdioEvtInterruptEnable(_In_ WDFINTERRUPT Interrupt, _In_ WDFDEVICE AssociatedDevice)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(AssociatedDevice);
    UNREFERENCED_PARAMETER(Interrupt);

    if (fdo) {
        /* Set BusActive under the interrupt lock right before unmasking GSIV 89. */
        InterlockedExchange(&fdo->InterruptEnabled, 1);
        InterlockedExchange(&fdo->BusActive, 1);
        if (fdo->SdioBase && fdo->SdioDetected && fdo->FirmwareLoaded) {
            ULONG ctrl = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CTRL));
            ULONG mask = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
            if (ctrl != 0xFFFFFFFFu) {
                WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CTRL), ctrl | DWMMC_CTRL_INT_ENABLE);
            }
            if (mask != 0xFFFFFFFFu) {
                WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK), mask | DWMMC_INT_SDIO);
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiSdioEvtInterruptDisable(_In_ WDFINTERRUPT Interrupt, _In_ WDFDEVICE AssociatedDevice)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(AssociatedDevice);
    UNREFERENCED_PARAMETER(Interrupt);

    if (fdo) {
        if (fdo->SdioBase) {
            ULONG ctrl = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CTRL));
            WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK), 0u);
            if (ctrl != 0xFFFFFFFFu) {
                WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CTRL), ctrl & ~DWMMC_CTRL_INT_ENABLE);
            }
        }
        InterlockedExchange(&fdo->InterruptEnabled, 0);
    }
    return STATUS_SUCCESS;
}

static VOID MagiSdioRxWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE          dev = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(dev);
    ULONG              rounds;
    BOOLEAN            rxStalled = FALSE;

    if (!fdo || !fdo->RxFrameBuf || InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0) {
        return;
    }

    /* Serialize re-entrant WDFWORKITEM invocations protecting RxFrameBuf. */
    (VOID)KeWaitForSingleObject(&fdo->RxWorkLock, Executive, KernelMode, FALSE, NULL);
    for (rounds = 0u; rounds < 4u; rounds++) {
        UCHAR           stReg = 0u, lo = 0u, hi = 0u;
        ULONG           rxBytes = 0u;
        UCHAR           port = 0u, flags = 0u;
        const UCHAR *   payloadPtr = NULL;
        uint32_t        payloadLen = 0u;
        BOOLEAN         havePacket = FALSE;

        if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0) {
            break;
        }

        (VOID)KeWaitForSingleObject(&fdo->BusIoLock, Executive, KernelMode, FALSE, NULL);
        if (fdo->SdioBase && fdo->SdioDetected && fdo->FirmwareLoaded &&
            InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
            if (!SdioCmd52Locked(fdo, FALSE, 1u, SKW_FN1_RX_STATUS_REG, 0u, &stReg)) {
                rxStalled = TRUE;
            } else if ((stReg & 0x01u) != 0u) {
                if (SdioCmd52Locked(fdo, FALSE, 1u, SKW_FN1_RX_LEN_LO_REG, 0u, &lo) &&
                    SdioCmd52Locked(fdo, FALSE, 1u, SKW_FN1_RX_LEN_HI_REG, 0u, &hi)) {
                    ULONG rawLen = (ULONG)lo | ((ULONG)hi << 8);
                    if (rawLen >= MAGI_SDIO_PKT_HDR_BYTES && rawLen <= MAGI_SDIO_MAX_FRAME_BYTES) {
                        BOOLEAN blockMode = (rawLen > MAGI_SDIO_BLOCK_BYTES) ? TRUE : FALSE;
                        rxBytes = blockMode
                                      ? ((rawLen + (MAGI_SDIO_BLOCK_BYTES - 1u)) & ~(MAGI_SDIO_BLOCK_BYTES - 1u))
                                      : ((rawLen + 3u) & ~3u);
                        if (rxBytes <= MAGI_SDIO_MAX_FRAME_BYTES &&
                            SdioCmd53ReadLocked(fdo, 1u, SKW_FN1_DATA_FIFO_REG, fdo->RxFrameBuf, rxBytes, blockMode)) {
                            if (magisdio_frame_decode(
                                    fdo->RxFrameBuf,
                                    rawLen,
                                    &port,
                                    &flags,
                                    &payloadPtr,
                                    &payloadLen)) {
                                havePacket = TRUE;
                            }
                        }
                    }
                }
                if (!havePacket) {
                    rxStalled = TRUE;
                }
            }
        }
        KeReleaseMutex(&fdo->BusIoLock, FALSE);

        if (!havePacket) {
            break;
        }
        /* RxFrameBuf is owned exclusively by this RxWorkLock-serialized invocation. */
        MagiSdioDispatchRx(fdo, port, payloadPtr, (ULONG)payloadLen);
    }

    /* Leave GSIV 89 masked on RX stall so the 10 ms RxPollTimer retries without an IRQ storm. */
    if (!rxStalled) {
        MagiSdioReenableCardIrq(fdo, (rounds > 0u) ? TRUE : FALSE);
    }
    KeReleaseMutex(&fdo->RxWorkLock, FALSE);
}

static VOID MagiSdioTxWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE          dev = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(dev);

    if (!fdo || !fdo->TxRing || !fdo->TxDrainBuf) {
        return;
    }

    /* Serialize re-entrant WDFWORKITEM invocations protecting TxDrainBuf. */
    (VOID)KeWaitForSingleObject(&fdo->TxWorkLock, Executive, KernelMode, FALSE, NULL);
    for (;;) {
        UCHAR   port = 0u;
        ULONG   len  = 0u;
        BOOLEAN haveItem = FALSE;
        KIRQL   oldIrql;

        if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0) {
            break;
        }

        KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
        if (fdo->TxRing && fdo->TxRing->Count > 0u) {
            MAGI_SDIO_TX_SLOT * slot = &fdo->TxRing->Slots[fdo->TxRing->Head];
            port = slot->Port;
            len  = slot->Length;
            if (len > 0u && len <= MAGI_SDIO_MAX_PACKET_BYTES) {
                RtlCopyMemory(fdo->TxDrainBuf, slot->Data, len);
                haveItem = TRUE;
            }
            fdo->TxRing->Head = (fdo->TxRing->Head + 1u) % MAGI_SDIO_TX_RING_SLOTS;
            fdo->TxRing->Count--;
        }
        KeReleaseSpinLock(&fdo->PortLock, oldIrql);

        if (!haveItem) {
            break;
        }

        (VOID)KeWaitForSingleObject(&fdo->BusIoLock, Executive, KernelMode, FALSE, NULL);
        if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
            (VOID)MagiSdioTransmitLocked(fdo, port, fdo->TxDrainBuf, len);
        }
        KeReleaseMutex(&fdo->BusIoLock, FALSE);
    }
    KeReleaseMutex(&fdo->TxWorkLock, FALSE);
}

static VOID MagiSdioRxPollTimer(_In_ WDFTIMER Timer)
{
    WDFDEVICE          dev = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(dev);
    if (!fdo || InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0) {
        return;
    }
    if (fdo->SdioDetected && fdo->FirmwareLoaded && fdo->RxWorkItem) {
        WdfWorkItemEnqueue(fdo->RxWorkItem);
    }
}

static BOOLEAN MagiSdioEvtInterruptIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    WDFDEVICE          dev = WdfInterruptGetDevice(Interrupt);
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(dev);
    ULONG              mint;

    UNREFERENCED_PARAMETER(MessageID);

    if (!fdo || !fdo->SdioBase) {
        return FALSE;
    }

    mint = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_MINTSTS));
    if (mint == 0xFFFFFFFFu || (mint & DWMMC_INT_SDIO) == 0u) {
        return FALSE;
    }

    /* Always mask & W1C level-triggered GSIV 89 to prevent IRQ storms even while BusActive == 0. */
    {
        ULONG mask = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
        if (mask != 0xFFFFFFFFu) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK), mask & ~DWMMC_INT_SDIO);
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
    }
    if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
        WdfInterruptQueueDpcForIsr(Interrupt);
    }
    return TRUE;
}

static VOID MagiSdioEvtInterruptDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx((WDFDEVICE)AssociatedObject);
    UNREFERENCED_PARAMETER(Interrupt);
    if (fdo && fdo->RxWorkItem && InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
        WdfWorkItemEnqueue(fdo->RxWorkItem);
    }
}

/* ==================== GUID_MAGI_SDIO_INTERFACE Methods ==================== */

static VOID MagiSdioIfaceReference(_In_ PVOID Context)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    if (pdoCtx && pdoCtx->Pdo && pdoCtx->Parent && pdoCtx->Parent->Device) {
        WdfObjectReference(pdoCtx->Parent->Device);
        WdfObjectReference(pdoCtx->Pdo);
        InterlockedIncrement(&pdoCtx->InterfaceRefs);
    }
}

static VOID MagiSdioIfaceDereference(_In_ PVOID Context)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    if (pdoCtx && pdoCtx->Pdo && pdoCtx->Parent && pdoCtx->Parent->Device) {
        WDFDEVICE parentDev = pdoCtx->Parent->Device;
        WDFDEVICE pdo       = pdoCtx->Pdo;
        InterlockedDecrement(&pdoCtx->InterfaceRefs);
        WdfObjectDereference(pdo);
        WdfObjectDereference(parentDev);
    }
}

static NTSTATUS MagiSdioIfaceRegisterPort(
    _In_ PVOID Context,
    _In_ UCHAR Port,
    _In_ PFN_MAGI_SDIO_RX_CALLBACK RxCallback,
    _In_opt_ PVOID ClientContext)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    PMAGI_SDIO_FDO_CTX fdo;
    NTSTATUS           st = STATUS_SUCCESS;
    KIRQL              oldIrql;

    if (!pdoCtx || !pdoCtx->Parent || !RxCallback ||
        !magisdio_port_allowed(pdoCtx->AllowedPortMask, Port)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() > APC_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    fdo = pdoCtx->Parent;
    (VOID)KeWaitForSingleObject(&fdo->PortRegLock, Executive, KernelMode, FALSE, NULL);
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    {
        MAGI_SDIO_PORT_SLOT * slot = &fdo->Ports[Port];
        if (slot->Active || slot->Unregistering) {
            st = STATUS_DEVICE_BUSY;
        } else {
            slot->Callback    = RxCallback;
            slot->ClientCtx   = ClientContext;
            slot->OwnerPdoCtx = pdoCtx;
            slot->Active      = TRUE;
            ExReInitializeRundownProtection(&slot->Rundown);
        }
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);
    KeReleaseMutex(&fdo->PortRegLock, FALSE);
    return st;
}

static VOID MagiSdioIfaceUnregisterPort(_In_ PVOID Context, _In_ UCHAR Port)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    PMAGI_SDIO_FDO_CTX fdo;
    BOOLEAN            needWait = FALSE;
    KIRQL              oldIrql;

    if (!pdoCtx || !pdoCtx->Parent || !magisdio_port_allowed(pdoCtx->AllowedPortMask, Port)) {
        return;
    }
    if (KeGetCurrentIrql() > APC_LEVEL) {
        return;
    }

    fdo = pdoCtx->Parent;
    /* Serialize concurrent RegisterPort/UnregisterPort so every UnregisterPort guarantees callback drain. */
    (VOID)KeWaitForSingleObject(&fdo->PortRegLock, Executive, KernelMode, FALSE, NULL);
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    {
        MAGI_SDIO_PORT_SLOT * slot = &fdo->Ports[Port];
        if (slot->Active && !slot->Unregistering && slot->OwnerPdoCtx == pdoCtx) {
            slot->Active        = FALSE;
            slot->Unregistering = TRUE;
            needWait            = TRUE;
        }
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);

    if (needWait) {
        ExWaitForRundownProtectionRelease(&fdo->Ports[Port].Rundown);
        KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
        fdo->Ports[Port].Callback      = NULL;
        fdo->Ports[Port].ClientCtx     = NULL;
        fdo->Ports[Port].OwnerPdoCtx   = NULL;
        fdo->Ports[Port].Unregistering = FALSE;
        KeReleaseSpinLock(&fdo->PortLock, oldIrql);
    }
    KeReleaseMutex(&fdo->PortRegLock, FALSE);
}

static NTSTATUS MagiSdioIfaceSetServiceState(
    _In_ PVOID Context,
    _In_ MAGI_SDIO_SERVICE Service,
    _In_ BOOLEAN Enable)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    PMAGI_SDIO_FDO_CTX fdo;
    bool               hwToggle = false;
    bool               hwEn = false;
    NTSTATUS           st = STATUS_SUCCESS;

    if (!pdoCtx || !pdoCtx->Parent || Service != pdoCtx->AllowedService) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() > APC_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    fdo = pdoCtx->Parent;
    (VOID)KeWaitForSingleObject(&fdo->BusIoLock, Executive, KernelMode, FALSE, NULL);
    {
        BOOLEAN liveHw = (fdo->SdioBase && fdo->SdioDetected && fdo->FirmwareLoaded) ? TRUE : FALSE;
        if (!magisdio_svc_update(&fdo->SvcState, Service, Enable ? true : false, &hwToggle, &hwEn)) {
            st = STATUS_INVALID_DEVICE_STATE;
        } else if (liveHw && InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0) {
            if (Enable) {
                /* Do not allow refcount to diverge from inactive live hardware. */
                bool dummyToggle = false, dummyEn = false;
                (VOID)magisdio_svc_update(&fdo->SvcState, Service, false, &dummyToggle, &dummyEn);
                st = STATUS_DEVICE_NOT_READY;
            } else if (hwToggle && !hwEn && Service == MagiSdioServiceBt && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
            }
        } else if (hwToggle) {
            if (liveHw) {
                UCHAR mask = magisdio_svc_mask(&fdo->SvcState);
                if (Service == MagiSdioServiceBt && hwEn && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                    SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, TRUE);
                }
                if (!SdioCmd52Locked(fdo, TRUE, 1u, SKW_FN1_CP_SVC_CTRL_REG, mask, NULL)) {
                    if (Enable) {
                        /* Roll back refcount and BT wake pin only on Enable failure. */
                        bool dummyToggle = false, dummyEn = false;
                        (VOID)magisdio_svc_update(&fdo->SvcState, Service, false, &dummyToggle, &dummyEn);
                        if (Service == MagiSdioServiceBt && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                            SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
                        }
                    } else if (Service == MagiSdioServiceBt && !hwEn && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                        SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
                    }
                    st = STATUS_IO_DEVICE_ERROR;
                } else if (Service == MagiSdioServiceBt && !hwEn && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                    SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
                }
            } else if (Service == MagiSdioServiceBt && !hwEn && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
            }
        }
    }
    KeReleaseMutex(&fdo->BusIoLock, FALSE);
    return st;
}

static NTSTATUS MagiSdioIfaceSendPortPacket(
    _In_ PVOID Context,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Data,
    _In_ ULONG Length)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    PMAGI_SDIO_FDO_CTX fdo;
    NTSTATUS           st;

    if (!pdoCtx || !pdoCtx->Parent || !Data || Length == 0u || Length > MAGI_SDIO_MAX_PACKET_BYTES ||
        !magisdio_port_allowed(pdoCtx->AllowedPortMask, Port)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() > APC_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    fdo = pdoCtx->Parent;
    if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0) {
        return STATUS_DEVICE_NOT_READY;
    }

    (VOID)KeWaitForSingleObject(&fdo->BusIoLock, Executive, KernelMode, FALSE, NULL);
    st = (InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0)
             ? MagiSdioTransmitLocked(fdo, Port, Data, Length)
             : STATUS_DEVICE_NOT_READY;
    KeReleaseMutex(&fdo->BusIoLock, FALSE);
    return st;
}

static NTSTATUS MagiSdioIfaceQueuePortPacket(
    _In_ PVOID Context,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Data,
    _In_ ULONG Length)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    PMAGI_SDIO_FDO_CTX fdo;
    NTSTATUS           st = STATUS_SUCCESS;
    KIRQL              oldIrql;

    if (!pdoCtx || !pdoCtx->Parent || !Data || Length == 0u || Length > MAGI_SDIO_MAX_PACKET_BYTES ||
        !magisdio_port_allowed(pdoCtx->AllowedPortMask, Port)) {
        return STATUS_INVALID_PARAMETER;
    }

    fdo = pdoCtx->Parent;
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    if (!fdo->TxRing || InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0) {
        st = STATUS_DEVICE_NOT_READY;
    } else if (fdo->TxRing->Count >= MAGI_SDIO_TX_RING_SLOTS) {
        st = STATUS_INSUFFICIENT_RESOURCES;
    } else {
        MAGI_SDIO_TX_SLOT * slot = &fdo->TxRing->Slots[fdo->TxRing->Tail];
        slot->Port   = Port;
        slot->Length = Length;
        RtlCopyMemory(slot->Data, Data, Length);
        fdo->TxRing->Tail = (fdo->TxRing->Tail + 1u) % MAGI_SDIO_TX_RING_SLOTS;
        fdo->TxRing->Count++;
        if (fdo->TxWorkItem) {
            WdfWorkItemEnqueue(fdo->TxWorkItem);
        }
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);
    return st;
}

static NTSTATUS MagiSdioIfaceQueryBusInfo(
    _In_ PVOID Context,
    _Out_ PMAGI_SDIO_BUS_INFO OutInfo)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    PMAGI_SDIO_FDO_CTX fdo;

    if (!pdoCtx || !pdoCtx->Parent || !OutInfo || OutInfo->Size < sizeof(MAGI_SDIO_BUS_INFO)) {
        return STATUS_INVALID_PARAMETER;
    }

    fdo = pdoCtx->Parent;
    RtlZeroMemory(OutInfo, sizeof(*OutInfo));
    OutInfo->Size           = sizeof(MAGI_SDIO_BUS_INFO);
    OutInfo->VendorId       = fdo->SdioVid;
    OutInfo->DeviceId       = fdo->SdioPid;
    OutInfo->ClockKhz       = fdo->ClockKhz;
    OutInfo->BusWidth       = fdo->BusWidth;
    RtlCopyMemory(OutInfo->MacAddr, fdo->MacAddr, sizeof(OutInfo->MacAddr));
    OutInfo->SdioDetected   = fdo->SdioDetected;
    OutInfo->FirmwareLoaded = fdo->FirmwareLoaded;
    return STATUS_SUCCESS;
}

/* ==================== Dynamic Child PDO Enumeration ==================== */

static NTSTATUS MagiSdioEvtChildListCreateDevice(
    _In_ WDFCHILDLIST ChildList,
    _In_ PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER IdentificationDescription,
    _In_ PWDFDEVICE_INIT ChildInit)
{
    PMAGI_SDIO_CHILD_IDENT      ident = CONTAINING_RECORD(IdentificationDescription, MAGI_SDIO_CHILD_IDENT, Header);
    WDFDEVICE                   parentDev = WdfChildListGetDevice(ChildList);
    PMAGI_SDIO_FDO_CTX          fdo = MagiSdioGetFdoCtx(parentDev);
    WDF_OBJECT_ATTRIBUTES       attrs;
    WDF_DEVICE_PNP_CAPABILITIES pnpCaps;
    WDF_QUERY_INTERFACE_CONFIG  qiCfg;
    MAGI_SDIO_INTERFACE_V1      iface;
    WDFDEVICE                   pdo = NULL;
    PMAGI_SDIO_PDO_CTX          pdoCtx;
    UNICODE_STRING              devId;
    UNICODE_STRING              instId;
    UNICODE_STRING              desc;
    UNICODE_STRING              loc;
    NTSTATUS                    st;

    if (ident->ChildKind != MAGI_SDIO_CHILD_WIFI && ident->ChildKind != MAGI_SDIO_CHILD_BT) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfDeviceInitSetDeviceType(ChildInit, FILE_DEVICE_BUS_EXTENDER);

    if (ident->ChildKind == MAGI_SDIO_CHILD_WIFI) {
        RtlInitUnicodeString(&devId, MAGI_SDIO_HWID_WIFI_W);
        RtlInitUnicodeString(&desc, L"Magi SeekWave SWT6621S Wi-Fi 6 SDIO Function");
        RtlInitUnicodeString(&loc, L"SeekWave SWT6621S SDIO Wi-Fi");
    } else {
        RtlInitUnicodeString(&devId, MAGI_SDIO_HWID_BT_W);
        RtlInitUnicodeString(&desc, L"Magi SeekWave SWT6621S Bluetooth 5.x SDIO Function");
        RtlInitUnicodeString(&loc, L"SeekWave SWT6621S SDIO Bluetooth");
    }
    RtlInitUnicodeString(&instId, L"0");

    st = WdfPdoInitAssignDeviceID(ChildInit, &devId);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = WdfPdoInitAddHardwareID(ChildInit, &devId);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = WdfPdoInitAssignInstanceID(ChildInit, &instId);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = WdfPdoInitAddDeviceText(ChildInit, &desc, &loc, 0x0409u);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    WdfPdoInitSetDefaultLocale(ChildInit, 0x0409u);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, MAGI_SDIO_PDO_CTX);
    st = WdfDeviceCreate(&ChildInit, &attrs, &pdo);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    pdoCtx                 = MagiSdioGetPdoCtx(pdo);
    pdoCtx->Pdo            = pdo;
    pdoCtx->Parent         = fdo;
    pdoCtx->ChildKind      = ident->ChildKind;
    pdoCtx->AllowedPortMask = (ident->ChildKind == MAGI_SDIO_CHILD_WIFI)
                                  ? MAGI_SDIO_WIFI_PORT_MASK
                                  : MAGI_SDIO_BT_PORT_MASK;
    pdoCtx->AllowedService = (ident->ChildKind == MAGI_SDIO_CHILD_WIFI)
                                 ? MagiSdioServiceWifi
                                 : MagiSdioServiceBt;

    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);
    pnpCaps.Removable     = WdfFalse;
    pnpCaps.UniqueID      = WdfTrue;
    pnpCaps.SilentInstall = WdfTrue;
    pnpCaps.Address       = ident->ChildKind;
    pnpCaps.UINumber      = ident->ChildKind;
    WdfDeviceSetPnpCapabilities(pdo, &pnpCaps);

    RtlZeroMemory(&iface, sizeof(iface));
    iface.Header.Size                 = sizeof(MAGI_SDIO_INTERFACE_V1);
    iface.Header.Version              = MAGI_SDIO_IFACE_VERSION_1;
    iface.Header.Context              = pdoCtx;
    iface.Header.InterfaceReference   = MagiSdioIfaceReference;
    iface.Header.InterfaceDereference = MagiSdioIfaceDereference;
    iface.RegisterPort                = MagiSdioIfaceRegisterPort;
    iface.UnregisterPort              = MagiSdioIfaceUnregisterPort;
    iface.SetServiceState             = MagiSdioIfaceSetServiceState;
    iface.SendPortPacket              = MagiSdioIfaceSendPortPacket;
    iface.QueuePortPacket             = MagiSdioIfaceQueuePortPacket;
    iface.QueryBusInfo                = MagiSdioIfaceQueryBusInfo;

    WDF_QUERY_INTERFACE_CONFIG_INIT(&qiCfg, (PINTERFACE)&iface, &GUID_MAGI_SDIO_INTERFACE, NULL);
    return WdfDeviceAddQueryInterface(pdo, &qiCfg);
}

static NTSTATUS MagiSdioEnumerateChildren(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    WDFCHILDLIST          list = WdfFdoGetDefaultChildList(Fdo->Device);
    MAGI_SDIO_CHILD_IDENT wifiId;
    MAGI_SDIO_CHILD_IDENT btId;
    NTSTATUS              st1;
    NTSTATUS              st2;

    if (Fdo->ChildrenEnumerated) {
        return STATUS_SUCCESS;
    }

    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&wifiId.Header, sizeof(wifiId));
    wifiId.ChildKind = MAGI_SDIO_CHILD_WIFI;

    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&btId.Header, sizeof(btId));
    btId.ChildKind = MAGI_SDIO_CHILD_BT;

    WdfChildListBeginScan(list);
    st1 = WdfChildListAddOrUpdateChildDescriptionAsPresent(list, &wifiId.Header, NULL);
    st2 = WdfChildListAddOrUpdateChildDescriptionAsPresent(list, &btId.Header, NULL);
    WdfChildListEndScan(list);

    if (NT_SUCCESS(st1) && NT_SUCCESS(st2)) {
        Fdo->ChildrenEnumerated = TRUE;
        return STATUS_SUCCESS;
    }
    return !NT_SUCCESS(st1) ? st1 : st2;
}

/* ==================== KMDF PnP / Power Lifecycle ==================== */

static NTSTATUS MagiSdioPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(Device);
    ULONG              count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG              i;
    PHYSICAL_ADDRESS   gpioPhys;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    (VOID)KeWaitForSingleObject(&fdo->BusIoLock, Executive, KernelMode, FALSE, NULL);
    for (i = 0u; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (!desc) {
            continue;
        }
        if (desc->Type == CmResourceTypeMemory && !fdo->SdioBase && desc->u.Memory.Length >= 0x204u) {
            fdo->SdioBase = (volatile UCHAR *)MmMapIoSpaceEx(
                desc->u.Memory.Start, desc->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
            fdo->SdioLen    = fdo->SdioBase ? desc->u.Memory.Length : 0u;
            fdo->IsRk3562Hw = (fdo->SdioBase != NULL &&
                               (ULONGLONG)desc->u.Memory.Start.QuadPart == RK3562_SDMMC1_PHYS)
                                  ? TRUE
                                  : FALSE;
        } else if (desc->Type == CmResourceTypeInterrupt) {
            fdo->HasInterruptResource = TRUE;
        }
    }

    if (fdo->IsRk3562Hw && !fdo->Gpio0Base) {
        gpioPhys.QuadPart = (LONGLONG)RK3562_GPIO0_PHYS;
        fdo->Gpio0Base = (volatile UCHAR *)MmMapIoSpaceEx(gpioPhys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        fdo->Gpio0Len  = fdo->Gpio0Base ? 0x1000u : 0u;
    }

    SdioPowerAndProbeLocked(fdo);
    KeReleaseMutex(&fdo->BusIoLock, FALSE);

    (VOID)MagiSdioEnumerateChildren(fdo);
    SdioRamoopsLog(fdo, "MAGISDIO: PrepareHardware OK\n");
    return STATUS_SUCCESS;
}

static NTSTATUS MagiSdioD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    /* KMDF connects interrupts prior to EvtDeviceD0Entry only when an interrupt resource was assigned. */
    if (fdo->HasInterruptResource) {
        InterlockedExchange(&fdo->InterruptConnected, 1);
    } else {
        InterlockedExchange(&fdo->InterruptConnected, 0);
        InterlockedExchange(&fdo->BusActive, 1);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiSdioD0EntryPostInterruptsEnabled(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    InterlockedExchange(&fdo->BusActive, 1);

    if (fdo->SdioBase && fdo->SdioDetected && fdo->FirmwareLoaded && fdo->RxPollTimer) {
        WdfTimerStart(fdo->RxPollTimer, WDF_REL_TIMEOUT_IN_MS(10));
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiSdioD0ExitPreInterruptsDisabled(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(Device);
    KIRQL              oldIrql;
    UNREFERENCED_PARAMETER(TargetState);

    InterlockedExchange(&fdo->BusActive, 0);

    /* Mask & W1C SDIO card IRQ while interrupt is still connected to quiesce ISR before draining. */
    if (fdo->Interrupt && InterlockedCompareExchange(&fdo->InterruptConnected, 1, 1) != 0) {
        WdfInterruptAcquireLock(fdo->Interrupt);
        if (fdo->SdioBase) {
            ULONG mask = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
            if (mask != 0xFFFFFFFFu) {
                WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK), mask & ~DWMMC_INT_SDIO);
            }
            WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
        }
        WdfInterruptReleaseLock(fdo->Interrupt);
    }

    if (fdo->RxPollTimer) {
        WdfTimerStop(fdo->RxPollTimer, TRUE);
    }
    KeFlushQueuedDpcs();

    /* Serialize with any in-flight QueuePortPacket at DISPATCH_LEVEL and drop stale queued TX. */
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    if (fdo->TxRing) {
        fdo->TxRing->Head  = 0u;
        fdo->TxRing->Tail  = 0u;
        fdo->TxRing->Count = 0u;
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);

    /* Drain both work items and synchronous bus I/O BEFORE EvtInterruptDisable disconnects GSIV 89. */
    if (fdo->RxWorkItem) {
        WdfWorkItemFlush(fdo->RxWorkItem);
    }
    if (fdo->TxWorkItem) {
        WdfWorkItemFlush(fdo->TxWorkItem);
    }
    (VOID)KeWaitForSingleObject(&fdo->BusIoLock, Executive, KernelMode, FALSE, NULL);
    KeReleaseMutex(&fdo->BusIoLock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS MagiSdioD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(Device);
    KIRQL              oldIrql;
    UNREFERENCED_PARAMETER(TargetState);

    InterlockedExchange(&fdo->BusActive, 0);
    KeFlushQueuedDpcs();

    /* Serialize with any in-flight QueuePortPacket at DISPATCH_LEVEL and drop stale queued TX. */
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    if (fdo->TxRing) {
        fdo->TxRing->Head  = 0u;
        fdo->TxRing->Tail  = 0u;
        fdo->TxRing->Count = 0u;
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);

    if (fdo->RxWorkItem) {
        WdfWorkItemFlush(fdo->RxWorkItem);
    }
    if (fdo->TxWorkItem) {
        WdfWorkItemFlush(fdo->TxWorkItem);
    }

    /* Barrier: wait for any in-flight synchronous SendPortPacket/SetServiceState MMIO to finish. */
    (VOID)KeWaitForSingleObject(&fdo->BusIoLock, Executive, KernelMode, FALSE, NULL);
    KeReleaseMutex(&fdo->BusIoLock, FALSE);
    InterlockedExchange(&fdo->InterruptConnected, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS MagiSdioReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(Device);
    volatile UCHAR *   sdioBase = NULL;
    SIZE_T             sdioLen  = 0u;
    volatile UCHAR *   gpioBase = NULL;
    SIZE_T             gpioLen  = 0u;
    KIRQL              oldIrql;

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    InterlockedExchange(&fdo->BusActive, 0);
    InterlockedExchange(&fdo->InterruptEnabled, 0);
    InterlockedExchange(&fdo->InterruptConnected, 0);
    if (fdo->RxPollTimer) {
        WdfTimerStop(fdo->RxPollTimer, TRUE);
    }
    KeFlushQueuedDpcs();
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    if (fdo->TxRing) {
        fdo->TxRing->Head  = 0u;
        fdo->TxRing->Tail  = 0u;
        fdo->TxRing->Count = 0u;
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);
    if (fdo->RxWorkItem) {
        WdfWorkItemFlush(fdo->RxWorkItem);
    }
    if (fdo->TxWorkItem) {
        WdfWorkItemFlush(fdo->TxWorkItem);
    }

    (VOID)KeWaitForSingleObject(&fdo->BusIoLock, Executive, KernelMode, FALSE, NULL);
    if (fdo->SdioBase) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK), 0u);
    }
    if (fdo->IsRk3562Hw && fdo->Gpio0Base) {
        SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
        SdioSetGpio0(fdo, SKW_WIFI_RST_PIN, FALSE);
    }
    RtlZeroMemory(&fdo->SvcState, sizeof(fdo->SvcState));
    fdo->HasInterruptResource = FALSE;
    fdo->SdioDetected         = FALSE;
    fdo->FirmwareLoaded       = FALSE;
    fdo->IsRk3562Hw           = FALSE;
    sdioBase            = fdo->SdioBase;
    sdioLen             = fdo->SdioLen;
    fdo->SdioBase       = NULL;
    fdo->SdioLen        = 0u;
    gpioBase            = fdo->Gpio0Base;
    gpioLen             = fdo->Gpio0Len;
    fdo->Gpio0Base      = NULL;
    fdo->Gpio0Len       = 0u;
    KeReleaseMutex(&fdo->BusIoLock, FALSE);

    if (sdioBase && sdioLen > 0u) {
        MmUnmapIoSpace((PVOID)sdioBase, sdioLen);
    }
    if (gpioBase && gpioLen > 0u) {
        MmUnmapIoSpace((PVOID)gpioBase, gpioLen);
    }
    return STATUS_SUCCESS;
}

static VOID MagiSdioFdoDestroy(_In_ WDFOBJECT DeviceObject)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx((WDFDEVICE)DeviceObject);
    if (!fdo) {
        return;
    }
    if (fdo->TxRing) {
        ExFreePoolWithTag(fdo->TxRing, MAGI_SDIO_POOL_TAG);
        fdo->TxRing = NULL;
    }
    if (fdo->TxFrameBuf) {
        ExFreePoolWithTag(fdo->TxFrameBuf, MAGI_SDIO_POOL_TAG);
        fdo->TxFrameBuf = NULL;
    }
    if (fdo->RxFrameBuf) {
        ExFreePoolWithTag(fdo->RxFrameBuf, MAGI_SDIO_POOL_TAG);
        fdo->RxFrameBuf = NULL;
    }
    if (fdo->TxDrainBuf) {
        ExFreePoolWithTag(fdo->TxDrainBuf, MAGI_SDIO_POOL_TAG);
        fdo->TxDrainBuf = NULL;
    }
}

static NTSTATUS MagiSdioDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_CHILD_LIST_CONFIG        childCfg;
    WDF_OBJECT_ATTRIBUTES        attrs;
    WDF_INTERRUPT_CONFIG         intCfg;
    WDF_WORKITEM_CONFIG          wiCfg;
    WDF_TIMER_CONFIG             tcfg;
    WDFDEVICE                    device;
    PMAGI_SDIO_FDO_CTX           fdo;
    ULONG                        i;
    NTSTATUS                     st;

    UNREFERENCED_PARAMETER(Driver);

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_BUS_EXTENDER);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware               = MagiSdioPrepareHardware;
    pnp.EvtDeviceReleaseHardware               = MagiSdioReleaseHardware;
    pnp.EvtDeviceD0Entry                       = MagiSdioD0Entry;
    pnp.EvtDeviceD0EntryPostInterruptsEnabled  = MagiSdioD0EntryPostInterruptsEnabled;
    pnp.EvtDeviceD0ExitPreInterruptsDisabled   = MagiSdioD0ExitPreInterruptsDisabled;
    pnp.EvtDeviceD0Exit                        = MagiSdioD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_CHILD_LIST_CONFIG_INIT(&childCfg, sizeof(MAGI_SDIO_CHILD_IDENT), MagiSdioEvtChildListCreateDevice);
    WdfFdoInitSetDefaultChildListConfig(DeviceInit, &childCfg, WDF_NO_OBJECT_ATTRIBUTES);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, MAGI_SDIO_FDO_CTX);
    attrs.EvtDestroyCallback = MagiSdioFdoDestroy;
    st = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    fdo             = MagiSdioGetFdoCtx(device);
    fdo->Device     = device;
    fdo->SdioVid    = SKW6621S_SDIO_VENDOR_ID;
    fdo->SdioPid    = SKW6621S_SDIO_DEVICE_ID;
    /* Locally administered unicast MAC for bring-up (02:4D:41:47:49:01 = "MAGI"). */
    fdo->MacAddr[0] = 0x02u;
    fdo->MacAddr[1] = 0x4Du;
    fdo->MacAddr[2] = 0x41u;
    fdo->MacAddr[3] = 0x47u;
    fdo->MacAddr[4] = 0x49u;
    fdo->MacAddr[5] = 0x01u;

    KeInitializeMutex(&fdo->BusIoLock, 0u);
    KeInitializeMutex(&fdo->PortRegLock, 0u);
    KeInitializeMutex(&fdo->RxWorkLock, 0u);
    KeInitializeMutex(&fdo->TxWorkLock, 0u);
    KeInitializeSpinLock(&fdo->PortLock);

    for (i = 0u; i < MAGI_SDIO_MAX_PORTS; i++) {
        ExInitializeRundownProtection(&fdo->Ports[i].Rundown);
    }

    fdo->TxRing     = (PMAGI_SDIO_TX_RING)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MAGI_SDIO_TX_RING), MAGI_SDIO_POOL_TAG);
    fdo->TxFrameBuf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, MAGI_SDIO_MAX_FRAME_BYTES, MAGI_SDIO_POOL_TAG);
    fdo->RxFrameBuf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, MAGI_SDIO_MAX_FRAME_BYTES, MAGI_SDIO_POOL_TAG);
    fdo->TxDrainBuf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, MAGI_SDIO_MAX_PACKET_BYTES, MAGI_SDIO_POOL_TAG);
    if (!fdo->TxRing || !fdo->TxFrameBuf || !fdo->RxFrameBuf || !fdo->TxDrainBuf) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WDF_INTERRUPT_CONFIG_INIT(&intCfg, MagiSdioEvtInterruptIsr, MagiSdioEvtInterruptDpc);
    intCfg.EvtInterruptEnable  = MagiSdioEvtInterruptEnable;
    intCfg.EvtInterruptDisable = MagiSdioEvtInterruptDisable;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    st = WdfInterruptCreate(device, &intCfg, &attrs, &fdo->Interrupt);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_WORKITEM_CONFIG_INIT(&wiCfg, MagiSdioRxWorkItem);
    wiCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    st = WdfWorkItemCreate(&wiCfg, &attrs, &fdo->RxWorkItem);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_WORKITEM_CONFIG_INIT(&wiCfg, MagiSdioTxWorkItem);
    wiCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    st = WdfWorkItemCreate(&wiCfg, &attrs, &fdo->TxWorkItem);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_TIMER_CONFIG_INIT_PERIODIC(&tcfg, MagiSdioRxPollTimer, 10u);
    tcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    return WdfTimerCreate(&tcfg, &attrs, &fdo->RxPollTimer);
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    KeInitializeSpinLock(&g_MagiSdioRamoopsLock);
    WDF_DRIVER_CONFIG_INIT(&cfg, MagiSdioDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
