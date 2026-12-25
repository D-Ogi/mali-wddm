/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 KMDF 1.33 Shared SDIO Bus Driver (magisdio.sys) for SeekWave
 * SWT6621S Wi-Fi 6 + Bluetooth 5.x on Rockchip RK3562 DW-MSHC SDIO (0xFF890000,
 * GSIV 89, ACPI\RKCP6621).
 *
 * Owns DW-MSHC MMIO, GSIV 89, RK3562 PERICRU/GPIO1_IOC/GPIO0 power-on, SWT6621S
 * firmware download (IRAM/DRAM/optional NV), CP service ref-counting, and CMD52/CMD53
 * logical-port mux/demux. Enumerates two dynamic child PDOs:
 *   - MAGISDIO\SKW6621_WIFI (ports 6, 7, 8; service 0)
 *   - MAGISDIO\SKW6621_BT   (ports 2, 3, 4, 5; service 1)
 */

#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata"
#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>

#include "magisdio.h"

#define MAGI_SDIO_POOL_TAG          ((ULONG)'DSGM')
#define MAGI_SDIO_TX_RING_SLOTS     16u
#define MAGI_SDIO_CHILD_WIFI        0u
#define MAGI_SDIO_CHILD_BT          1u
#define MAGI_SDIO_MS_TO_100NS(ms)   ((ULONGLONG)(ms) * 10000ULL)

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
    KMUTEX                SvcOpLock;
    KMUTEX                RxWorkLock;
    KMUTEX                TxWorkLock;
    KEVENT                BusStopEvent;
    KEVENT                ServiceReadyEvent[MagiSdioServiceCount];
    ULONG                 ServiceReadySeq[MagiSdioServiceCount];
    ULONG                 BusPowerEpoch;
    KSPIN_LOCK            PortLock;
    WDFWORKITEM           RxWorkItem;
    WDFWORKITEM           TxWorkItem;
    WDFTIMER              RxPollTimer;
    volatile LONG         BusActive;
    volatile LONG         InterruptConnected;
    volatile LONG         InterruptEnabled;
    volatile LONG         SdioMmioReady;
    volatile UCHAR *      SdioBase;
    SIZE_T                SdioLen;
    volatile UCHAR *      Gpio0Base;
    SIZE_T                Gpio0Len;
    volatile UCHAR *      PeriCruBase;
    SIZE_T                PeriCruLen;
    volatile UCHAR *      Gpio1IocBase;
    SIZE_T                Gpio1IocLen;
    volatile UCHAR *      Gpio0IocBase;
    SIZE_T                Gpio0IocLen;
    volatile MAGI_SDIO_PRAM * RamoopsBase;
    BOOLEAN               IsRk3562Hw;
    BOOLEAN               HasInterruptResource;
    BOOLEAN               NeedHardwareReinit;
    BOOLEAN               BootRxPending;
    BOOLEAN               PendingIntExtAck;
    UCHAR                 PendingAckCpSeq;
    BOOLEAN               HasPendingAckCpSeq;
    volatile LONG         PendingSvcRestartMask;
    BOOLEAN               SdioDetected;
    BOOLEAN               FirmwareLoaded;
    volatile LONG         CpReady;
    BOOLEAN               ChildrenEnumerated;
    volatile LONG         RxIrqPending;
    ULONG                 RxNextPktNum;
    ULONG                 ExtIrqPollDiv;
    ULONGLONG             RxBackoffUntil;
    BOOLEAN               RxWorkActive;
    ULONG                 ConsecutiveEmptyDat1;
    volatile LONG         RxDecodeErrCount;
    volatile LONG         TxAsyncErrCount;
    UCHAR                 LastCpIrqSeq;
    UCHAR                 CpGpioCfg;
    BOOLEAN               HasCpIrqSeq;
    ULONG                 BootReadyMs;
    ULONG                 DiagChipIdW0;
    ULONG                 DiagBootTmoPseg;
    ULONG                 DiagBootTmoRint;
    ULONG                 DiagBootPreRint;
    ULONG                 DiagBootGpio0Ext;
    ULONG                 DiagCpAonTick0;
    ULONG                 DiagCpAonTick1;
    ULONG                 DiagCpBootTrace0;
    ULONG                 DiagCpMainStage;
    ULONG                 DiagDramBytes;
    ULONG                 DiagIramBytes;
    USHORT                SdioVid;
    USHORT                SdioPid;
    ULONG                 VerId;
    ULONG                 LastCmdRintsts;
    ULONG                 ClockKhz;
    UCHAR                 BusWidth;
    UCHAR                 MacAddr[6];
    magisdio_svc_state_t  SvcState;
    MAGI_SDIO_PORT_SLOT   Ports[MAGI_SDIO_MAX_PORTS];
    PMAGI_SDIO_TX_RING    TxRing;
    PUCHAR                TxFrameBuf;
    PUCHAR                RxFrameBuf;
    PUCHAR                TxDrainBuf;
    PUCHAR                FwDramBuf;
    ULONG                 FwDramLen;
    ULONG                 FwDramPadded;
    PUCHAR                FwIramBuf;
    ULONG                 FwIramLen;
    ULONG                 FwIramPadded;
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

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD MagiSdioDeviceAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE MagiSdioPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE MagiSdioReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY MagiSdioD0Entry;
static EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED MagiSdioD0EntryPostInterruptsEnabled;
static EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED MagiSdioD0ExitPreInterruptsDisabled;
static EVT_WDF_DEVICE_D0_EXIT MagiSdioD0Exit;
static EVT_WDF_OBJECT_CONTEXT_DESTROY MagiSdioFdoDestroy;
static EVT_WDF_CHILD_LIST_CREATE_DEVICE MagiSdioEvtChildListCreateDevice;
static EVT_WDF_INTERRUPT_ISR MagiSdioEvtInterruptIsr;
static EVT_WDF_INTERRUPT_DPC MagiSdioEvtInterruptDpc;
static EVT_WDF_INTERRUPT_ENABLE MagiSdioEvtInterruptEnable;
static EVT_WDF_INTERRUPT_DISABLE MagiSdioEvtInterruptDisable;
static EVT_WDF_WORKITEM MagiSdioRxWorkItem;
static EVT_WDF_WORKITEM MagiSdioTxWorkItem;
static EVT_WDF_TIMER MagiSdioRxPollTimer;

/* Acquire/release a KMUTEX inside a critical region so normal kernel APCs cannot suspend
 * an arbitrary caller thread while holding SvcOpLock/BusIoLock/PortRegLock/RxWorkLock/TxWorkLock. */
_IRQL_requires_max_(APC_LEVEL)
_Acquires_lock_(_Global_critical_region_)
_Acquires_lock_(*Lock)
static VOID SdioLockMutex(_Inout_ PKMUTEX Lock)
{
    KeEnterCriticalRegion();
    (VOID)KeWaitForSingleObject(Lock, Executive, KernelMode, FALSE, NULL);
    _Analysis_assume_lock_acquired_(*Lock);
}

_IRQL_requires_max_(APC_LEVEL)
_Requires_lock_held_(*Lock)
_Requires_lock_held_(_Global_critical_region_)
_Releases_lock_(*Lock)
_Releases_lock_(_Global_critical_region_)
static VOID SdioUnlockMutex(_Inout_ PKMUTEX Lock)
{
    KeReleaseMutex(Lock, FALSE);
    _Analysis_assume_lock_released_(*Lock);
    KeLeaveCriticalRegion();
}

static __inline ULONGLONG SdioQueryInterruptTimePrecise(VOID)
{
    ULONG64 qpc = 0ULL;
    return KeQueryInterruptTimePrecise(&qpc);
}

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
    volatile MAGI_SDIO_PRAM * buf;
    KIRQL oldIrql;
    SIZE_T i;

    if (!Fdo || !Fdo->IsRk3562Hw || !Msg || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }
    KeAcquireSpinLock(&g_MagiSdioRamoopsLock, &oldIrql);
    buf = Fdo->RamoopsBase;
    if (buf) {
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
    ULONG bit;
    ULONG mask;
    ULONG ddrOff;
    ULONG drOff;
    if (!Fdo->Gpio0Base || Pin >= 32u) {
        return;
    }
    bit    = 1u << (Pin & 15u);
    mask   = bit << 16;
    ddrOff = (Pin >= 16u) ? RK_GPIO_DDR_H : RK_GPIO_DDR_L;
    drOff  = (Pin >= 16u) ? RK_GPIO_DR_H  : RK_GPIO_DR_L;
    /* Drive output data register BEFORE enabling output direction to avoid transient pin glitches. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0Base + drOff), mask | (High ? bit : 0u));
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0Base + ddrOff), mask | bit);
}

static VOID SdioSetGpio0Input(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_ ULONG Pin)
{
    ULONG bit;
    ULONG mask;
    ULONG ddrOff;
    if (!Fdo->Gpio0Base || Pin >= 32u) {
        return;
    }
    bit    = 1u << (Pin & 15u);
    mask   = bit << 16;
    ddrOff = (Pin >= 16u) ? RK_GPIO_DDR_H : RK_GPIO_DDR_L;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0Base + ddrOff), mask);
}

static BOOLEAN SdioReadGpio0(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_ ULONG Pin)
{
    ULONG extVal;
    if (!Fdo->Gpio0Base || Pin >= 32u) {
        return FALSE;
    }
    extVal = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0Base + RK_GPIO_EXT_PORT));
    if (extVal == 0xFFFFFFFFu) {
        return FALSE;
    }
    return ((extVal & (1u << Pin)) != 0u) ? TRUE : FALSE;
}

static BOOLEAN DwMmcWaitReadyLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_ BOOLEAN WaitDataBusy)
{
    ULONG     i;
    ULONG     reg;
    ULONGLONG deadline;
    if (!Fdo->SdioBase) {
        return FALSE;
    }
    for (i = 0u; i < 50u; i++) {
        reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
        if (reg == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((reg & DWMMC_CMD_START) == 0u) {
            break;
        }
        KeStallExecutionProcessor(1u);
    }
    reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
    if (reg == 0xFFFFFFFFu) {
        return FALSE;
    }
    if ((reg & DWMMC_CMD_START) != 0u) {
        deadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(50u);
        while (KeQueryInterruptTime() < deadline) {
            SdioSleepMs(1u);
            reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
            if (reg == 0xFFFFFFFFu) {
                return FALSE;
            }
            if ((reg & DWMMC_CMD_START) == 0u) {
                break;
            }
        }
        reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
        if (reg == 0xFFFFFFFFu || (reg & DWMMC_CMD_START) != 0u) {
            return FALSE;
        }
    }
    if (!WaitDataBusy) {
        return TRUE;
    }
    for (i = 0u; i < 50u; i++) {
        reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS));
        if (reg == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((reg & DWMMC_STATUS_DATA_BUSY) == 0u) {
            return TRUE;
        }
        KeStallExecutionProcessor(1u);
    }
    deadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(100u);
    while (KeQueryInterruptTime() < deadline) {
        SdioSleepMs(1u);
        reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS));
        if (reg == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((reg & DWMMC_STATUS_DATA_BUSY) == 0u) {
            return TRUE;
        }
    }
    reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS));
    return (reg != 0xFFFFFFFFu && (reg & DWMMC_STATUS_DATA_BUSY) == 0u) ? TRUE : FALSE;
}

static BOOLEAN DwMmcUpdateClockLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    ULONG     i;
    ULONG     reg;
    ULONGLONG deadline;
    if (!DwMmcWaitReadyLocked(Fdo, TRUE)) {
        return FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMDARG), 0u);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD),
        DWMMC_CMD_START | DWMMC_CMD_UPD_CLK | DWMMC_CMD_WAIT_PRV);
    for (i = 0u; i < 50u; i++) {
        reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
        if (reg == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((reg & DWMMC_CMD_START) == 0u) {
            return TRUE;
        }
        KeStallExecutionProcessor(1u);
    }
    deadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(50u);
    while (KeQueryInterruptTime() < deadline) {
        SdioSleepMs(1u);
        reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
        if (reg == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((reg & DWMMC_CMD_START) == 0u) {
            return TRUE;
        }
    }
    reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
    return (reg != 0xFFFFFFFFu && (reg & DWMMC_CMD_START) == 0u) ? TRUE : FALSE;
}

static BOOLEAN DwMmcResetCtrlLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_ ULONG ResetMask);
static BOOLEAN DwMmcUpdateClockNoWaitPrvLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo);

_Success_(return != FALSE)
static BOOLEAN DwMmcSendCmdLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ ULONG CmdReg,
    _In_ ULONG Arg,
    _Out_opt_ ULONG * Resp0)
{
    ULONG     i;
    ULONG     st;
    ULONGLONG deadline;
    BOOLEAN   waitPrv = ((CmdReg & DWMMC_CMD_WAIT_PRV) != 0u) ? TRUE : FALSE;
    if (!Fdo->SdioBase) {
        return FALSE;
    }
    Fdo->LastCmdRintsts = 0u;
    if (!DwMmcWaitReadyLocked(Fdo, waitPrv)) {
        Fdo->LastCmdRintsts = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
        goto cmd_fail;
    }
    /* Preserve SDIO card interrupt status bit (BIT16) while clearing command status bits. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMDARG), Arg);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD), CmdReg | DWMMC_CMD_START | DWMMC_CMD_USE_HOLD);

    for (i = 0u; i < 25u; i++) {
        st = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
        if (st == 0xFFFFFFFFu) {
            Fdo->LastCmdRintsts = st;
            return FALSE;
        }
        if ((st & DWMMC_INT_ERR_MASK) != 0u) {
            Fdo->LastCmdRintsts = st;
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), st & ~DWMMC_INT_SDIO);
            goto cmd_fail;
        }
        if ((st & DWMMC_INT_CD) != 0u) {
            if (Resp0) {
                *Resp0 = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
            }
            return TRUE;
        }
        KeStallExecutionProcessor(2u);
    }
    deadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(100u);
    while (KeQueryInterruptTime() < deadline) {
        SdioSleepMs(1u);
        st = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
        if (st == 0xFFFFFFFFu) {
            Fdo->LastCmdRintsts = st;
            return FALSE;
        }
        if ((st & DWMMC_INT_ERR_MASK) != 0u) {
            Fdo->LastCmdRintsts = st;
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), st & ~DWMMC_INT_SDIO);
            goto cmd_fail;
        }
        if ((st & DWMMC_INT_CD) != 0u) {
            if (Resp0) {
                *Resp0 = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
            }
            return TRUE;
        }
    }
    st = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
    Fdo->LastCmdRintsts = st;
    if (st != 0xFFFFFFFFu && (st & DWMMC_INT_ERR_MASK) == 0u && (st & DWMMC_INT_CD) != 0u) {
        if (Resp0) {
            *Resp0 = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
        }
        return TRUE;
    }

cmd_fail:
    /* Recover wedged DW-MSHC command FSM (e.g., HLE or timeout with CMD_START latched). */
    if (Fdo->SdioBase) {
        ULONG cmdReg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
        if (cmdReg != 0xFFFFFFFFu && (cmdReg & DWMMC_CMD_START) != 0u) {
            (VOID)DwMmcResetCtrlLocked(Fdo, 0x01u);
            (VOID)DwMmcUpdateClockNoWaitPrvLocked(Fdo);
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
        }
    }
    return FALSE;
}

_Success_(return != FALSE)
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
    if (!DwMmcSendCmdLocked(Fdo, 52u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC | DWMMC_CMD_WAIT_PRV, arg, &resp)) {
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

static BOOLEAN DwMmcResetCtrlLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_ ULONG ResetMask)
{
    ULONG guard;
    ULONG ctrl;

    if (!Fdo->SdioBase) {
        return FALSE;
    }
    if (Fdo->Interrupt &&
        InterlockedCompareExchange(&Fdo->InterruptConnected, 1, 1) != 0 &&
        InterlockedCompareExchange(&Fdo->InterruptEnabled, 1, 1) != 0) {
        WdfInterruptAcquireLock(Fdo->Interrupt);
        ctrl = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL));
        if (ctrl != 0xFFFFFFFFu) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL), ctrl | ResetMask);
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
        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL), ctrl | ResetMask);
    }
    for (guard = 0u; guard < 50u; guard++) {
        ULONG reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL));
        if (reg == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((reg & ResetMask) == 0u) {
            return TRUE;
        }
        KeStallExecutionProcessor(1u);
    }
    {
        ULONGLONG deadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(20u);
        ULONG     reg;
        while (KeQueryInterruptTime() < deadline) {
            SdioSleepMs(1u);
            reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL));
            if (reg == 0xFFFFFFFFu) {
                return FALSE;
            }
            if ((reg & ResetMask) == 0u) {
                return TRUE;
            }
        }
        reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL));
        return (reg != 0xFFFFFFFFu && (reg & ResetMask) == 0u) ? TRUE : FALSE;
    }
}

static BOOLEAN DwMmcResetFifoLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    return DwMmcResetCtrlLocked(Fdo, 0x02u);
}

/* Resync CIU clock registers without DWMMC_CMD_WAIT_PRV (safe after controller reset / stuck DAT0). */
static BOOLEAN DwMmcUpdateClockNoWaitPrvLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    ULONG     i;
    ULONG     reg;
    ULONGLONG deadline;
    if (!Fdo->SdioBase) {
        return FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMDARG), 0u);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD),
        DWMMC_CMD_START | DWMMC_CMD_UPD_CLK);
    for (i = 0u; i < 50u; i++) {
        reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
        if (reg == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((reg & DWMMC_CMD_START) == 0u) {
            return TRUE;
        }
        KeStallExecutionProcessor(1u);
    }
    deadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(50u);
    while (KeQueryInterruptTime() < deadline) {
        SdioSleepMs(1u);
        reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
        if (reg == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((reg & DWMMC_CMD_START) == 0u) {
            return TRUE;
        }
    }
    reg = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD));
    return (reg != 0xFFFFFFFFu && (reg & DWMMC_CMD_START) == 0u) ? TRUE : FALSE;
}

/* Recover DW-MSHC controller/FIFO and abort an active SDIO function data phase after CMD53 failure. */
static VOID SdioAbortFnLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_ UCHAR Fn)
{
    ULONG resp = 0u;
    if (!Fdo->SdioBase ||
        READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS)) == 0xFFFFFFFFu) {
        return;
    }
    if (!DwMmcResetCtrlLocked(Fdo, 0x03u)) { /* controller + FIFO reset */
        return;
    }
    if (!DwMmcUpdateClockNoWaitPrvLocked(Fdo)) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
    if (Fn >= 1u && Fn <= 7u) {
        ULONG arg = magisdio_cmd52_arg(true, 0u, false, SKW_FN0_CCCR_IO_ABORT_REG, Fn);
        /* Omit DWMMC_CMD_WAIT_PRV so IO_ABORT can terminate a stuck card data phase. */
        (VOID)DwMmcSendCmdLocked(Fdo, 52u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC, arg, &resp);
    }
    (VOID)DwMmcResetFifoLocked(Fdo);
}

static BOOLEAN SdioCmd53WriteLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ UCHAR Fn,
    _In_ ULONG RegAddr,
    _In_reads_bytes_(TotalBytes) const UCHAR * Buf,
    _In_ ULONG TotalBytes,
    _In_ BOOLEAN BlockMode,
    _In_ BOOLEAN IncrAddr)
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
        if ((TotalBytes % MAGI_SDIO_BLOCK_BYTES) != 0u || TotalBytes > (511u * MAGI_SDIO_BLOCK_BYTES)) {
            return FALSE;
        }
        count = (USHORT)(TotalBytes / MAGI_SDIO_BLOCK_BYTES);
    } else {
        if (TotalBytes > MAGI_SDIO_BLOCK_BYTES) {
            return FALSE;
        }
        count = (USHORT)(TotalBytes & 0x1FFu);
    }

    if (!DwMmcWaitReadyLocked(Fdo, TRUE) || !DwMmcResetFifoLocked(Fdo)) {
        if (READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS)) != 0xFFFFFFFFu) {
            goto abort_fail;
        }
        return FALSE;
    }

    totalWords = TotalBytes / 4u;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_BLKSIZ), BlockMode ? MAGI_SDIO_BLOCK_BYTES : TotalBytes);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_BYTCNT), TotalBytes);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);

    arg = magisdio_cmd53_arg(true, Fn, BlockMode ? true : false, IncrAddr ? true : false, RegAddr, count);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMDARG), arg);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD),
        53u | DWMMC_CMD_START | DWMMC_CMD_USE_HOLD | DWMMC_CMD_WAIT_PRV |
        DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC | DWMMC_CMD_DATA_EXP | DWMMC_CMD_WRITE);

    guard = 0u;
    {
        BOOLEAN   cdChecked = FALSE;
        ULONGLONG xferDeadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(1000u);
        ULONGLONG fifoDeadline = 0ULL;
        ULONGLONG dtoDeadline;
        while (w < totalWords) {
            ULONG st = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS));
            if (st == 0xFFFFFFFFu) {
                return FALSE;
            }
            if (!cdChecked) {
                ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                if (ints == 0xFFFFFFFFu) {
                    return FALSE;
                }
                if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
                    goto abort_fail;
                }
                if ((ints & DWMMC_INT_CD) != 0u) {
                    ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                    cdChecked = TRUE;
                    if (resp == 0xFFFFFFFFu) {
                        return FALSE;
                    }
                    if ((resp & 0xCB00u) != 0u) {
                        goto abort_fail;
                    }
                }
            }
            if ((st & (1u << 3)) == 0u) { /* FIFO not full */
                ULONG val;
                RtlCopyMemory(&val, Buf + (w * 4u), sizeof(val));
                WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_DATA), val);
                w++;
                guard        = 0u;
                fifoDeadline = 0ULL;
                if ((w & 63u) == 0u && KeQueryInterruptTime() >= xferDeadline) {
                    goto abort_fail;
                }
            } else {
                ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                if (ints == 0xFFFFFFFFu) {
                    return FALSE;
                }
                if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
                    goto abort_fail;
                }
                guard++;
                if (guard <= 40u) {
                    KeStallExecutionProcessor(1u);
                } else {
                    ULONGLONG now = KeQueryInterruptTime();
                    if (now >= xferDeadline) {
                        goto abort_fail;
                    }
                    if (fifoDeadline == 0ULL) {
                        fifoDeadline = now + MAGI_SDIO_MS_TO_100NS(250u);
                    } else if (now >= fifoDeadline) {
                        goto abort_fail;
                    }
                    SdioSleepMs(1u);
                }
            }
        }

        for (guard = 0u; guard < 25u; guard++) {
            ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
            if (ints == 0xFFFFFFFFu) {
                return FALSE;
            }
            if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
                goto abort_fail;
            }
            if (!cdChecked && (ints & DWMMC_INT_CD) != 0u) {
                ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                cdChecked = TRUE;
                if (resp == 0xFFFFFFFFu) {
                    return FALSE;
                }
                if ((resp & 0xCB00u) != 0u) {
                    goto abort_fail;
                }
            }
            if ((ints & DWMMC_INT_DTO) != 0u) {
                ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                if (resp == 0xFFFFFFFFu) {
                    return FALSE;
                }
                WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
                if ((resp & 0xCB00u) == 0u) {
                    return TRUE;
                }
                goto abort_fail;
            }
            KeStallExecutionProcessor(2u);
        }
        dtoDeadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(250u);
        while (KeQueryInterruptTime() < dtoDeadline) {
            ULONG ints;
            SdioSleepMs(1u);
            ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
            if (ints == 0xFFFFFFFFu) {
                return FALSE;
            }
            if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
                goto abort_fail;
            }
            if (!cdChecked && (ints & DWMMC_INT_CD) != 0u) {
                ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                cdChecked = TRUE;
                if (resp == 0xFFFFFFFFu) {
                    return FALSE;
                }
                if ((resp & 0xCB00u) != 0u) {
                    goto abort_fail;
                }
            }
            if ((ints & DWMMC_INT_DTO) != 0u) {
                ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                if (resp == 0xFFFFFFFFu) {
                    return FALSE;
                }
                WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
                if ((resp & 0xCB00u) == 0u) {
                    return TRUE;
                }
                goto abort_fail;
            }
        }
        {
            ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
            if (ints == 0xFFFFFFFFu) {
                return FALSE;
            }
            if ((ints & DWMMC_INT_ERR_MASK) == 0u && (ints & DWMMC_INT_DTO) != 0u) {
                ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                if (resp == 0xFFFFFFFFu) {
                    return FALSE;
                }
                WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
                if ((resp & 0xCB00u) == 0u) {
                    return TRUE;
                }
            }
        }
    }

abort_fail:
    SdioAbortFnLocked(Fdo, Fn);
    return FALSE;
}

_Success_(return != FALSE)
static BOOLEAN SdioCmd53ReadLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ UCHAR Fn,
    _In_ ULONG RegAddr,
    _Out_writes_bytes_(TotalBytes) UCHAR * Buf,
    _In_ ULONG TotalBytes,
    _In_ BOOLEAN BlockMode,
    _In_ BOOLEAN IncrAddr)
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
        if ((TotalBytes % MAGI_SDIO_BLOCK_BYTES) != 0u || TotalBytes > (511u * MAGI_SDIO_BLOCK_BYTES)) {
            return FALSE;
        }
        count = (USHORT)(TotalBytes / MAGI_SDIO_BLOCK_BYTES);
    } else {
        if (TotalBytes > MAGI_SDIO_BLOCK_BYTES) {
            return FALSE;
        }
        count = (USHORT)(TotalBytes & 0x1FFu);
    }

    if (!DwMmcWaitReadyLocked(Fdo, TRUE) || !DwMmcResetFifoLocked(Fdo)) {
        if (READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS)) != 0xFFFFFFFFu) {
            goto abort_fail;
        }
        return FALSE;
    }

    totalWords = TotalBytes / 4u;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_BLKSIZ), BlockMode ? MAGI_SDIO_BLOCK_BYTES : TotalBytes);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_BYTCNT), TotalBytes);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);

    arg = magisdio_cmd53_arg(false, Fn, BlockMode ? true : false, IncrAddr ? true : false, RegAddr, count);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CMDARG), arg);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Fdo->SdioBase + DWMMC_CMD),
        53u | DWMMC_CMD_START | DWMMC_CMD_USE_HOLD | DWMMC_CMD_WAIT_PRV |
        DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC | DWMMC_CMD_DATA_EXP);

    guard = 0u;
    {
        BOOLEAN   cdChecked = FALSE;
        ULONGLONG xferDeadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(1000u);
        ULONGLONG fifoDeadline = 0ULL;
        ULONGLONG dtoDeadline;
        while (w < totalWords) {
            ULONG st = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS));
            if (st == 0xFFFFFFFFu) {
                return FALSE;
            }
            if (!cdChecked) {
                ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                if (ints == 0xFFFFFFFFu) {
                    return FALSE;
                }
                if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
                    goto abort_fail;
                }
                if ((ints & DWMMC_INT_CD) != 0u) {
                    ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                    cdChecked = TRUE;
                    if (resp == 0xFFFFFFFFu) {
                        return FALSE;
                    }
                    if ((resp & 0xCB00u) != 0u) {
                        goto abort_fail;
                    }
                }
            }
            if ((st & (1u << 2)) == 0u) { /* FIFO not empty */
                ULONG val = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_DATA));
                RtlCopyMemory(Buf + (w * 4u), &val, sizeof(val));
                w++;
                guard        = 0u;
                fifoDeadline = 0ULL;
                if ((w & 63u) == 0u && KeQueryInterruptTime() >= xferDeadline) {
                    goto abort_fail;
                }
            } else {
                ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                if (ints == 0xFFFFFFFFu) {
                    return FALSE;
                }
                if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
                    goto abort_fail;
                }
                guard++;
                if (guard <= 40u) {
                    KeStallExecutionProcessor(1u);
                } else {
                    ULONGLONG now = KeQueryInterruptTime();
                    if (now >= xferDeadline) {
                        goto abort_fail;
                    }
                    if (fifoDeadline == 0ULL) {
                        fifoDeadline = now + MAGI_SDIO_MS_TO_100NS(250u);
                    } else if (now >= fifoDeadline) {
                        goto abort_fail;
                    }
                    SdioSleepMs(1u);
                }
            }
        }

        for (guard = 0u; guard < 25u; guard++) {
            ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
            if (ints == 0xFFFFFFFFu) {
                return FALSE;
            }
            if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
                goto abort_fail;
            }
            if (!cdChecked && (ints & DWMMC_INT_CD) != 0u) {
                ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                cdChecked = TRUE;
                if (resp == 0xFFFFFFFFu) {
                    return FALSE;
                }
                if ((resp & 0xCB00u) != 0u) {
                    goto abort_fail;
                }
            }
            if ((ints & DWMMC_INT_DTO) != 0u) {
                ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                if (resp == 0xFFFFFFFFu) {
                    return FALSE;
                }
                WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
                if ((resp & 0xCB00u) == 0u) {
                    return TRUE;
                }
                goto abort_fail;
            }
            KeStallExecutionProcessor(2u);
        }
        dtoDeadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(250u);
        while (KeQueryInterruptTime() < dtoDeadline) {
            ULONG ints;
            SdioSleepMs(1u);
            ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
            if (ints == 0xFFFFFFFFu) {
                return FALSE;
            }
            if ((ints & DWMMC_INT_ERR_MASK) != 0u) {
                goto abort_fail;
            }
            if (!cdChecked && (ints & DWMMC_INT_CD) != 0u) {
                ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                cdChecked = TRUE;
                if (resp == 0xFFFFFFFFu) {
                    return FALSE;
                }
                if ((resp & 0xCB00u) != 0u) {
                    goto abort_fail;
                }
            }
            if ((ints & DWMMC_INT_DTO) != 0u) {
                ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                if (resp == 0xFFFFFFFFu) {
                    return FALSE;
                }
                WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
                if ((resp & 0xCB00u) == 0u) {
                    return TRUE;
                }
                goto abort_fail;
            }
        }
        {
            ULONG ints = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
            if (ints == 0xFFFFFFFFu) {
                return FALSE;
            }
            if ((ints & DWMMC_INT_ERR_MASK) == 0u && (ints & DWMMC_INT_DTO) != 0u) {
                ULONG resp = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RESP0));
                if (resp == 0xFFFFFFFFu) {
                    return FALSE;
                }
                WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), ~DWMMC_INT_SDIO);
                if ((resp & 0xCB00u) == 0u) {
                    return TRUE;
                }
            }
        }
    }

abort_fail:
    SdioAbortFnLocked(Fdo, Fn);
    return FALSE;
}

static BOOLEAN SkwSetSramAddressLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_ ULONG Addr)
{
    return SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_SRAM_ADDR0_REG, (UCHAR)(Addr & 0xFFu), NULL) &&
           SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_SRAM_ADDR1_REG, (UCHAR)((Addr >> 8) & 0xFFu), NULL) &&
           SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_SRAM_ADDR2_REG, (UCHAR)((Addr >> 16) & 0xFFu), NULL) &&
           SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_SRAM_ADDR3_REG, (UCHAR)((Addr >> 24) & 0xFFu), NULL);
}

_Success_(return != FALSE)
static BOOLEAN SkwSramReadLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ ULONG Addr,
    _Out_writes_bytes_(Len) UCHAR * Buf,
    _In_ ULONG Len)
{
    ULONG off = 0u;

    if (!Buf || !magisdio_sram_range_valid(Addr, Len)) {
        return FALSE;
    }
    /* SV6160LITE AHB Direct-Transfer port (Fn1 0x000F) auto-increments the target address
     * from Fn0 0x015C..0x015F: 1-block CMD53 for 512 B chunks, byte-mode for < 512 B tail. */
    if (!SkwSetSramAddressLocked(Fdo, Addr)) {
        return FALSE;
    }
    while (off < Len) {
        ULONG   chunk     = magisdio_sram_next_chunk(Len, off);
        BOOLEAN blockMode = (chunk == MAGI_SDIO_BLOCK_BYTES) ? TRUE : FALSE;
        if (chunk == 0u ||
            !SdioCmd53ReadLocked(Fdo, 1u, SKW_FN1_SRAM_FIFO_REG, Buf + off, chunk, blockMode, TRUE)) {
            return FALSE;
        }
        off += chunk;
    }
    return TRUE;
}

static BOOLEAN SkwSramWriteLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ ULONG Addr,
    _In_reads_bytes_(Len) const UCHAR * Buf,
    _In_ ULONG Len)
{
    ULONG off = 0u;

    if (!Buf || !magisdio_sram_range_valid(Addr, Len)) {
        return FALSE;
    }
    /* SV6160LITE AHB Direct-Transfer port (Fn1 0x000F): 1-block CMD53 for 512 B chunks,
     * byte-mode CMD53 for < 512 B tail (matches SV6160LITE SDIO DT framing). */
    if (!SkwSetSramAddressLocked(Fdo, Addr)) {
        return FALSE;
    }
    while (off < Len) {
        ULONG   chunk     = magisdio_sram_next_chunk(Len, off);
        BOOLEAN blockMode = (chunk == MAGI_SDIO_BLOCK_BYTES) ? TRUE : FALSE;
        if (chunk == 0u ||
            !SdioCmd53WriteLocked(Fdo, 1u, SKW_FN1_SRAM_FIFO_REG, Buf + off, chunk, blockMode, TRUE)) {
            return FALSE;
        }
        off += chunk;
    }
    return TRUE;
}

static BOOLEAN SkwVerifyChipIdLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    UCHAR chipId[16];

    /* Cold boot reads the 16-byte chip ID at 0x40000000 via AHB DT read and does NOT
     * touch 0x40100000/0x40108000 (those SMEM dump registers are only for post-assert dumps). */
    RtlZeroMemory(chipId, sizeof(chipId));
    if (!SkwSramReadLocked(Fdo, SKW_SRAM_CHIP_ID_ADDR, chipId, sizeof(chipId))) {
        SdioRamoopsLog(Fdo, "MAGISDIO: CHIP ID read fail\n");
        return FALSE;
    }
    {
        ULONG word0 = 0u;
        RtlCopyMemory(&word0, chipId, sizeof(word0));
        Fdo->DiagChipIdW0 = word0;
        if (!magisdio_validate_chip_id(chipId, (uint32_t)sizeof(chipId))) {
            SdioLogHex32(Fdo, "MAGISDIO: CHIP ID invalid w0=", word0);
            return FALSE;
        }
    }
    {
        char msg[48];
        ULONG i;
        ULONG n = 0u;
        const char pfx[] = "MAGISDIO: CHIP=";
        for (i = 0u; pfx[i] != '\0' && n < (sizeof(msg) - 2u); i++) {
            msg[n++] = pfx[i];
        }
        for (i = 0u; i < sizeof(chipId) && n < (sizeof(msg) - 2u); i++) {
            if (chipId[i] < 0x20u || chipId[i] > 0x7Eu) {
                break;
            }
            msg[n++] = (char)chipId[i];
        }
        msg[n++] = '\n';
        msg[n]   = '\0';
        SdioRamoopsLog(Fdo, msg);
    }
    return TRUE;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static VOID MagiSdioHandleLoopcheck(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_reads_bytes_(Length) const UCHAR * Payload,
    _In_ ULONG Length,
    _In_reads_opt_(MagiSdioServiceCount) const ULONG * SnapReadySeq);

/* Caller MUST hold Fdo->PortLock (DISPATCH_LEVEL). */
_IRQL_requires_(DISPATCH_LEVEL)
_Requires_lock_held_(Fdo->PortLock)
static VOID MagiSdioResetServiceReadyLocked(_Inout_ PMAGI_SDIO_FDO_CTX Fdo, _In_ MAGI_SDIO_SERVICE Service)
{
    ULONG idx = (ULONG)Service;
    if (idx < (ULONG)MagiSdioServiceCount) {
        Fdo->ServiceReadySeq[idx]++;
        KeClearEvent(&Fdo->ServiceReadyEvent[idx]);
    }
}

/* Caller MUST hold Fdo->PortLock (DISPATCH_LEVEL). */
_IRQL_requires_(DISPATCH_LEVEL)
_Requires_lock_held_(Fdo->PortLock)
static VOID MagiSdioResetAllServiceReadyLocked(_Inout_ PMAGI_SDIO_FDO_CTX Fdo)
{
    ULONG idx;
    for (idx = 0u; idx < (ULONG)MagiSdioServiceCount; idx++) {
        Fdo->ServiceReadySeq[idx]++;
        KeClearEvent(&Fdo->ServiceReadyEvent[idx]);
    }
}

/* Wake pulse only in CP GPIO sleep modes (CpGpioCfg == 1 or 2, where GPIO0_C5 reports CP awake status
 * during wake handshake). Intentional no-op in in-band nosleep mode (CpGpioCfg == 0, Fn0 0x0167=1). */
_IRQL_requires_max_(APC_LEVEL)
static VOID SkwWakeCpIfAsleepLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    ULONG     ext;
    ULONG     wakeBit = (1u << SKW_WIFI_CP_WAKE_PIN);
    ULONGLONG deadline;

    if (!Fdo || !Fdo->IsRk3562Hw || !Fdo->Gpio0Base) {
        return;
    }
    if (Fdo->CpGpioCfg != 1u && Fdo->CpGpioCfg != 2u) {
        return;
    }
    ext = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0Base + RK_GPIO_EXT_PORT));
    if (ext == 0xFFFFFFFFu || (ext & wakeBit) != 0u) {
        return;
    }
    SdioSetGpio0(Fdo, SKW_WIFI_HOST_WAKE_PIN, FALSE);
    KeStallExecutionProcessor(50u);
    SdioSetGpio0(Fdo, SKW_WIFI_HOST_WAKE_PIN, TRUE);
    deadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(20u);
    for (;;) {
        ext = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0Base + RK_GPIO_EXT_PORT));
        if (ext == 0xFFFFFFFFu || (ext & wakeBit) != 0u) {
            break;
        }
        if (KeQueryInterruptTime() >= deadline) {
            break;
        }
        SdioSleepMs(1u);
    }
}

/* Load a firmware image from disk into NonPagedPool once in PrepareHardware (never in D0Entry). */
static BOOLEAN SkwCacheFirmwareBlob(
    _In_z_ PCWSTR Path,
    _Outptr_result_maybenull_ PUCHAR * OutBuf,
    _Out_ ULONG * OutLen,
    _Out_ ULONG * OutPadded)
{
    UNICODE_STRING            uPath;
    OBJECT_ATTRIBUTES         oa;
    IO_STATUS_BLOCK           iosb;
    HANDLE                    hFile = NULL;
    FILE_STANDARD_INFORMATION fsi;
    PUCHAR                    buf = NULL;
    NTSTATUS                  st;
    ULONG                     len = 0u;
    ULONG                     padded = 0u;
    BOOLEAN                   ok = FALSE;

    *OutBuf    = NULL;
    *OutLen    = 0u;
    *OutPadded = 0u;

    RtlInitUnicodeString(&uPath, Path);
    InitializeObjectAttributes(&oa, &uPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(
        &hFile,
        GENERIC_READ | SYNCHRONIZE,
        &oa,
        &iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_DELETE,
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
        padded = (len + (MAGI_SDIO_BLOCK_BYTES - 1u)) & ~(MAGI_SDIO_BLOCK_BYTES - 1u);
        buf    = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, padded, MAGI_SDIO_POOL_TAG);
        if (buf) {
            st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, buf, len, NULL, NULL);
            if (NT_SUCCESS(st) && iosb.Information == len) {
                *OutBuf    = buf;
                *OutLen    = len;
                *OutPadded = padded;
                ok         = TRUE;
            } else {
                ExFreePoolWithTag(buf, MAGI_SDIO_POOL_TAG);
            }
        }
    }
    ZwClose(hFile);
    return ok;
}

static BOOLEAN SkwDownloadCachedBlobLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_reads_bytes_opt_(PaddedLen) const UCHAR * Buf,
    _In_ ULONG RawLen,
    _In_ ULONG PaddedLen,
    _In_ ULONG TargetAddr,
    _Out_ ULONG * OutBytes)
{
    UCHAR    verifyBuf[16];
    uint32_t headLen = 0u;
    bool     checkTail = false;
    uint32_t tailOff = 0u;
    uint32_t tailLen = 0u;

    *OutBytes = 0u;
    if (!Buf || RawLen > PaddedLen || !magisdio_sram_range_valid(TargetAddr, RawLen) ||
        !magisdio_sram_readback_bounds(RawLen, (uint32_t)sizeof(verifyBuf), &headLen, &checkTail, &tailOff, &tailLen)) {
        return FALSE;
    }
    /* Download exact unpadded 4-byte-aligned firmware image in <= 512 B CMD53 chunks (1-block for 512 B, byte-mode for tail). */
    if (!SkwSramWriteLocked(Fdo, TargetAddr, Buf, RawLen)) {
        return FALSE;
    }
    /* Always verify head bytes (and tail 16 bytes when RawLen > 16) in CP SRAM before kicking
     * CP_DL_DONE so any DT corruption fails closed immediately with clear diagnostics. */
    RtlZeroMemory(verifyBuf, sizeof(verifyBuf));
    if (!SkwSramReadLocked(Fdo, TargetAddr, verifyBuf, headLen) ||
        !RtlEqualMemory(verifyBuf, Buf, headLen)) {
        SdioLogHex32(Fdo, "MAGISDIO: SRAM head mismatch addr=", TargetAddr);
        return FALSE;
    }
    if (checkTail) {
        RtlZeroMemory(verifyBuf, sizeof(verifyBuf));
        if (!SkwSramReadLocked(Fdo, TargetAddr + tailOff, verifyBuf, tailLen) ||
            !RtlEqualMemory(verifyBuf, Buf + tailOff, tailLen)) {
            SdioLogHex32(Fdo, "MAGISDIO: SRAM tail mismatch addr=", TargetAddr + tailOff);
            return FALSE;
        }
    }
    *OutBytes = RawLen;
    return TRUE;
}

static BOOLEAN SdioEnableRk3562ClocksAndPins(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    if (!Fdo->IsRk3562Hw) {
        return TRUE;
    }
    if (!Fdo->PeriCruBase || !Fdo->Gpio1IocBase || !Fdo->Gpio0IocBase) {
        return FALSE;
    }

    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->PeriCruBase + RK3562_PERIGATE_CON04), 0x000C0000u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->PeriCruBase + RK3562_PERICLKSEL_CON17), 0xC0FF8000u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->PeriCruBase + RK3562_PERISOFTRST_CON04), 0x00040004u);
    SdioSleepMs(1u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->PeriCruBase + RK3562_PERISOFTRST_CON04), 0x00040000u);
    SdioSleepMs(1u);

    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio1IocBase + RK3562_GPIO1C_IOMUX_SEL_L), 0xFFF01110u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio1IocBase + RK3562_GPIO1C_IOMUX_SEL_H), 0x0FFF0111u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio1IocBase + RK3562_GPIO1C_PULL), 0x3FFC1554u);
    /* Board /sdio-pwrseq wifi-rx-h: GPIO1_D1 mux=0 (GPIO), bias pull-up (01). */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio1IocBase + RK3562_GPIO1D_IOMUX_SEL_L), 0x00F00000u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio1IocBase + RK3562_GPIO1D_PULL), 0x000C0004u);
    /* Ensure GPIO0 Wi-Fi/BT control pins {0, 11, 12, 21, 23} are mux=0 (GPIO) using atomic
     * HIWORD_UPDATE masks disjoint from magitouch pins (B5/B6/B7/C3). */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0IocBase + RK3562_GPIO0A_IOMUX_SEL_L), 0x000F0000u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0IocBase + RK3562_GPIO0B_IOMUX_SEL_L), 0xF0000000u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0IocBase + RK3562_GPIO0B_IOMUX_SEL_H), 0x000F0000u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0IocBase + RK3562_GPIO0C_IOMUX_SEL_H), 0xF0F00000u);
    return TRUE;
}

static BOOLEAN SdioResetDwMmcForProbeLocked(_In_ PMAGI_SDIO_FDO_CTX Fdo)
{
    ULONG i;
    ULONG ctrl = 0x07u;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL), 0x07u);
    for (i = 0u; i < 50u; i++) {
        ctrl = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL));
        if (ctrl == 0xFFFFFFFFu) {
            return FALSE;
        }
        if ((ctrl & 0x07u) == 0u) {
            break;
        }
        KeStallExecutionProcessor(1u);
    }
    if ((ctrl & 0x07u) != 0u) {
        ULONGLONG rstDeadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(20u);
        while (KeQueryInterruptTime() < rstDeadline) {
            SdioSleepMs(1u);
            ctrl = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL));
            if (ctrl == 0xFFFFFFFFu) {
                return FALSE;
            }
            if ((ctrl & 0x07u) == 0u) {
                break;
            }
        }
        ctrl = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTRL));
        if (ctrl == 0xFFFFFFFFu) {
            return FALSE;
        }
    }
    if ((ctrl & 0x07u) != 0u) {
        return FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK), 0u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), 0xFFFFFFFFu);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_PWREN), 1u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_TMOUT), 0xFFFFFFFFu);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTYPE), 0u);

    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKENA), 0u);
    if (!DwMmcUpdateClockLocked(Fdo)) {
        return FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKDIV), 30u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKSRC), 0u);
    if (!DwMmcUpdateClockLocked(Fdo)) {
        return FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKENA), 1u);
    if (!DwMmcUpdateClockLocked(Fdo)) {
        return FALSE;
    }
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Fdo->PortLock, &oldIrql);
        Fdo->ClockKhz = 400u;
        Fdo->BusWidth = 1u;
        KeReleaseSpinLock(&Fdo->PortLock, oldIrql);
    }
    return TRUE;
}

static VOID SdioCleanupFailedProbeLocked(_Inout_ PMAGI_SDIO_FDO_CTX Fdo)
{
    KIRQL   oldIrql;
    BOOLEAN wasDetected;

    KeAcquireSpinLock(&Fdo->PortLock, &oldIrql);
    wasDetected = Fdo->SdioDetected;
    KeReleaseSpinLock(&Fdo->PortLock, oldIrql);

    if (Fdo->SdioBase && InterlockedCompareExchange(&Fdo->SdioMmioReady, 1, 1) != 0) {
        if (wasDetected &&
            READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS)) != 0xFFFFFFFFu) {
            (VOID)SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_CCCR_IEN_REG, 0x00u, NULL);
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK), 0u);
        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK));
        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKENA), 0u);
        (VOID)DwMmcUpdateClockNoWaitPrvLocked(Fdo);
        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_PWREN), 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTYPE), 0u);
        InterlockedExchange(&Fdo->SdioMmioReady, 0);
    }
    if (Fdo->IsRk3562Hw && Fdo->Gpio0Base) {
        SdioSetGpio0(Fdo, SKW_WIFI_HOST_WAKE_PIN, FALSE);
        SdioSetGpio0(Fdo, SKW_BT_WAKE_PIN, FALSE);
        SdioSetGpio0(Fdo, SKW_WIFI_RST_PIN, FALSE);
    }
    Fdo->BootReadyMs = 0u;
    KeAcquireSpinLock(&Fdo->PortLock, &oldIrql);
    Fdo->SdioDetected   = FALSE;
    Fdo->FirmwareLoaded = FALSE;
    Fdo->SdioVid        = 0u;
    Fdo->SdioPid        = 0u;
    Fdo->ClockKhz       = 0u;
    Fdo->BusWidth       = 0u;
    KeReleaseSpinLock(&Fdo->PortLock, oldIrql);
}

static NTSTATUS SdioPowerAndProbeLocked(_Inout_ PMAGI_SDIO_FDO_CTX Fdo)
{
    ULONG   resp = 0u;
    BOOLEAN cmd5Ok = FALSE;
    KIRQL   initIrql;

    InterlockedExchange(&Fdo->SdioMmioReady, 0);
    Fdo->BootReadyMs      = 0u;
    Fdo->DiagChipIdW0     = 0u;
    Fdo->DiagBootTmoPseg  = 0u;
    Fdo->DiagBootTmoRint  = 0u;
    Fdo->DiagBootPreRint  = 0u;
    Fdo->DiagBootGpio0Ext = 0u;
    Fdo->DiagCpAonTick0   = 0u;
    Fdo->DiagCpAonTick1   = 0u;
    Fdo->DiagCpBootTrace0 = 0u;
    Fdo->DiagCpMainStage  = 0u;
    Fdo->DiagDramBytes    = 0u;
    Fdo->DiagIramBytes    = 0u;
    KeAcquireSpinLock(&Fdo->PortLock, &initIrql);
    Fdo->SdioDetected   = FALSE;
    Fdo->FirmwareLoaded = FALSE;
    Fdo->SdioVid        = 0u;
    Fdo->SdioPid        = 0u;
    Fdo->ClockKhz       = 0u;
    Fdo->BusWidth       = 0u;
    KeReleaseSpinLock(&Fdo->PortLock, initIrql);

    if (!Fdo->SdioBase) {
        SdioRamoopsLog(Fdo, "MAGISDIO: no SDIO MMIO resource\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    {
        ULONG verId;
        if (!SdioEnableRk3562ClocksAndPins(Fdo)) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        verId      = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_VERID));
        Fdo->VerId = verId;
        SdioLogHex32(Fdo, "MAGISDIO: DWMMC_VERID=", verId);
        if (verId == 0x00000000u || verId == 0xFFFFFFFFu) {
            SdioRamoopsLog(Fdo, "MAGISDIO: invalid DWMMC_VERID\n");
            return STATUS_IO_DEVICE_ERROR;
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK), 0u);
        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK));
        InterlockedExchange(&Fdo->SdioMmioReady, 1);
    }

    SdioSetGpio0Input(Fdo, SKW_WIFI_CP_WAKE_PIN);
    SdioSetGpio0(Fdo, SKW_WIFI_HOST_WAKE_PIN, TRUE);
    SdioSetGpio0(Fdo, SKW_WIFI_VBAT_PIN, TRUE);
    SdioSetGpio0(Fdo, SKW_WIFI_RST_PIN, FALSE);
    SdioSleepMs(20u);
    SdioSetGpio0(Fdo, SKW_WIFI_RST_PIN, TRUE);
    SdioSleepMs(200u);

    if (!SdioResetDwMmcForProbeLocked(Fdo)) {
        SdioRamoopsLog(Fdo, "MAGISDIO: 400kHz clock setup failed\n");
        SdioCleanupFailedProbeLocked(Fdo);
        return STATUS_SUCCESS;
    }

    cmd5Ok = DwMmcSendCmdLocked(Fdo, 5u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_INIT, 0u, &resp) &&
             (resp != 0u) && (resp != 0xFFFFFFFFu);
    if (!cmd5Ok && Fdo->IsRk3562Hw && Fdo->Gpio0Base) {
        SdioSetGpio0(Fdo, SKW_WIFI_VBAT_PIN, FALSE);
        SdioSetGpio0(Fdo, SKW_WIFI_RST_PIN, FALSE);
        SdioSleepMs(20u);
        SdioSetGpio0(Fdo, SKW_WIFI_RST_PIN, TRUE);
        SdioSleepMs(200u);
        if (!SdioResetDwMmcForProbeLocked(Fdo)) {
            SdioRamoopsLog(Fdo, "MAGISDIO: retry 400kHz clock setup failed\n");
            SdioCleanupFailedProbeLocked(Fdo);
            return STATUS_SUCCESS;
        }
        cmd5Ok = DwMmcSendCmdLocked(Fdo, 5u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_INIT, 0u, &resp) &&
                 (resp != 0u) && (resp != 0xFFFFFFFFu);
    }

    if (!cmd5Ok) {
        SdioLogHex32(Fdo, "MAGISDIO: CMD5 fail RINTSTS=", Fdo->LastCmdRintsts);
        SdioRamoopsLog(Fdo, "MAGISDIO: CMD5 probe no response\n");
        SdioCleanupFailedProbeLocked(Fdo);
        return STATUS_SUCCESS;
    }

    {
        ULONG   cardOcr = resp & 0x00FF8000u;
        BOOLEAN ocrReady = FALSE;
        if (cardOcr == 0u) {
            cardOcr = 0x00300000u;
        }
        SdioLogHex32(Fdo, "MAGISDIO: CMD5_R4=", resp);
        {
            ULONGLONG ocrDeadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(500u);
            for (;;) {
                if (DwMmcSendCmdLocked(Fdo, 5u | DWMMC_CMD_RESP_EXP, cardOcr, &resp) &&
                    resp != 0xFFFFFFFFu &&
                    (resp & 0x80000000u) != 0u) {
                    ocrReady = TRUE;
                    break;
                }
                if (KeQueryInterruptTime() >= ocrDeadline) {
                    break;
                }
                SdioSleepMs(10u);
            }
        }
        if (!ocrReady) {
            SdioLogHex32(Fdo, "MAGISDIO: CMD5_OCR_FAIL=", resp);
            SdioCleanupFailedProbeLocked(Fdo);
            return STATUS_SUCCESS;
        }
        if (!DwMmcSendCmdLocked(Fdo, 3u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC, 0u, &resp) ||
            resp == 0xFFFFFFFFu || (resp & 0xE000u) != 0u || (resp & 0xFFFF0000u) == 0u) {
            SdioRamoopsLog(Fdo, "MAGISDIO: CMD3 failed\n");
            SdioCleanupFailedProbeLocked(Fdo);
            return STATUS_SUCCESS;
        }

        {
            ULONG rca = resp & 0xFFFF0000u;
            UCHAR c0 = 0u, c1 = 0u, c2 = 0u;
            UCHAR cisBuf[256];
            ULONG cisPtr = 0u;
            ULONG cisRead = 0u;
            uint16_t vid = 0u;
            uint16_t pid = 0u;
            BOOLEAN manfidOk = FALSE;
            BOOLEAN fn1Ready = FALSE;
            UCHAR busIf = 0u;
            ULONG iramBytes = 0u, dramBytes = 0u;

            SdioLogHex32(Fdo, "MAGISDIO: CMD3_RCA=", rca);
            if (!DwMmcSendCmdLocked(Fdo, 7u | DWMMC_CMD_RESP_EXP | DWMMC_CMD_CHK_CRC | DWMMC_CMD_WAIT_PRV, rca, &resp) ||
                resp == 0xFFFFFFFFu || (resp & 0xFDF90008u) != 0u) {
                SdioRamoopsLog(Fdo, "MAGISDIO: CMD7 failed\n");
                SdioCleanupFailedProbeLocked(Fdo);
                return STATUS_SUCCESS;
            }

            RtlZeroMemory(cisBuf, sizeof(cisBuf));
            if (SdioCmd52Locked(Fdo, FALSE, 0u, 0x09u, 0u, &c0) &&
                SdioCmd52Locked(Fdo, FALSE, 0u, 0x0Au, 0u, &c1) &&
                SdioCmd52Locked(Fdo, FALSE, 0u, 0x0Bu, 0u, &c2)) {
                cisPtr = (ULONG)c0 | ((ULONG)c1 << 8) | ((ULONG)c2 << 16);
                if (cisPtr >= 0x1000u && cisPtr <= 0x17E00u) {
                    /* Walk CIS tuples up to 256 bytes so MANFID beyond 64B is found without reading past CISTPL_END. */
                    while (cisRead < sizeof(cisBuf)) {
                        UCHAR code = 0u;
                        UCHAR link = 0u;
                        ULONG j;
                        if (!SdioCmd52Locked(Fdo, FALSE, 0u, cisPtr + cisRead, 0u, &code)) {
                            break;
                        }
                        cisBuf[cisRead++] = code;
                        if (code == 0xFFu) {
                            break;
                        }
                        if (code == 0x00u) {
                            continue;
                        }
                        if (cisRead >= sizeof(cisBuf) ||
                            !SdioCmd52Locked(Fdo, FALSE, 0u, cisPtr + cisRead, 0u, &link)) {
                            break;
                        }
                        cisBuf[cisRead++] = link;
                        if ((ULONG)link > (sizeof(cisBuf) - cisRead)) {
                            break;
                        }
                        for (j = 0u; j < (ULONG)link; j++) {
                            if (!SdioCmd52Locked(Fdo, FALSE, 0u, cisPtr + cisRead, 0u, &cisBuf[cisRead])) {
                                j = (ULONG)link + 1u;
                                break;
                            }
                            cisRead++;
                        }
                        if (j > (ULONG)link) {
                            break;
                        }
                        if (code == 0x20u && link >= 4u) {
                            break;
                        }
                    }
                    if (cisRead > 0u) {
                        manfidOk = magisdio_parse_cis_manfid(cisBuf, cisRead, &vid, &pid) ? TRUE : FALSE;
                    }
                }
            }
            if (!manfidOk || vid != SKW6621S_SDIO_VENDOR_ID || pid != SKW6621S_SDIO_DEVICE_ID) {
                SdioLogHex32(Fdo, "MAGISDIO: unexpected VIDPID=", ((ULONG)vid << 16) | (ULONG)pid);
                SdioCleanupFailedProbeLocked(Fdo);
                return STATUS_SUCCESS;
            }

            if (SdioCmd52Locked(Fdo, TRUE, 0u, 0x02u, 0x02u, NULL)) {
                ULONGLONG fn1Deadline = KeQueryInterruptTime() + MAGI_SDIO_MS_TO_100NS(150u);
                for (;;) {
                    UCHAR ior = 0u;
                    if (SdioCmd52Locked(Fdo, FALSE, 0u, 0x03u, 0u, &ior) && (ior & 0x02u) != 0u) {
                        fn1Ready = TRUE;
                        break;
                    }
                    if (KeQueryInterruptTime() >= fn1Deadline) {
                        break;
                    }
                    SdioSleepMs(1u);
                }
            }

            /* RMW CCCR 0x07 (BUS_IF_CTRL): enable 4-bit bus width (0x02) + CD_Disable (0x80) on DAT3. */
            if (!fn1Ready ||
                !SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CCCR_BUS_IF_REG, 0u, &busIf) ||
                !SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_CCCR_BUS_IF_REG, (UCHAR)((busIf & ~0x03u) | 0x82u), NULL)) {
                SdioRamoopsLog(Fdo, "MAGISDIO: SDIO Fn1 enable/bus-width failed\n");
                SdioCleanupFailedProbeLocked(Fdo);
                return STATUS_SUCCESS;
            }

            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTYPE), 1u);

            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKENA), 0u);
            if (!DwMmcUpdateClockLocked(Fdo)) {
                SdioRamoopsLog(Fdo, "MAGISDIO: 12MHz clock disable failed\n");
                SdioCleanupFailedProbeLocked(Fdo);
                return STATUS_SUCCESS;
            }
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKDIV), 1u);
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKSRC), 0u);
            if (!DwMmcUpdateClockLocked(Fdo)) {
                SdioRamoopsLog(Fdo, "MAGISDIO: 12MHz clock divider failed\n");
                SdioCleanupFailedProbeLocked(Fdo);
                return STATUS_SUCCESS;
            }
            WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKENA), 1u);
            if (!DwMmcUpdateClockLocked(Fdo)) {
                SdioRamoopsLog(Fdo, "MAGISDIO: 12MHz clock enable failed\n");
                SdioCleanupFailedProbeLocked(Fdo);
                return STATUS_SUCCESS;
            }

            if (!SdioCmd52Locked(Fdo, TRUE, 0u, 0x110u, 0x00u, NULL) ||
                !SdioCmd52Locked(Fdo, TRUE, 0u, 0x111u, 0x02u, NULL)) {
                SdioRamoopsLog(Fdo, "MAGISDIO: SDIO Fn1 block-size setup failed\n");
                SdioCleanupFailedProbeLocked(Fdo);
                return STATUS_SUCCESS;
            }

            {
                KIRQL oldIrql;
                KeAcquireSpinLock(&Fdo->PortLock, &oldIrql);
                Fdo->SdioDetected = TRUE;
                Fdo->SdioVid      = vid;
                Fdo->SdioPid      = pid;
                Fdo->ClockKhz     = 12000u;
                Fdo->BusWidth     = 4u;
                KeReleaseSpinLock(&Fdo->PortLock, oldIrql);
            }
            Fdo->RxNextPktNum = 0u;
            InterlockedExchange(&Fdo->CpReady, 0);
            SdioRamoopsLog(Fdo, "MAGISDIO: SDIO Fn1 ready\n");

            /* Enable Fn1 in-band IRQ (CCCR 0x04 = 0x03) and unconditionally enable SDIO async
             * interrupt extension (CCCR 0x16 |= 0x02) right after Fn1 block-size setup to match
             * SV6160LITE cold-boot sequence; fail closed if any step fails. */
            {
                BOOLEAN irqSetupOk = FALSE;
                UCHAR   intExt = 0u;
                if (!SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_CCCR_IEN_REG, 0x03u, NULL)) {
                    SdioRamoopsLog(Fdo, "MAGISDIO: CCCR_IEN setup failed\n");
                } else if (!SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CCCR_INT_EXT_REG, 0u, &intExt)) {
                    SdioRamoopsLog(Fdo, "MAGISDIO: CCCR_INT_EXT read failed\n");
                } else if (!SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_CCCR_INT_EXT_REG, (UCHAR)(intExt | 0x02u), NULL)) {
                    SdioRamoopsLog(Fdo, "MAGISDIO: CCCR_INT_EXT write failed\n");
                } else {
                    irqSetupOk = TRUE;
                }

                if (!irqSetupOk) {
                    /* Fail closed into !fwLoaded cleanup below. */
                } else if (!Fdo->FwDramBuf || !Fdo->FwIramBuf) {
                    SdioRamoopsLog(Fdo, "MAGISDIO: FW blobs not cached\n");
                } else if (!SkwVerifyChipIdLocked(Fdo)) {
                    SdioRamoopsLog(Fdo, "MAGISDIO: CP chip-id verify failed\n");
                } else if (
                    /* Always write 0x01 to Fn0 0x0167 (no-sleep_support_enable = 1) so SV6160LITE
                     * stays awake without GPIO sleep clock-gating and signals RX via in-band DAT1. */
                    SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_CP_DMA_TYPE_REG, 0x01u, NULL) &&
                    SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_CP_NOSLEEP_REG, 0x01u, NULL) &&
                    SkwDownloadCachedBlobLocked(
                        Fdo,
                        Fdo->FwDramBuf,
                        Fdo->FwDramLen,
                        Fdo->FwDramPadded,
                        SKW_SRAM_DRAM_ADDR,
                        &dramBytes) &&
                    ((Fdo->DiagDramBytes = dramBytes),
                     SkwDownloadCachedBlobLocked(
                         Fdo,
                         Fdo->FwIramBuf,
                         Fdo->FwIramLen,
                         Fdo->FwIramPadded,
                         SKW_SRAM_IRAM_ADDR,
                         &iramBytes))) {
                    /* Baseline CP IRQ sequence counter (Fn0 0x0181) before kicking CP boot.
                     * Match SV6160LITE boot protocol: never write Fn0 0x0161 on cold first boot;
                     * restore saved CpGpioCfg on Dx resume only when previously observed from 0x0182. */
                    {
                        BOOLEAN gpioCfgOk          = TRUE;
                        BOOLEAN ienOk              = FALSE;
                        BOOLEAN bootOk             = FALSE;
                        BOOLEAN dat1ClearedPreBoot = FALSE;
                        BOOLEAN cpWakePreHigh      = TRUE;
                        UCHAR   initSeq            = 0u;
                        UCHAR   initGpioSts        = 0u;
                        UCHAR   savedGpio          = 0u;
                        KIRQL   cfgIrql;

                        KeAcquireSpinLock(&Fdo->PortLock, &cfgIrql);
                        savedGpio = Fdo->CpGpioCfg;
                        KeReleaseSpinLock(&Fdo->PortLock, cfgIrql);

                        Fdo->LastCpIrqSeq     = 0u;
                        Fdo->HasCpIrqSeq      = FALSE;
                        Fdo->BootReadyMs      = 0u;
                        Fdo->DiagIramBytes    = iramBytes;
                        Fdo->DiagBootTmoPseg  = 0u;
                        Fdo->DiagBootTmoRint  = 0u;
                        Fdo->DiagBootPreRint  = 0u;
                        Fdo->DiagBootGpio0Ext = 0u;
                        Fdo->DiagCpAonTick0   = 0u;
                        Fdo->DiagCpAonTick1   = 0u;
                        Fdo->DiagCpBootTrace0 = 0u;
                        Fdo->DiagCpMainStage  = 0u;
                        /* Capture pre-boot baselines (IRQ seq, Fn0 0x0182, GPIO0_C5) BEFORE
                         * writing CP_DL_DONE so fast CP boot or thread preemption cannot race them. */
                        (VOID)SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CP_GPIO_STS_REG, 0u, &initGpioSts);
                        if (Fdo->IsRk3562Hw && Fdo->Gpio0Base) {
                            cpWakePreHigh = SdioReadGpio0(Fdo, SKW_WIFI_CP_WAKE_PIN);
                            if (SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CP_IRQ_SEQ_REG, 0u, &initSeq)) {
                                Fdo->LastCpIrqSeq = initSeq;
                                Fdo->HasCpIrqSeq  = TRUE;
                            }
                            if (savedGpio != 0u) {
                                gpioCfgOk = SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_CP_GPIO_CFG_REG, savedGpio, NULL);
                            }
                        }
                        /* CRITICAL: Restore Fn0 0x015C..0x015F (SRAM_ADDR) back to IRAM base
                         * 0x00100000 after IRAM tail readback verification so SV6160LITE ROM
                         * releases CP at the Cortex-M4 vector table rather than the tail offset. */
                        if (gpioCfgOk && SkwSetSramAddressLocked(Fdo, SKW_SRAM_IRAM_ADDR)) {
                            ienOk = SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_CCCR_IEN_REG, 0x03u, NULL);
                            if (ienOk) {
                                BOOLEAN rintClearOk = TRUE;
                                if (Fdo->SdioBase) {
                                    ULONG rintRb;
                                    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
                                    rintRb = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                                    Fdo->DiagBootPreRint = rintRb;
                                    if (rintRb == 0xFFFFFFFFu) {
                                        rintClearOk = FALSE;
                                    } else {
                                        dat1ClearedPreBoot = ((rintRb & DWMMC_INT_SDIO) == 0u) ? TRUE : FALSE;
                                    }
                                }
                                if (rintClearOk) {
                                    bootOk = SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_CP_DL_DONE_REG, 0x01u, NULL);
                                }

                            }
                        }
                        if (bootOk) {
                            KIRQL     oldIrql;
                            ULONGLONG bootStart     = KeQueryInterruptTime();
                            ULONGLONG bootDeadline  = bootStart + MAGI_SDIO_MS_TO_100NS(1500u);
                            BOOLEAN   cpSignaled    = FALSE;
                            ULONG     elapsedMs     = 0u;
                            UCHAR     cpGpio        = 0u;

                            /* SV6160LITE takes ~240 ms after CP_DL_DONE to finish boot, write
                             * Fn0 0x0182 (GPIO mode 1..3; mode 3 = nosleep in-band DAT1 fallback),
                             * and raise its initial LOOPCHECK IRQ (CCCR INT_PEND bit 1,
                             * DWMMC_INT_SDIO, Fn0 0x0181 step, or GPIO0_C5). */
                            for (;;) {
                                UCHAR intPend = 0u;
                                UCHAR curSeq  = 0u;
                                UCHAR curGpio = 0u;

                                SdioSleepMs(10u);
                                if (dat1ClearedPreBoot && Fdo->SdioBase) {
                                    ULONG rint = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                                    if (rint != 0xFFFFFFFFu && (rint & DWMMC_INT_SDIO) != 0u) {
                                        cpSignaled = TRUE;
                                    }
                                }
                                if (!cpSignaled &&
                                    SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CCCR_INT_PEND_REG, 0u, &intPend) &&
                                    (intPend & 0x02u) != 0u) {
                                    cpSignaled = TRUE;
                                }
                                if (!cpSignaled && Fdo->IsRk3562Hw && Fdo->Gpio0Base &&
                                    SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CP_IRQ_SEQ_REG, 0u, &curSeq) &&
                                    ((Fdo->HasCpIrqSeq && curSeq != Fdo->LastCpIrqSeq) ||
                                     (!Fdo->HasCpIrqSeq && curSeq != 0u))) {
                                    cpSignaled = TRUE;
                                }
                                if (!cpSignaled &&
                                    SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CP_GPIO_STS_REG, 0u, &curGpio) &&
                                    curGpio >= 1u && curGpio <= 3u && curGpio != initGpioSts) {
                                    cpSignaled = TRUE;
                                }
                                if (!cpSignaled && !cpWakePreHigh && Fdo->IsRk3562Hw && Fdo->Gpio0Base &&
                                    SdioReadGpio0(Fdo, SKW_WIFI_CP_WAKE_PIN)) {
                                    cpSignaled = TRUE;
                                }
                                if (cpSignaled) {
                                    SdioSleepMs(20u);
                                    break;
                                }
                                if (KeQueryInterruptTime() >= bootDeadline) {
                                    break;
                                }
                            }
                            elapsedMs        = (ULONG)((KeQueryInterruptTime() - bootStart) / 10000ULL);
                            Fdo->BootReadyMs = elapsedMs;
                            if (cpSignaled) {
                                if (Fdo->IsRk3562Hw && Fdo->Gpio0Base &&
                                    SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CP_GPIO_STS_REG, 0u, &cpGpio)) {
                                    /* Modes 1 and 2 enable external GPIO0_C5 IRQ; mode 3 is CP
                                     * nosleep fallback using in-band DAT1 (stored as 0u so
                                     * RxPollTimer uses in-band sweep and Dx resume stays clean). */
                                    if (cpGpio <= 2u) {
                                        savedGpio = cpGpio;
                                    } else if (cpGpio == 3u) {
                                        savedGpio = 0u;
                                    }
                                }
                                KeAcquireSpinLock(&Fdo->PortLock, &oldIrql);
                                Fdo->CpGpioCfg      = savedGpio;
                                Fdo->FirmwareLoaded = TRUE;
                                KeReleaseSpinLock(&Fdo->PortLock, oldIrql);
                                SdioLogHex32(Fdo, "MAGISDIO: DRAM_B=", dramBytes);
                                SdioLogHex32(Fdo, "MAGISDIO: IRAM_B=", iramBytes);
                                SdioLogHex32(Fdo, "MAGISDIO: BOOT_MS=", elapsedMs);
                                SdioLogHex32(Fdo, "MAGISDIO: CP_GPIO=", (ULONG)savedGpio);
                                SdioRamoopsLog(Fdo, "MAGISDIO: SWT6621S FW booted\n");

                                /* Synchronously drain the initial CP boot SDMA packet (BSPREADY/LOOPCHECK) from
                                 * Fn1 0x0020 before child PDOs start services. Because CCCR 0x05 clears on read
                                 * and Fn0 0x0167=1 disables Fn0 0x0181 sequence increments, leaving the boot
                                 * packet unread wedges CP's single SDIO TX DMA channel (0x401d0460 bit 0). */
                                Fdo->BootRxPending      = TRUE;
                                Fdo->PendingIntExtAck   = FALSE;
                                Fdo->PendingAckCpSeq    = 0u;
                                Fdo->HasPendingAckCpSeq = FALSE;
                                Fdo->RxNextPktNum       = 0u;
                                if (Fdo->RxFrameBuf) {
                                    UCHAR   ackPend        = 0u;
                                    UCHAR   bootSeq        = 0u;
                                    BOOLEAN bootSeqValid   = FALSE;
                                    BOOLEAN haveValidBatch = FALSE;
                                    ULONG   drainRound;
                                    ULONG   nextPkt        = 1u;

                                    if (Fdo->IsRk3562Hw && Fdo->Gpio0Base &&
                                        SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CP_IRQ_SEQ_REG, 0u, &bootSeq)) {
                                        bootSeqValid = TRUE;
                                    }
                                    (VOID)SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CCCR_INT_PEND_REG, 0u, &ackPend);
                                    for (drainRound = 0u; drainRound < 8u && nextPkt > 0u; drainRound++) {
                                        ULONG pktCnt = (nextPkt > MAGI_SDIO_MAX_RX_BATCH) ? MAGI_SDIO_MAX_RX_BATCH : nextPkt;
                                        ULONG rdBytes = magisdio_rx_batch_bytes(pktCnt);
                                        ULONG roundDecoded = 0u;
                                        if (rdBytes > MAGI_SDIO_RX_BUF_BYTES ||
                                            !SdioCmd53ReadLocked(Fdo, 1u, SKW_FN1_SDMA_FIFO_REG, Fdo->RxFrameBuf, rdBytes, TRUE, FALSE)) {
                                            if (haveValidBatch) {
                                                Fdo->PendingIntExtAck   = TRUE;
                                                Fdo->HasPendingAckCpSeq = FALSE;
                                            }
                                            nextPkt = 0u;
                                            break;
                                        }
                                        nextPkt = magisdio_rx_batch_next_count(Fdo->RxFrameBuf, rdBytes);
                                        if (!magisdio_rx_next_count_valid(nextPkt)) {
                                            SdioAbortFnLocked(Fdo, 1u);
                                            if (haveValidBatch) {
                                                Fdo->PendingIntExtAck   = TRUE;
                                                Fdo->HasPendingAckCpSeq = FALSE;
                                            }
                                            nextPkt = 0u;
                                            break;
                                        }
                                        haveValidBatch     = TRUE;
                                        Fdo->BootRxPending = FALSE;
                                        {
                                            ULONG s;
                                            for (s = 0u; s < pktCnt; s++) {
                                                const UCHAR * slot = Fdo->RxFrameBuf + (s * MAGI_SDIO_SDIO2_SLOT_BYTES);
                                                UCHAR         port = 0u;
                                                UCHAR         flags = 0u;
                                                const UCHAR * payloadPtr = NULL;
                                                uint32_t      payloadLen = 0u;
                                                if (magisdio_rx_slot_is_eof(slot, MAGI_SDIO_SDIO2_SLOT_BYTES)) {
                                                    break;
                                                }
                                                if (slot[0] == 0u && slot[1] == 0u && slot[2] == 0u && slot[3] == 0u) {
                                                    break;
                                                }
                                                if (magisdio_frame_decode(
                                                        slot,
                                                        MAGI_SDIO_SDIO2_SLOT_BYTES,
                                                        &port,
                                                        &flags,
                                                        &payloadPtr,
                                                        &payloadLen)) {
                                                    roundDecoded++;
                                                    if (port == MAGI_SDIO_PORT_LOOPCHECK) {
                                                        MagiSdioHandleLoopcheck(Fdo, payloadPtr, payloadLen, NULL);
                                                    }
                                                }
                                            }
                                        }
                                        if (roundDecoded == 0u && nextPkt > 0u) {
                                            SdioAbortFnLocked(Fdo, 1u);
                                            Fdo->PendingIntExtAck   = TRUE;
                                            Fdo->HasPendingAckCpSeq = FALSE;
                                            nextPkt = 0u;
                                            break;
                                        }
                                        if (nextPkt == 0u) {
                                            UCHAR intExt = 0u;
                                            if (SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CCCR_INT_EXT_REG, 0u, &intExt)) {
                                                if (Fdo->SdioBase &&
                                                    InterlockedCompareExchange(&Fdo->InterruptEnabled, 1, 1) == 0) {
                                                    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
                                                    (VOID)READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                                                }
                                                if (bootSeqValid) {
                                                    Fdo->LastCpIrqSeq = bootSeq;
                                                    Fdo->HasCpIrqSeq  = TRUE;
                                                }
                                                Fdo->PendingIntExtAck   = FALSE;
                                                Fdo->HasPendingAckCpSeq = FALSE;
                                            } else {
                                                Fdo->PendingIntExtAck   = TRUE;
                                                Fdo->PendingAckCpSeq    = bootSeq;
                                                Fdo->HasPendingAckCpSeq = bootSeqValid;
                                            }
                                            break;
                                        }
                                    }
                                    if (haveValidBatch && nextPkt > 0u) {
                                        Fdo->RxNextPktNum = nextPkt;
                                    } else {
                                        Fdo->RxNextPktNum = 0u;
                                    }
                                }
                            } else {
                                UCHAR dbgPend = 0u;
                                UCHAR dbgExt  = 0u;
                                UCHAR dbgSeq  = 0u;
                                UCHAR dbgGpio = 0u;
                                UCHAR tmp4[4];
                                ULONG dbgRint = Fdo->SdioBase
                                                    ? READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS))
                                                    : 0u;
                                (VOID)SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CCCR_INT_PEND_REG, 0u, &dbgPend);
                                (VOID)SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CCCR_INT_EXT_REG, 0u, &dbgExt);
                                (VOID)SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CP_IRQ_SEQ_REG, 0u, &dbgSeq);
                                (VOID)SdioCmd52Locked(Fdo, FALSE, 0u, SKW_FN0_CP_GPIO_STS_REG, 0u, &dbgGpio);
                                Fdo->DiagBootTmoPseg =
                                    ((ULONG)dbgPend << 24) | ((ULONG)dbgExt << 16) | ((ULONG)dbgSeq << 8) | (ULONG)dbgGpio;
                                Fdo->DiagBootTmoRint = dbgRint;
                                if (Fdo->Gpio0Base) {
                                    Fdo->DiagBootGpio0Ext =
                                        READ_REGISTER_ULONG((volatile ULONG *)(Fdo->Gpio0Base + RK_GPIO_EXT_PORT));
                                }
                                /* Sample CP AON 32 kHz counter (0x40100508) twice 10 ms apart, plus
                                 * SystemInit trace (0x40102000) and main() stage (0x001074D4).
                                 * Short-circuit if the SDIO/AHB bus is dead to avoid compounding waits. */
                                if (dbgRint != 0xFFFFFFFFu) {
                                    RtlZeroMemory(tmp4, sizeof(tmp4));
                                    if (SkwSramReadLocked(Fdo, SKW_SRAM_AON_TICK_ADDR, tmp4, sizeof(tmp4))) {
                                        RtlCopyMemory(&Fdo->DiagCpAonTick0, tmp4, sizeof(Fdo->DiagCpAonTick0));
                                        SdioSleepMs(10u);
                                        RtlZeroMemory(tmp4, sizeof(tmp4));
                                        if (SkwSramReadLocked(Fdo, SKW_SRAM_AON_TICK_ADDR, tmp4, sizeof(tmp4))) {
                                            RtlCopyMemory(&Fdo->DiagCpAonTick1, tmp4, sizeof(Fdo->DiagCpAonTick1));
                                            RtlZeroMemory(tmp4, sizeof(tmp4));
                                            if (SkwSramReadLocked(Fdo, SKW_SRAM_BOOT_TRACE0_ADDR, tmp4, sizeof(tmp4))) {
                                                RtlCopyMemory(&Fdo->DiagCpBootTrace0, tmp4, sizeof(Fdo->DiagCpBootTrace0));
                                                RtlZeroMemory(tmp4, sizeof(tmp4));
                                                if (SkwSramReadLocked(Fdo, SKW_SRAM_MAIN_STAGE_ADDR, tmp4, sizeof(tmp4))) {
                                                    RtlCopyMemory(&Fdo->DiagCpMainStage, tmp4, sizeof(Fdo->DiagCpMainStage));
                                                }
                                            }
                                        }
                                    }
                                }
                                SdioLogHex32(Fdo, "MAGISDIO: BOOT_TMO_MS=", elapsedMs);
                                SdioLogHex32(Fdo, "MAGISDIO: TMO_PSEG=", Fdo->DiagBootTmoPseg);
                                SdioLogHex32(Fdo, "MAGISDIO: TMO_RINT=", dbgRint);
                                SdioRamoopsLog(Fdo, "MAGISDIO: CP boot ready timeout\n");
                            }
                        } else {
                            SdioRamoopsLog(Fdo, "MAGISDIO: CP boot-kick/IEN failed\n");
                        }
                    }
                } else {
                    SdioRamoopsLog(Fdo, "MAGISDIO: FW blob download failed\n");
                }
            }

            /* If firmware boot did not succeed, gate the SDIO clock and hold the wedged CP in
             * reset while preserving SdioDetected/VID/PID/BootReadyMs for diagnostics. */
            {
                BOOLEAN fwLoaded;
                KIRQL   chkIrql;
                KeAcquireSpinLock(&Fdo->PortLock, &chkIrql);
                fwLoaded = Fdo->FirmwareLoaded;
                KeReleaseSpinLock(&Fdo->PortLock, chkIrql);
                if (!fwLoaded) {
                    if (Fdo->SdioBase && InterlockedCompareExchange(&Fdo->SdioMmioReady, 1, 1) != 0) {
                        if (READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_STATUS)) != 0xFFFFFFFFu) {
                            (VOID)SdioCmd52Locked(Fdo, TRUE, 0u, SKW_FN0_CCCR_IEN_REG, 0x00u, NULL);
                        }
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK), 0u);
                        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK));
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CLKENA), 0u);
                        (VOID)DwMmcUpdateClockNoWaitPrvLocked(Fdo);
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_PWREN), 0u);
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_CTYPE), 0u);
                        InterlockedExchange(&Fdo->SdioMmioReady, 0);
                    }
                    if (Fdo->IsRk3562Hw && Fdo->Gpio0Base) {
                        SdioSetGpio0(Fdo, SKW_WIFI_HOST_WAKE_PIN, FALSE);
                        SdioSetGpio0(Fdo, SKW_BT_WAKE_PIN, FALSE);
                        SdioSetGpio0(Fdo, SKW_WIFI_RST_PIN, FALSE);
                    }
                    KeAcquireSpinLock(&Fdo->PortLock, &chkIrql);
                    Fdo->ClockKhz = 0u;
                    Fdo->BusWidth = 0u;
                    KeReleaseSpinLock(&Fdo->PortLock, chkIrql);
                }
            }
        }
    }
    return STATUS_SUCCESS;
}

/* Dispatch a decoded RX payload to the registered child callback OUTSIDE BusIoLock & PortLock. */
_IRQL_requires_(PASSIVE_LEVEL)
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

/* Encode and transmit one SDIO2 packet synchronously under BusIoLock (PASSIVE_LEVEL). */
static NTSTATUS MagiSdioTransmitLocked(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Data,
    _In_ ULONG Length)
{
    ULONG encLen;

    if (!Fdo->SdioBase || !Fdo->SdioDetected || !Fdo->FirmwareLoaded || !Fdo->TxFrameBuf) {
        return STATUS_DEVICE_NOT_READY;
    }
    encLen = magisdio_frame_encode(
        Port,
        0u,
        Data,
        Length,
        Fdo->TxFrameBuf,
        MAGI_SDIO_MAX_FRAME_BYTES,
        true);
    if (encLen == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    SkwWakeCpIfAsleepLocked(Fdo);
    if (!SdioCmd53WriteLocked(Fdo, 1u, SKW_FN1_SDMA_FIFO_REG, Fdo->TxFrameBuf, encLen, TRUE, FALSE)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_SUCCESS;
}

/* Atomically check BusActive and enqueue a work item under PortLock to prevent teardown races. */
static VOID MagiSdioEnqueueWorkItemSafe(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_opt_ WDFWORKITEM WorkItem)
{
    KIRQL oldIrql;
    if (!Fdo || !WorkItem) {
        return;
    }
    KeAcquireSpinLock(&Fdo->PortLock, &oldIrql);
    if (InterlockedCompareExchange(&Fdo->BusActive, 1, 1) != 0) {
        WdfWorkItemEnqueue(WorkItem);
    }
    KeReleaseSpinLock(&Fdo->PortLock, oldIrql);
}

/* Atomically check BusActive and arm the one-shot fallback timer under PortLock. */
static VOID MagiSdioArmPollTimerSafe(_In_ PMAGI_SDIO_FDO_CTX Fdo, _In_ ULONG DelayMs)
{
    KIRQL oldIrql;
    if (!Fdo || !Fdo->RxPollTimer) {
        return;
    }
    KeAcquireSpinLock(&Fdo->PortLock, &oldIrql);
    Fdo->RxWorkActive = FALSE;
    if (InterlockedCompareExchange(&Fdo->BusActive, 1, 1) != 0) {
        Fdo->ExtIrqPollDiv  = 20u;
        Fdo->RxBackoffUntil = SdioQueryInterruptTimePrecise() + MAGI_SDIO_MS_TO_100NS(DelayMs);
        WdfTimerStart(Fdo->RxPollTimer, WDF_REL_TIMEOUT_IN_MS(DelayMs));
    }
    KeReleaseSpinLock(&Fdo->PortLock, oldIrql);
}

/* Re-enable masked GSIV 89 after RX draining; sets *OutRequeueNow or *OutNeedBackoff as needed. */
static VOID MagiSdioReenableCardIrq(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_ BOOLEAN DrainedAny,
    _Out_ BOOLEAN * OutRequeueNow,
    _Out_ BOOLEAN * OutNeedBackoff)
{
    *OutRequeueNow  = FALSE;
    *OutNeedBackoff = FALSE;

    if (!Fdo->Interrupt ||
        InterlockedCompareExchange(&Fdo->InterruptConnected, 1, 1) == 0 ||
        InterlockedCompareExchange(&Fdo->InterruptEnabled, 1, 1) == 0 ||
        InterlockedCompareExchange(&Fdo->BusActive, 1, 1) == 0) {
        return;
    }
    WdfInterruptAcquireLock(Fdo->Interrupt);
    if (Fdo->SdioBase &&
        InterlockedCompareExchange(&Fdo->SdioMmioReady, 1, 1) != 0 &&
        InterlockedCompareExchange(&Fdo->BusActive, 1, 1) != 0) {
        ULONG mask = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK));
        if (mask == 0xFFFFFFFFu) {
            *OutNeedBackoff = TRUE;
        } else if (InterlockedCompareExchange(&Fdo->RxIrqPending, 1, 1) != 0) {
            /* ISR latched a new IRQ while we were outside BusIoLock; keep masked and re-drain. */
            *OutRequeueNow = TRUE;
        } else if ((mask & DWMMC_INT_SDIO) != 0u) {
            /* GSIV 89 is already unmasked (e.g., invoked from one-shot timer); do not W1C RINTSTS. */
            if (DrainedAny) {
                Fdo->ConsecutiveEmptyDat1 = 0u;
            }
        } else {
            ULONG rint = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
            if (rint == 0xFFFFFFFFu) {
                *OutNeedBackoff = TRUE;
            } else if ((rint & DWMMC_INT_SDIO) != 0u) {
                if (DrainedAny) {
                    /* A new DAT1 interrupt latched after our pre-check W1C; keep masked and re-drain. */
                    Fdo->ConsecutiveEmptyDat1 = 0u;
                    *OutRequeueNow = TRUE;
                } else if (Fdo->ConsecutiveEmptyDat1 == 0u) {
                    /* First empty pass with DAT1 latched: re-check once before treating as stuck level-low. */
                    Fdo->ConsecutiveEmptyDat1 = 1u;
                    *OutRequeueNow = TRUE;
                } else {
                    /* DAT1 remained latched across a full re-check; W1C and verify if line is stuck asserted. */
                    WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
                    rint = READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_RINTSTS));
                    if (rint == 0xFFFFFFFFu || (rint & DWMMC_INT_SDIO) != 0u) {
                        *OutNeedBackoff = TRUE;
                    } else if (Fdo->ConsecutiveEmptyDat1 == 1u) {
                        /* RINTSTS cleared (late transient DAT1 pulse, not stuck low); one final bounded requeue. */
                        Fdo->ConsecutiveEmptyDat1 = 2u;
                        *OutRequeueNow = TRUE;
                    } else {
                        Fdo->ConsecutiveEmptyDat1 = 0u;
                        WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK), mask | DWMMC_INT_SDIO);
                        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK));
                    }
                }
            } else {
                Fdo->ConsecutiveEmptyDat1 = 0u;
                WRITE_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK), mask | DWMMC_INT_SDIO);
                (VOID)READ_REGISTER_ULONG((volatile ULONG *)(Fdo->SdioBase + DWMMC_INTMASK));
            }
        }
    }
    WdfInterruptReleaseLock(Fdo->Interrupt);
}

_Use_decl_annotations_
static NTSTATUS MagiSdioEvtInterruptEnable(_In_ WDFINTERRUPT Interrupt, _In_ WDFDEVICE AssociatedDevice)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(AssociatedDevice);
    UNREFERENCED_PARAMETER(Interrupt);

    if (fdo) {
        if (fdo->SdioBase &&
            InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) != 0 &&
            fdo->SdioDetected && fdo->FirmwareLoaded) {
            ULONG ctrl = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CTRL));
            ULONG mask = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
            if (ctrl != 0xFFFFFFFFu && mask != 0xFFFFFFFFu) {
                WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CTRL), ctrl | DWMMC_CTRL_INT_ENABLE);
                WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK), mask | DWMMC_INT_SDIO);
                (VOID)READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
                InterlockedExchange(&fdo->InterruptEnabled, 1);
            } else {
                InterlockedExchange(&fdo->InterruptEnabled, 0);
                InterlockedExchange(&fdo->BusActive, 0);
                return STATUS_IO_DEVICE_ERROR;
            }
        } else {
            InterlockedExchange(&fdo->InterruptEnabled, 0);
        }
        InterlockedExchange(&fdo->BusActive, 1);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiSdioEvtInterruptDisable(_In_ WDFINTERRUPT Interrupt, _In_ WDFDEVICE AssociatedDevice)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(AssociatedDevice);
    UNREFERENCED_PARAMETER(Interrupt);

    if (fdo) {
        if (fdo->SdioBase && InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) != 0) {
            ULONG ctrl = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CTRL));
            WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK), 0u);
            if (ctrl != 0xFFFFFFFFu) {
                WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CTRL), ctrl & ~DWMMC_CTRL_INT_ENABLE);
            }
            /* Posted-write APB readback barrier before returning to GIC/WDF. */
            (VOID)READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
        }
        InterlockedExchange(&fdo->InterruptEnabled, 0);
    }
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static VOID MagiSdioHandleLoopcheck(
    _In_ PMAGI_SDIO_FDO_CTX Fdo,
    _In_reads_bytes_(Length) const UCHAR * Payload,
    _In_ ULONG Length,
    _In_reads_opt_(MagiSdioServiceCount) const ULONG * SnapReadySeq)
{
    char    msg[80];
    ULONG   n = 0u;
    ULONG   i;
    ULONG   scanLen = 0u;
    BOOLEAN wifiRdy = FALSE;
    BOOLEAN btRdy   = FALSE;
    const char pfx[] = "MAGISDIO: LOOP=";

    if (!Fdo || !Payload || Length == 0u) {
        return;
    }
    for (i = 0u; pfx[i] != '\0' && n < (sizeof(msg) - 2u); i++) {
        msg[n++] = pfx[i];
    }
    for (i = 0u; i < Length && n < (sizeof(msg) - 2u); i++) {
        if (Payload[i] == '\0') {
            break;
        }
        if (Payload[i] >= 0x20u && Payload[i] <= 0x7Eu) {
            msg[n++] = (char)Payload[i];
        }
    }
    msg[n++] = '\n';
    msg[n]   = '\0';
    InterlockedExchange(&Fdo->CpReady, 1);

    /* Match WIFIREADY/BTREADY directly on full Payload up to first NUL (no truncation or stripping). */
    while (scanLen < Length && Payload[scanLen] != '\0') {
        scanLen++;
    }
    if (scanLen >= 9u) {
        for (i = 0u; i <= scanLen - 9u; i++) {
            if (RtlEqualMemory(Payload + i, "WIFIREADY", 9u)) {
                wifiRdy = TRUE;
                break;
            }
        }
    }
    if (scanLen >= 7u) {
        for (i = 0u; i <= scanLen - 7u; i++) {
            if (RtlEqualMemory(Payload + i, "BTREADY", 7u)) {
                btRdy = TRUE;
                break;
            }
        }
    }
    if ((wifiRdy || btRdy) && SnapReadySeq) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Fdo->PortLock, &oldIrql);
        if (InterlockedCompareExchange(&Fdo->BusActive, 1, 1) != 0) {
            if (wifiRdy && SnapReadySeq[(ULONG)MagiSdioServiceWifi] == Fdo->ServiceReadySeq[(ULONG)MagiSdioServiceWifi]) {
                KeSetEvent(&Fdo->ServiceReadyEvent[(ULONG)MagiSdioServiceWifi], IO_NO_INCREMENT, FALSE);
            }
            if (btRdy && SnapReadySeq[(ULONG)MagiSdioServiceBt] == Fdo->ServiceReadySeq[(ULONG)MagiSdioServiceBt]) {
                KeSetEvent(&Fdo->ServiceReadyEvent[(ULONG)MagiSdioServiceBt], IO_NO_INCREMENT, FALSE);
            }
        }
        KeReleaseSpinLock(&Fdo->PortLock, oldIrql);
    }
    SdioRamoopsLog(Fdo, msg);
}

_Use_decl_annotations_
static VOID MagiSdioRxWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE          dev = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(dev);
    ULONG              rounds;
    BOOLEAN            rxStalled = FALSE;
    BOOLEAN            drainedAny = FALSE;
    BOOLEAN            morePending = FALSE;

    if (!fdo || !fdo->RxFrameBuf || InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0) {
        return;
    }

    /* Serialize re-entrant WDFWORKITEM invocations protecting RxFrameBuf. */
    SdioLockMutex(&fdo->RxWorkLock);
    {
        KIRQL rxIrql;
        KeAcquireSpinLock(&fdo->PortLock, &rxIrql);
        if (fdo->RxBackoffUntil != 0ULL) {
            if (SdioQueryInterruptTimePrecise() < fdo->RxBackoffUntil) {
                KeReleaseSpinLock(&fdo->PortLock, rxIrql);
                SdioUnlockMutex(&fdo->RxWorkLock);
                return;
            }
            fdo->RxBackoffUntil = 0ULL;
        }
        fdo->RxWorkActive = TRUE;
        KeReleaseSpinLock(&fdo->PortLock, rxIrql);
    }
    for (rounds = 0u; rounds < 4u; rounds++) {
        ULONG   pktCount = 1u;
        ULONG   readBytes = 0u;
        ULONG   nextPktNum = 0u;
        BOOLEAN didRead = FALSE;
        BOOLEAN cpSeqValid = FALSE;
        BOOLEAN ackFailed = FALSE;
        UCHAR   cpSeq = 0u;
        ULONG   snapReadySeq[MagiSdioServiceCount];

        RtlZeroMemory(snapReadySeq, sizeof(snapReadySeq));

        morePending = FALSE;
        if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0) {
            break;
        }

        SdioLockMutex(&fdo->BusIoLock);
        if (fdo->SdioBase && fdo->SdioDetected && fdo->FirmwareLoaded &&
            InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
            BOOLEAN shouldRead         = FALSE;
            BOOLEAN hadIrqPending      = FALSE;
            BOOLEAN clearedDeferredAck = FALSE;
            UCHAR   intPend            = 0u;
            if (fdo->Interrupt &&
                InterlockedCompareExchange(&fdo->InterruptConnected, 1, 1) != 0 &&
                InterlockedCompareExchange(&fdo->InterruptEnabled, 1, 1) != 0) {
                WdfInterruptAcquireLock(fdo->Interrupt);
                if (fdo->SdioBase &&
                    InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) != 0 &&
                    InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
                    ULONG imask = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
                    if (imask == 0xFFFFFFFFu) {
                        rxStalled = TRUE;
                    } else {
                        /* Mask DWMMC_INT_SDIO before consuming RxIrqPending / polling CCCR 0x05 so
                         * GSIV 89 cannot set a duplicate RxIrqPending for the packet being drained.
                         * If DAT1 was already asserted while unmasked, capture it as hadIrqPending
                         * before W1C'ing DWMMC_RINTSTS so a non-ISR sweep never drops a live card IRQ. */
                        if ((imask & DWMMC_INT_SDIO) != 0u) {
                            ULONG rintPre = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS));
                            WRITE_REGISTER_ULONG(
                                (volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK),
                                imask & ~DWMMC_INT_SDIO);
                            (VOID)READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
                            if (rintPre == 0xFFFFFFFFu) {
                                rxStalled = TRUE;
                            } else if ((rintPre & DWMMC_INT_SDIO) != 0u) {
                                hadIrqPending = TRUE;
                            }
                        }
                        if (InterlockedExchange(&fdo->RxIrqPending, 0) != 0) {
                            hadIrqPending = TRUE;
                        }
                        if (!rxStalled) {
                            ULONG rintRb;
                            WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
                            rintRb = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS));
                            if (rintRb == 0xFFFFFFFFu) {
                                rxStalled = TRUE;
                            }
                        }
                    }
                }
                WdfInterruptReleaseLock(fdo->Interrupt);
            } else {
                hadIrqPending = (InterlockedExchange(&fdo->RxIrqPending, 0) != 0) ? TRUE : FALSE;
            }
            if (!rxStalled && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                /* Capture CP IRQ sequence (Fn0 0x0181) BEFORE CMD53 so chained drains stay synced
                 * without swallowing newer IRQs arriving during or after CMD53. */
                if (!SdioCmd52Locked(fdo, FALSE, 0u, SKW_FN0_CP_IRQ_SEQ_REG, 0u, &cpSeq)) {
                    if (hadIrqPending) {
                        InterlockedExchange(&fdo->RxIrqPending, 1);
                    }
                    rxStalled = TRUE;
                } else {
                    cpSeqValid = TRUE;
                }
            }

            if (!rxStalled && fdo->PendingIntExtAck) {
                /* Retry deferred CCCR 0x16 async-IRQ ack so DAT1 / GSIV 89 can never stay wedged. */
                UCHAR   intExt = 0u;
                BOOLEAN ackOk  = FALSE;
                if (SdioCmd52Locked(fdo, FALSE, 0u, SKW_FN0_CCCR_INT_EXT_REG, 0u, &intExt)) {
                    BOOLEAN dat1ClearFault = FALSE;
                    if (fdo->Interrupt &&
                        InterlockedCompareExchange(&fdo->InterruptConnected, 1, 1) != 0 &&
                        InterlockedCompareExchange(&fdo->InterruptEnabled, 1, 1) != 0 &&
                        InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
                        WdfInterruptAcquireLock(fdo->Interrupt);
                        if (fdo->SdioBase &&
                            InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) != 0 &&
                            InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
                            ULONG imask = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
                            if (imask == 0xFFFFFFFFu) {
                                dat1ClearFault = TRUE;
                            } else if ((imask & DWMMC_INT_SDIO) == 0u) {
                                ULONG rintRb;
                                WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
                                rintRb = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS));
                                if (rintRb == 0xFFFFFFFFu) {
                                    dat1ClearFault = TRUE;
                                }
                            }
                        }
                        WdfInterruptReleaseLock(fdo->Interrupt);
                    }
                    if (!dat1ClearFault) {
                        fdo->PendingIntExtAck = FALSE;
                        clearedDeferredAck    = TRUE;
                        if (fdo->HasPendingAckCpSeq) {
                            fdo->LastCpIrqSeq       = fdo->PendingAckCpSeq;
                            fdo->HasCpIrqSeq        = TRUE;
                            fdo->HasPendingAckCpSeq = FALSE;
                        }
                        ackOk = TRUE;
                    }
                }
                if (!ackOk) {
                    rxStalled = TRUE;
                }
            }

            if (!rxStalled) {
                if (fdo->RxNextPktNum > 0u) {
                    /* Trailer from previous batch promised additional packet(s); drain unconditionally. */
                    shouldRead = TRUE;
                } else if (fdo->BootRxPending) {
                    /* Deferred boot LOOPCHECK drain: ack CCCR 0x05 and read Fn1 0x0020 unconditionally. */
                    if (!SdioCmd52Locked(fdo, FALSE, 0u, SKW_FN0_CCCR_INT_PEND_REG, 0u, &intPend)) {
                        rxStalled = TRUE;
                    } else {
                        shouldRead = TRUE;
                    }
                } else if (hadIrqPending && !clearedDeferredAck) {
                    /* Live in-band DAT1 interrupt via GSIV 89: ack clear-on-read CCCR 0x05 and drain
                     * unconditionally (matching skw_sdio_inband_irq_handler). Restore RxIrqPending if
                     * CMD52 fails so the retry pass does not strand a packet after clear-on-read. */
                    if (!SdioCmd52Locked(fdo, FALSE, 0u, SKW_FN0_CCCR_INT_PEND_REG, 0u, &intPend)) {
                        InterlockedExchange(&fdo->RxIrqPending, 1);
                        rxStalled = TRUE;
                    } else {
                        shouldRead = TRUE;
                    }
                } else if (cpSeqValid &&
                           ((!fdo->HasCpIrqSeq && cpSeq != 0u) ||
                            (fdo->HasCpIrqSeq && cpSeq != fdo->LastCpIrqSeq))) {
                    shouldRead = TRUE;
                } else if (!SdioCmd52Locked(fdo, FALSE, 0u, SKW_FN0_CCCR_INT_PEND_REG, 0u, &intPend)) {
                    rxStalled = TRUE;
                } else if ((intPend & 0x02u) != 0u) {
                    shouldRead = TRUE;
                }
            }

            if (shouldRead && !rxStalled) {
                {
                    KIRQL seqIrql;
                    KeAcquireSpinLock(&fdo->PortLock, &seqIrql);
                    snapReadySeq[(ULONG)MagiSdioServiceWifi] = fdo->ServiceReadySeq[(ULONG)MagiSdioServiceWifi];
                    snapReadySeq[(ULONG)MagiSdioServiceBt]   = fdo->ServiceReadySeq[(ULONG)MagiSdioServiceBt];
                    KeReleaseSpinLock(&fdo->PortLock, seqIrql);
                }
                pktCount = (fdo->RxNextPktNum > 0u) ? fdo->RxNextPktNum : 1u;
                if (pktCount > MAGI_SDIO_MAX_RX_BATCH) {
                    pktCount = MAGI_SDIO_MAX_RX_BATCH;
                }
                readBytes = magisdio_rx_batch_bytes(pktCount);
                SkwWakeCpIfAsleepLocked(fdo);
                if (readBytes <= MAGI_SDIO_RX_BUF_BYTES &&
                    SdioCmd53ReadLocked(fdo, 1u, SKW_FN1_SDMA_FIFO_REG, fdo->RxFrameBuf, readBytes, TRUE, FALSE)) {
                    nextPktNum = magisdio_rx_batch_next_count(fdo->RxFrameBuf, readBytes);
                    if (!magisdio_rx_next_count_valid(nextPktNum)) {
                        /* Corrupted / 0xFFFFFFFF trailer: resync Fn1 SDMA framing, drop batch, and back off. */
                        SdioAbortFnLocked(fdo, 1u);
                        if (!fdo->BootRxPending) {
                            fdo->PendingIntExtAck   = TRUE;
                            fdo->HasPendingAckCpSeq = FALSE;
                        }
                        didRead           = FALSE;
                        nextPktNum        = 0u;
                        fdo->RxNextPktNum = 0u;
                        rxStalled         = TRUE;
                    } else {
                        didRead = TRUE;
                        fdo->BootRxPending = FALSE;
                        if (nextPktNum == 0u) {
                            UCHAR intExt = 0u;
                            fdo->RxNextPktNum = 0u;
                            /* Commit LastCpIrqSeq only when the full batch chain ends, INT_EXT ack succeeds,
                             * and post-ack DAT1 W1C encounters no MMIO bus fault. */
                            if (SdioCmd52Locked(fdo, FALSE, 0u, SKW_FN0_CCCR_INT_EXT_REG, 0u, &intExt)) {
                                BOOLEAN dat1ClearFault = FALSE;
                                /* Clear level-latched DWMMC_RINTSTS[16] AFTER INT_EXT ack releases DAT1
                                 * (only while GSIV 89 is enabled+masked and BusActive == 1) so
                                 * ReenableCardIrq does not bounce on a stale latch from this interrupt. */
                                if (fdo->Interrupt &&
                                    InterlockedCompareExchange(&fdo->InterruptConnected, 1, 1) != 0 &&
                                    InterlockedCompareExchange(&fdo->InterruptEnabled, 1, 1) != 0 &&
                                    InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
                                    WdfInterruptAcquireLock(fdo->Interrupt);
                                    if (fdo->SdioBase &&
                                        InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) != 0 &&
                                        InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
                                        ULONG imask = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
                                        if (imask == 0xFFFFFFFFu) {
                                            dat1ClearFault = TRUE;
                                        } else if ((imask & DWMMC_INT_SDIO) == 0u) {
                                            ULONG rintRb;
                                            WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
                                            rintRb = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS));
                                            if (rintRb == 0xFFFFFFFFu) {
                                                dat1ClearFault = TRUE;
                                            }
                                        }
                                    }
                                    WdfInterruptReleaseLock(fdo->Interrupt);
                                }
                                if (dat1ClearFault) {
                                    fdo->PendingIntExtAck   = TRUE;
                                    fdo->PendingAckCpSeq    = cpSeq;
                                    fdo->HasPendingAckCpSeq = cpSeqValid;
                                    ackFailed = TRUE;
                                } else {
                                    fdo->PendingIntExtAck   = FALSE;
                                    fdo->HasPendingAckCpSeq = FALSE;
                                    if (cpSeqValid) {
                                        fdo->LastCpIrqSeq = cpSeq;
                                        fdo->HasCpIrqSeq  = TRUE;
                                    }
                                }
                            } else {
                                fdo->PendingIntExtAck   = TRUE;
                                fdo->PendingAckCpSeq    = cpSeq;
                                fdo->HasPendingAckCpSeq = cpSeqValid;
                                ackFailed = TRUE;
                            }
                        } else {
                            /* Keep LastCpIrqSeq uncommitted until the chained tail completes so a transient
                             * error on the next round never strands queued packets on retry. */
                            fdo->RxNextPktNum = nextPktNum;
                        }
                    }
                } else {
                    if (!fdo->BootRxPending) {
                        fdo->PendingIntExtAck   = TRUE;
                        fdo->HasPendingAckCpSeq = FALSE;
                    }
                    fdo->RxNextPktNum = 0u;
                    rxStalled = TRUE;
                }
            }
        }
        SdioUnlockMutex(&fdo->BusIoLock);

        if (!didRead || rxStalled) {
            morePending = FALSE;
            break;
        }

        /* RxFrameBuf is owned exclusively by this RxWorkLock-serialized invocation. */
        {
            ULONG s;
            ULONG roundDecoded = 0u;
            for (s = 0u; s < pktCount; s++) {
                const UCHAR * slot = fdo->RxFrameBuf + (s * MAGI_SDIO_SDIO2_SLOT_BYTES);
                UCHAR         port = 0u;
                UCHAR         flags = 0u;
                const UCHAR * payloadPtr = NULL;
                uint32_t      payloadLen = 0u;

                if (magisdio_rx_slot_is_eof(slot, MAGI_SDIO_SDIO2_SLOT_BYTES)) {
                    break;
                }
                if (slot[0] == 0u && slot[1] == 0u && slot[2] == 0u && slot[3] == 0u) {
                    break;
                }
                if (!magisdio_frame_decode(
                        slot,
                        MAGI_SDIO_SDIO2_SLOT_BYTES,
                        &port,
                        &flags,
                        &payloadPtr,
                        &payloadLen)) {
                    ULONG hdrWord = (ULONG)slot[0] | ((ULONG)slot[1] << 8) |
                                    ((ULONG)slot[2] << 16) | ((ULONG)slot[3] << 24);
                    if (ReadNoFence(&fdo->RxDecodeErrCount) < 16 && InterlockedIncrement(&fdo->RxDecodeErrCount) <= 16) {
                        SdioLogHex32(fdo, "MAGISDIO: RX bad slot hdr=", hdrWord);
                    }
                    continue;
                }
                roundDecoded++;
                drainedAny = TRUE;
                if (port == MAGI_SDIO_PORT_LOOPCHECK) {
                    if (payloadLen > 0u) {
                        MagiSdioHandleLoopcheck(fdo, payloadPtr, (ULONG)payloadLen, snapReadySeq);
                    }
                } else if (payloadLen > 0u) {
                    MagiSdioDispatchRx(fdo, port, payloadPtr, (ULONG)payloadLen);
                }
            }

            if (ackFailed) {
                /* Decoded packets from this batch were already dispatched; retry ack/re-check via backoff. */
                rxStalled = TRUE;
            }

            /* Never re-arm immediate RxWorkItem chaining if 0 packets were decoded or bus stalled. */
            if (roundDecoded == 0u || rxStalled || nextPktNum == 0u) {
                if (roundDecoded == 0u && nextPktNum > 0u) {
                    /* Trailer promised chained packets yet 0 decoded: resync Fn1 and retry without committing seq. */
                    SdioLockMutex(&fdo->BusIoLock);
                    fdo->RxNextPktNum = 0u;
                    if (!fdo->BootRxPending) {
                        fdo->PendingIntExtAck   = TRUE;
                        fdo->HasPendingAckCpSeq = FALSE;
                    }
                    if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0 &&
                        fdo->SdioBase && fdo->SdioDetected && fdo->FirmwareLoaded) {
                        SdioAbortFnLocked(fdo, 1u);
                    }
                    SdioUnlockMutex(&fdo->BusIoLock);
                    rxStalled = TRUE;
                }
                morePending = FALSE;
                break;
            }
        }
        morePending = TRUE;
    }

    /* Clear RxWorkActive atomically with/before arming backoff or re-enabling GSIV 89
     * (while still holding RxWorkLock so any concurrent invocation serializes cleanly). */
    if (morePending && !rxStalled) {
        KIRQL rxIrql;
        KeAcquireSpinLock(&fdo->PortLock, &rxIrql);
        fdo->RxWorkActive = FALSE;
        KeReleaseSpinLock(&fdo->PortLock, rxIrql);
        MagiSdioEnqueueWorkItemSafe(fdo, fdo->RxWorkItem);
    } else if (rxStalled) {
        /* Leave GSIV 89 masked on RX stall; atomically clear RxWorkActive + arm backoff. */
        MagiSdioArmPollTimerSafe(fdo, 10u);
    } else {
        BOOLEAN requeueNow = FALSE;
        BOOLEAN needBackoff = FALSE;
        MagiSdioReenableCardIrq(fdo, drainedAny, &requeueNow, &needBackoff);
        if (requeueNow) {
            KIRQL rxIrql;
            KeAcquireSpinLock(&fdo->PortLock, &rxIrql);
            fdo->RxWorkActive = FALSE;
            KeReleaseSpinLock(&fdo->PortLock, rxIrql);
            MagiSdioEnqueueWorkItemSafe(fdo, fdo->RxWorkItem);
        } else if (needBackoff) {
            MagiSdioArmPollTimerSafe(fdo, 10u);
        } else {
            KIRQL rxIrql;
            KeAcquireSpinLock(&fdo->PortLock, &rxIrql);
            fdo->RxWorkActive = FALSE;
            KeReleaseSpinLock(&fdo->PortLock, rxIrql);
        }
    }
    SdioUnlockMutex(&fdo->RxWorkLock);
}

_Use_decl_annotations_
static VOID MagiSdioTxWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE          dev = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(dev);
    ULONG              batch;
    BOOLEAN            moreQueued = FALSE;

    if (!fdo || !fdo->TxRing || !fdo->TxDrainBuf) {
        return;
    }

    /* Serialize re-entrant WDFWORKITEM invocations protecting TxDrainBuf (bounded batch per pass). */
    SdioLockMutex(&fdo->TxWorkLock);
    for (batch = 0u; batch < MAGI_SDIO_TX_RING_SLOTS; batch++) {
        UCHAR   port = 0u;
        ULONG   len  = 0u;
        BOOLEAN haveItem = FALSE;
        KIRQL   oldIrql;

        if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0) {
            moreQueued = FALSE;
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
            moreQueued = (fdo->TxRing->Count > 0u) ? TRUE : FALSE;
        } else {
            moreQueued = FALSE;
        }
        KeReleaseSpinLock(&fdo->PortLock, oldIrql);

        if (!haveItem) {
            break;
        }

        SdioLockMutex(&fdo->BusIoLock);
        if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
            NTSTATUS txSt = MagiSdioTransmitLocked(fdo, port, fdo->TxDrainBuf, len);
            if (!NT_SUCCESS(txSt) && ReadNoFence(&fdo->TxAsyncErrCount) < 16 && InterlockedIncrement(&fdo->TxAsyncErrCount) <= 16) {
                SdioLogHex32(fdo, "MAGISDIO: async TX err=", (ULONG)txSt);
            }
        }
        SdioUnlockMutex(&fdo->BusIoLock);
    }
    if (moreQueued) {
        MagiSdioEnqueueWorkItemSafe(fdo, fdo->TxWorkItem);
    }
    SdioUnlockMutex(&fdo->TxWorkLock);
}

_Use_decl_annotations_
static VOID MagiSdioRxPollTimer(_In_ WDFTIMER Timer)
{
    WDFDEVICE          dev = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(dev);
    KIRQL              oldIrql;
    if (!fdo) {
        return;
    }
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0 &&
        fdo->SdioDetected && fdo->FirmwareLoaded && fdo->RxWorkItem) {
        if (fdo->RxBackoffUntil != 0ULL) {
            ULONGLONG now = SdioQueryInterruptTimePrecise();
            if (now < fdo->RxBackoffUntil) {
                /* Re-arm one-shot timer for remaining delta so early wake never strands RX backoff. */
                ULONGLONG rem = fdo->RxBackoffUntil - now;
                if (rem < 10000ULL) {
                    rem = 10000ULL;
                }
                if (fdo->RxPollTimer) {
                    WdfTimerStart(fdo->RxPollTimer, -(LONGLONG)rem);
                }
                KeReleaseSpinLock(&fdo->PortLock, oldIrql);
                return;
            }
        }
        fdo->RxBackoffUntil = 0ULL;
        if (!fdo->HasInterruptResource) {
            /* Polling-only fallback when ACPI did not supply GSIV 89. */
            if (!fdo->RxWorkActive) {
                WdfWorkItemEnqueue(fdo->RxWorkItem);
            }
            if (fdo->RxPollTimer) {
                WdfTimerStart(fdo->RxPollTimer, WDF_REL_TIMEOUT_IN_MS(10));
            }
        } else if (fdo->IsRk3562Hw && fdo->Gpio0Base) {
            if (fdo->CpGpioCfg == 1u || fdo->CpGpioCfg == 2u) {
                /* SV6160LITE external GPIO IRQ modes 1 and 2 assert GPIO0_C5 active-HIGH
                 * (IRQF_TRIGGER_RISING); poll pin 21 at 5 ms with a 100 ms safety sweep. */
                BOOLEAN cpIrqAsserted = SdioReadGpio0(fdo, SKW_WIFI_CP_WAKE_PIN);
                fdo->ExtIrqPollDiv++;
                if (!fdo->RxWorkActive && (cpIrqAsserted || fdo->ExtIrqPollDiv >= 20u)) {
                    fdo->ExtIrqPollDiv = 0u;
                    WdfWorkItemEnqueue(fdo->RxWorkItem);
                }
                if (fdo->RxPollTimer) {
                    WdfTimerStart(fdo->RxPollTimer, WDF_REL_TIMEOUT_IN_MS(5));
                }
            } else {
                /* Mode 0 uses in-band DAT1 (GSIV 89); run only a low-rate 100 ms safety sweep
                 * instead of a 200 Hz timer tick. */
                if (!fdo->RxWorkActive) {
                    fdo->ExtIrqPollDiv = 0u;
                    WdfWorkItemEnqueue(fdo->RxWorkItem);
                }
                if (fdo->RxPollTimer) {
                    WdfTimerStart(fdo->RxPollTimer, WDF_REL_TIMEOUT_IN_MS(100));
                }
            }
        } else if (!fdo->RxWorkActive) {
            WdfWorkItemEnqueue(fdo->RxWorkItem);
        } else if (fdo->RxPollTimer) {
            /* Non-RK3562 one-shot recovery fired while RxWorkItem was still active; re-arm
             * a short fallback timer so GSIV 89 recovery can never be permanently dropped. */
            WdfTimerStart(fdo->RxPollTimer, WDF_REL_TIMEOUT_IN_MS(10));
        }
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);
}

_Use_decl_annotations_
static BOOLEAN MagiSdioEvtInterruptIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    WDFDEVICE          dev = WdfInterruptGetDevice(Interrupt);
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(dev);
    ULONG              mint;

    UNREFERENCED_PARAMETER(MessageID);

    if (!fdo || !fdo->SdioBase || InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) == 0) {
        return FALSE;
    }

    mint = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_MINTSTS));
    if (mint == 0xFFFFFFFFu || (mint & DWMMC_INT_SDIO) == 0u) {
        return FALSE;
    }

    /* Always mask & W1C level-triggered GSIV 89 to prevent IRQ storms even while BusActive == 0. */
    {
        ULONG mask = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
        if (mask == 0xFFFFFFFFu) {
            return FALSE;
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK), mask & ~DWMMC_INT_SDIO);
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
        /* APB posted-write readback barrier before GIC EOI. */
        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
    }
    if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
        InterlockedExchange(&fdo->RxIrqPending, 1);
        WdfInterruptQueueDpcForIsr(Interrupt);
    }
    return TRUE;
}

_Use_decl_annotations_
static VOID MagiSdioEvtInterruptDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx((WDFDEVICE)AssociatedObject);
    UNREFERENCED_PARAMETER(Interrupt);
    if (fdo) {
        MagiSdioEnqueueWorkItemSafe(fdo, fdo->RxWorkItem);
    }
}

/* ==================== GUID_MAGI_SDIO_INTERFACE Methods ==================== */

static VOID MagiSdioIfaceReference(_In_opt_ PVOID Context)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    if (pdoCtx && pdoCtx->Pdo && pdoCtx->Parent && pdoCtx->Parent->Device) {
        WdfObjectReference(pdoCtx->Parent->Device);
        WdfObjectReference(pdoCtx->Pdo);
        InterlockedIncrement(&pdoCtx->InterfaceRefs);
    }
}

static VOID MagiSdioIfaceDereference(_In_opt_ PVOID Context)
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

_IRQL_requires_max_(APC_LEVEL)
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
    SdioLockMutex(&fdo->PortRegLock);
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
        }
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);
    SdioUnlockMutex(&fdo->PortRegLock);
    return st;
}

_IRQL_requires_max_(APC_LEVEL)
static VOID MagiSdioIfaceUnregisterPort(_In_ PVOID Context, _In_ UCHAR Port)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    PMAGI_SDIO_FDO_CTX fdo;
    BOOLEAN            needWait = FALSE;
    KIRQL              oldIrql;

    if (!pdoCtx || !pdoCtx->Parent || !magisdio_port_allowed(pdoCtx->AllowedPortMask, Port)) {
        return;
    }
    NT_ASSERT(KeGetCurrentIrql() <= APC_LEVEL);
    if (KeGetCurrentIrql() > APC_LEVEL) {
        return;
    }

    fdo = pdoCtx->Parent;
    /* Serialize concurrent RegisterPort/UnregisterPort so every UnregisterPort guarantees callback drain. */
    SdioLockMutex(&fdo->PortRegLock);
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
        /* Re-initialize rundown strictly at <= APC_LEVEL while still holding PortRegLock
         * and before clearing Unregistering so the next RegisterPort can use it safely. */
        ExReInitializeRundownProtection(&fdo->Ports[Port].Rundown);
        KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
        fdo->Ports[Port].Callback      = NULL;
        fdo->Ports[Port].ClientCtx     = NULL;
        fdo->Ports[Port].OwnerPdoCtx   = NULL;
        fdo->Ports[Port].Unregistering = FALSE;
        KeReleaseSpinLock(&fdo->PortLock, oldIrql);
    }
    SdioUnlockMutex(&fdo->PortRegLock);
}

_IRQL_requires_(PASSIVE_LEVEL)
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
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    fdo = pdoCtx->Parent;
    /* Lock hierarchy: SvcOpLock -> BusIoLock -> PortLock (never taken by RX/TX/ISR/DPC/D0ExitPreInterruptsDisabled;
     * D0Exit acquires SvcOpLock -> BusIoLock after signaling BusStopEvent).
     * Single mutex serializes Wi-Fi and BT service transitions against CP's single op_service thread. */
    SdioLockMutex(&fdo->SvcOpLock);
    {
        PKEVENT readyEvt = &fdo->ServiceReadyEvent[(ULONG)Service];
        BOOLEAN waitForReady = FALSE;
        ULONG   startEpoch = 0u;

        SdioLockMutex(&fdo->BusIoLock);
        {
            BOOLEAN liveHw = (fdo->SdioBase && fdo->SdioDetected && fdo->FirmwareLoaded) ? TRUE : FALSE;
            if (InterlockedCompareExchange(&fdo->PendingSvcRestartMask, 0, 0) != 0) {
                if (Enable) {
                    st = STATUS_DEVICE_NOT_READY;
                } else if (!magisdio_svc_update(&fdo->SvcState, Service, false, &hwToggle, &hwEn)) {
                    st = STATUS_INVALID_DEVICE_STATE;
                } else if (hwToggle && !hwEn) {
                    KIRQL oldIrql;
                    InterlockedAnd(&fdo->PendingSvcRestartMask, ~(1L << (ULONG)Service));
                    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
                    MagiSdioResetServiceReadyLocked(fdo, Service);
                    KeReleaseSpinLock(&fdo->PortLock, oldIrql);
                    if (Service == MagiSdioServiceBt && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                        SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
                    }
                }
            } else if (!magisdio_svc_update(&fdo->SvcState, Service, Enable ? true : false, &hwToggle, &hwEn)) {
                st = STATUS_INVALID_DEVICE_STATE;
            } else if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0 || !liveHw) {
                if (Enable) {
                    /* Do not allow refcount to diverge from inactive or uninitialized hardware. */
                    bool dummyToggle = false, dummyEn = false;
                    (VOID)magisdio_svc_update(&fdo->SvcState, Service, false, &dummyToggle, &dummyEn);
                    st = STATUS_DEVICE_NOT_READY;
                } else if (hwToggle && !hwEn) {
                    KIRQL oldIrql;
                    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
                    MagiSdioResetServiceReadyLocked(fdo, Service);
                    KeReleaseSpinLock(&fdo->PortLock, oldIrql);
                    if (Service == MagiSdioServiceBt && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                        SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
                    }
                }
            } else if (hwToggle) {
                /* Both BusActive != 0 and liveHw == TRUE hold here. On SV6160LITE, service start
                 * writes 0x01 (Wi-Fi) or 0x04 (BT) directly to Fn0 0x01B0 and CP responds with
                 * WIFIREADY / BTREADY on Port 1 (LOOPCHECK). */
                UCHAR   svcCmd = magisdio_svc_cmd_byte(Service, hwEn);
                BOOLEAN hwOk;
                KIRQL   oldIrql;

                if (Service == MagiSdioServiceBt && hwEn && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                    SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, TRUE);
                }
                /* Atomically advance sequence & clear manual-reset event before issuing start/stop CMD52. */
                KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
                MagiSdioResetServiceReadyLocked(fdo, Service);
                KeReleaseSpinLock(&fdo->PortLock, oldIrql);

                SkwWakeCpIfAsleepLocked(fdo);
                hwOk = SdioCmd52Locked(fdo, TRUE, 0u, SKW_FN0_CP_SVC_CMD_REG, svcCmd, NULL);
                if (!hwOk) {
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
                } else {
                    SdioLogHex32(fdo, "MAGISDIO: SVC_CMD=", (ULONG)svcCmd);
                    if (hwEn) {
                        startEpoch   = fdo->BusPowerEpoch;
                        waitForReady = TRUE;
                    } else if (Service == MagiSdioServiceBt && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                        SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
                    }
                }
            }
        }
        SdioUnlockMutex(&fdo->BusIoLock);

        if (waitForReady) {
            PVOID         waitObjs[2];
            LARGE_INTEGER waitTimeout;
            NTSTATUS      waitSt;
            BOOLEAN       busStopped = FALSE;

            waitObjs[0] = readyEvt;
            waitObjs[1] = &fdo->BusStopEvent;

            /* Kick RxWorkItem once so Port 1 WIFIREADY/BTREADY is drained without waiting for poll. */
            MagiSdioEnqueueWorkItemSafe(fdo, fdo->RxWorkItem);
            waitTimeout.QuadPart = -((LONGLONG)MAGI_SDIO_MS_TO_100NS(2000u));
            waitSt = KeWaitForMultipleObjects(
                2u, waitObjs, WaitAny, Executive, KernelMode, FALSE, &waitTimeout, NULL);

            SdioLockMutex(&fdo->BusIoLock);
            busStopped = (waitSt == STATUS_WAIT_1 ||
                          fdo->BusPowerEpoch != startEpoch ||
                          InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0)
                             ? TRUE
                             : FALSE;
            if (waitSt != STATUS_WAIT_0 || busStopped) {
                bool  rbToggle = false, rbEn = false;
                KIRQL oldIrql;

                if (busStopped) {
                    SdioRamoopsLog(fdo, "MAGISDIO: SVC wait aborted (bus inactive)\n");
                } else {
                    SdioRamoopsLog(fdo, (Service == MagiSdioServiceWifi)
                                            ? "MAGISDIO: WIFIREADY timeout\n"
                                            : "MAGISDIO: BTREADY timeout\n");
                }
                if (magisdio_svc_update(&fdo->SvcState, Service, false, &rbToggle, &rbEn) &&
                    rbToggle && !rbEn) {
                    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
                    MagiSdioResetServiceReadyLocked(fdo, Service);
                    KeReleaseSpinLock(&fdo->PortLock, oldIrql);
                    /* Issue stopCmd only while BusActive != 0; if Dx resume is pending,
                     * MagiSdioD0EntryPostInterruptsEnabled sees refcount == 0 and skips restart. */
                    if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0 &&
                        InterlockedCompareExchange(&fdo->PendingSvcRestartMask, 0, 0) == 0 &&
                        InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) != 0 &&
                        fdo->BusPowerEpoch == startEpoch &&
                        fdo->SdioBase && fdo->SdioDetected && fdo->FirmwareLoaded) {
                        UCHAR stopCmd = magisdio_svc_cmd_byte(Service, false);
                        SkwWakeCpIfAsleepLocked(fdo);
                        (VOID)SdioCmd52Locked(fdo, TRUE, 0u, SKW_FN0_CP_SVC_CMD_REG, stopCmd, NULL);
                    }
                    if (Service == MagiSdioServiceBt && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                        SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
                    }
                }
                st = busStopped ? STATUS_DEVICE_NOT_READY : STATUS_IO_DEVICE_ERROR;
            }
            SdioUnlockMutex(&fdo->BusIoLock);
        }
    }
    SdioUnlockMutex(&fdo->SvcOpLock);
    return st;
}

_IRQL_requires_(PASSIVE_LEVEL)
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
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    fdo = pdoCtx->Parent;
    if (InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0 ||
        InterlockedCompareExchange(&fdo->PendingSvcRestartMask, 0, 0) != 0) {
        return STATUS_DEVICE_NOT_READY;
    }

    SdioLockMutex(&fdo->BusIoLock);
    st = (InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0 &&
          InterlockedCompareExchange(&fdo->PendingSvcRestartMask, 0, 0) == 0)
             ? MagiSdioTransmitLocked(fdo, Port, Data, Length)
             : STATUS_DEVICE_NOT_READY;
    SdioUnlockMutex(&fdo->BusIoLock);
    return st;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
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
    if (KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    fdo = pdoCtx->Parent;
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    if (!fdo->TxRing || !fdo->SdioDetected || !fdo->FirmwareLoaded ||
        InterlockedCompareExchange(&fdo->BusActive, 1, 1) == 0 ||
        InterlockedCompareExchange(&fdo->PendingSvcRestartMask, 0, 0) != 0) {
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

_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS MagiSdioIfaceQueryBusInfo(
    _In_ PVOID Context,
    _Inout_ PMAGI_SDIO_BUS_INFO OutInfo)
{
    PMAGI_SDIO_PDO_CTX pdoCtx = (PMAGI_SDIO_PDO_CTX)Context;
    PMAGI_SDIO_FDO_CTX fdo;
    KIRQL              oldIrql;

    if (KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!pdoCtx || !pdoCtx->Parent || !OutInfo || OutInfo->Size < sizeof(MAGI_SDIO_BUS_INFO)) {
        return STATUS_INVALID_PARAMETER;
    }

    {
        MAGI_SDIO_BUS_INFO tmp;
        fdo = pdoCtx->Parent;
        RtlZeroMemory(&tmp, sizeof(tmp));
        KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
        tmp.Size           = sizeof(MAGI_SDIO_BUS_INFO);
        tmp.VendorId       = fdo->SdioVid;
        tmp.DeviceId       = fdo->SdioPid;
        tmp.ClockKhz       = fdo->ClockKhz;
        tmp.BusWidth       = fdo->BusWidth;
        RtlCopyMemory(tmp.MacAddr, fdo->MacAddr, sizeof(tmp.MacAddr));
        tmp.SdioDetected   = fdo->SdioDetected;
        tmp.FirmwareLoaded = fdo->FirmwareLoaded;
        KeReleaseSpinLock(&fdo->PortLock, oldIrql);
        /* Write caller-supplied OutInfo at caller's IRQL (supports PagedPool at PASSIVE_LEVEL). */
        RtlCopyMemory(OutInfo, &tmp, sizeof(tmp));
    }
    return STATUS_SUCCESS;
}

/* ==================== Dynamic Child PDO Enumeration ==================== */

_Use_decl_annotations_
static NTSTATUS MagiSdioEvtChildListCreateDevice(
    _In_ WDFCHILDLIST ChildList,
    _In_ PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER IdentificationDescription,
    _In_ PWDFDEVICE_INIT ChildInit)
{
    PMAGI_SDIO_CHILD_IDENT      ident = CONTAINING_RECORD(IdentificationDescription, MAGI_SDIO_CHILD_IDENT, Header);
    WDFDEVICE                   parentDev = WdfChildListGetDevice(ChildList);
    PMAGI_SDIO_FDO_CTX          fdo = MagiSdioGetFdoCtx(parentDev);
    WDF_OBJECT_ATTRIBUTES       attrs;
    WDF_DEVICE_PNP_CAPABILITIES   pnpCaps;
    WDF_DEVICE_POWER_CAPABILITIES pwrCaps;
    WDF_QUERY_INTERFACE_CONFIG    qiCfg;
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
    pnpCaps.UniqueID      = WdfFalse;
    pnpCaps.SilentInstall = WdfTrue;
    pnpCaps.Address       = ident->ChildKind;
    pnpCaps.UINumber      = ident->ChildKind;
    WdfDeviceSetPnpCapabilities(pdo, &pnpCaps);

    WDF_DEVICE_POWER_CAPABILITIES_INIT(&pwrCaps);
    pwrCaps.DeviceState[PowerSystemWorking]   = PowerDeviceD0;
    pwrCaps.DeviceState[PowerSystemSleeping1] = PowerDeviceD3;
    pwrCaps.DeviceState[PowerSystemSleeping2] = PowerDeviceD3;
    pwrCaps.DeviceState[PowerSystemSleeping3] = PowerDeviceD3;
    pwrCaps.DeviceState[PowerSystemHibernate] = PowerDeviceD3;
    pwrCaps.DeviceState[PowerSystemShutdown]  = PowerDeviceD3;
    WdfDeviceSetPowerCapabilities(pdo, &pwrCaps);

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

    RtlZeroMemory(&wifiId, sizeof(wifiId));
    RtlZeroMemory(&btId, sizeof(btId));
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

static VOID MagiSdioRecordDiag(
    _In_ WDFDEVICE Device,
    _In_ ULONG VerId,
    _In_ BOOLEAN SdioDetected,
    _In_ BOOLEAN FirmwareLoaded,
    _In_ ULONG BootReadyMs,
    _In_ UCHAR CpGpioCfg,
    _In_ NTSTATUS EnumStatus)
{
    WDFKEY             hKey = NULL;
    PMAGI_SDIO_FDO_CTX fdo  = Device ? MagiSdioGetFdoCtx(Device) : NULL;
    DECLARE_CONST_UNICODE_STRING(uVerId, L"VerId");
    DECLARE_CONST_UNICODE_STRING(uSdio, L"SdioDetected");
    DECLARE_CONST_UNICODE_STRING(uFw, L"FirmwareLoaded");
    DECLARE_CONST_UNICODE_STRING(uBootMs, L"BootReadyMs");
    DECLARE_CONST_UNICODE_STRING(uCpGpio, L"CpGpioCfg");
    DECLARE_CONST_UNICODE_STRING(uCpReady, L"CpReady");
    DECLARE_CONST_UNICODE_STRING(uEnum, L"EnumStatus");
    DECLARE_CONST_UNICODE_STRING(uChipIdW0, L"ChipIdW0");
    DECLARE_CONST_UNICODE_STRING(uTmoPseg, L"BootTmoPseg");
    DECLARE_CONST_UNICODE_STRING(uTmoRint, L"BootTmoRint");
    DECLARE_CONST_UNICODE_STRING(uPreRint, L"BootPreRint");
    DECLARE_CONST_UNICODE_STRING(uGpio0Ext, L"BootGpio0Ext");
    DECLARE_CONST_UNICODE_STRING(uAon0, L"CpAonTick0");
    DECLARE_CONST_UNICODE_STRING(uAon1, L"CpAonTick1");
    DECLARE_CONST_UNICODE_STRING(uTrace0, L"CpBootTrace0");
    DECLARE_CONST_UNICODE_STRING(uMainStg, L"CpMainStage");
    DECLARE_CONST_UNICODE_STRING(uDramB, L"DramBytes");
    DECLARE_CONST_UNICODE_STRING(uIramB, L"IramBytes");

    if (!Device) {
        return;
    }
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Device,
            PLUGPLAY_REGKEY_DEVICE,
            KEY_SET_VALUE,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey))) {
        (VOID)WdfRegistryAssignULong(hKey, &uVerId, VerId);
        (VOID)WdfRegistryAssignULong(hKey, &uSdio, SdioDetected ? 1u : 0u);
        (VOID)WdfRegistryAssignULong(hKey, &uFw, FirmwareLoaded ? 1u : 0u);
        (VOID)WdfRegistryAssignULong(hKey, &uBootMs, BootReadyMs);
        (VOID)WdfRegistryAssignULong(hKey, &uCpGpio, (ULONG)CpGpioCfg);
        (VOID)WdfRegistryAssignULong(hKey, &uCpReady, (fdo && InterlockedCompareExchange(&fdo->CpReady, 1, 1) != 0) ? 1u : 0u);
        (VOID)WdfRegistryAssignULong(hKey, &uEnum, (ULONG)EnumStatus);
        if (fdo) {
            ULONG chipIdW0, tmoPseg, tmoRint, preRint, gpio0Ext, aon0, aon1, trace0, mainStg, dramB, iramB;
            SdioLockMutex(&fdo->BusIoLock);
            chipIdW0 = fdo->DiagChipIdW0;
            tmoPseg  = fdo->DiagBootTmoPseg;
            tmoRint  = fdo->DiagBootTmoRint;
            preRint  = fdo->DiagBootPreRint;
            gpio0Ext = fdo->DiagBootGpio0Ext;
            aon0     = fdo->DiagCpAonTick0;
            aon1     = fdo->DiagCpAonTick1;
            trace0   = fdo->DiagCpBootTrace0;
            mainStg  = fdo->DiagCpMainStage;
            dramB    = fdo->DiagDramBytes;
            iramB    = fdo->DiagIramBytes;
            SdioUnlockMutex(&fdo->BusIoLock);
            (VOID)WdfRegistryAssignULong(hKey, &uChipIdW0, chipIdW0);
            (VOID)WdfRegistryAssignULong(hKey, &uTmoPseg, tmoPseg);
            (VOID)WdfRegistryAssignULong(hKey, &uTmoRint, tmoRint);
            (VOID)WdfRegistryAssignULong(hKey, &uPreRint, preRint);
            (VOID)WdfRegistryAssignULong(hKey, &uGpio0Ext, gpio0Ext);
            (VOID)WdfRegistryAssignULong(hKey, &uAon0, aon0);
            (VOID)WdfRegistryAssignULong(hKey, &uAon1, aon1);
            (VOID)WdfRegistryAssignULong(hKey, &uTrace0, trace0);
            (VOID)WdfRegistryAssignULong(hKey, &uMainStg, mainStg);
            (VOID)WdfRegistryAssignULong(hKey, &uDramB, dramB);
            (VOID)WdfRegistryAssignULong(hKey, &uIramB, iramB);
        }
        WdfRegistryClose(hKey);
    }
}

_Use_decl_annotations_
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

    SdioLockMutex(&fdo->BusIoLock);
    for (i = 0u; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (!desc) {
            continue;
        }
        if (desc->Type == CmResourceTypeMemory && !fdo->SdioBase && desc->u.Memory.Length >= 0x204u) {
            fdo->SdioBase = (volatile UCHAR *)MmMapIoSpaceEx(
                desc->u.Memory.Start, desc->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
            if (!fdo->SdioBase) {
                SdioUnlockMutex(&fdo->BusIoLock);
                MagiSdioRecordDiag(Device, 0u, FALSE, FALSE, 0u, 0u, STATUS_INSUFFICIENT_RESOURCES);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            fdo->SdioLen    = desc->u.Memory.Length;
            fdo->IsRk3562Hw = ((ULONGLONG)desc->u.Memory.Start.QuadPart == RK3562_SDMMC1_PHYS)
                                  ? TRUE
                                  : FALSE;
        } else if (desc->Type == CmResourceTypeInterrupt) {
            fdo->HasInterruptResource = TRUE;
        }
    }

    if (!fdo->SdioBase) {
        SdioUnlockMutex(&fdo->BusIoLock);
        MagiSdioRecordDiag(Device, 0u, FALSE, FALSE, 0u, 0u, STATUS_DEVICE_CONFIGURATION_ERROR);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (fdo->IsRk3562Hw && !fdo->RamoopsBase) {
        PHYSICAL_ADDRESS ramPhys;
        volatile MAGI_SDIO_PRAM * mapped;
        KIRQL oldIrql;
        ramPhys.QuadPart = (LONGLONG)MAGI_SDIO_RAMOOPS_BASE;
        mapped = (volatile MAGI_SDIO_PRAM *)MmMapIoSpaceEx(
            ramPhys, MAGI_SDIO_RAMOOPS_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (mapped) {
            KeAcquireSpinLock(&g_MagiSdioRamoopsLock, &oldIrql);
            fdo->RamoopsBase = mapped;
            KeReleaseSpinLock(&g_MagiSdioRamoopsLock, oldIrql);
        }
    }
    if (fdo->IsRk3562Hw && !fdo->Gpio0Base) {
        gpioPhys.QuadPart = (LONGLONG)RK3562_GPIO0_PHYS;
        fdo->Gpio0Base = (volatile UCHAR *)MmMapIoSpaceEx(gpioPhys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        if (!fdo->Gpio0Base) {
            SdioRamoopsLog(fdo, "MAGISDIO: GPIO0 MMIO map failed\n");
            SdioUnlockMutex(&fdo->BusIoLock);
            MagiSdioRecordDiag(Device, 0u, FALSE, FALSE, 0u, 0u, STATUS_INSUFFICIENT_RESOURCES);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        fdo->Gpio0Len = 0x1000u;
    }
    if (fdo->IsRk3562Hw && !fdo->PeriCruBase) {
        PHYSICAL_ADDRESS cruPhys;
        cruPhys.QuadPart = (LONGLONG)RK3562_PERICRU_PHYS;
        fdo->PeriCruBase = (volatile UCHAR *)MmMapIoSpaceEx(cruPhys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        if (!fdo->PeriCruBase) {
            SdioRamoopsLog(fdo, "MAGISDIO: PERICRU MMIO map failed\n");
            SdioUnlockMutex(&fdo->BusIoLock);
            MagiSdioRecordDiag(Device, 0u, FALSE, FALSE, 0u, 0u, STATUS_INSUFFICIENT_RESOURCES);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        fdo->PeriCruLen = 0x1000u;
    }
    if (fdo->IsRk3562Hw && !fdo->Gpio1IocBase) {
        PHYSICAL_ADDRESS iocPhys;
        iocPhys.QuadPart = (LONGLONG)RK3562_GPIO1_IOC_PHYS;
        fdo->Gpio1IocBase = (volatile UCHAR *)MmMapIoSpaceEx(iocPhys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        if (!fdo->Gpio1IocBase) {
            SdioRamoopsLog(fdo, "MAGISDIO: GPIO1_IOC MMIO map failed\n");
            SdioUnlockMutex(&fdo->BusIoLock);
            MagiSdioRecordDiag(Device, 0u, FALSE, FALSE, 0u, 0u, STATUS_INSUFFICIENT_RESOURCES);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        fdo->Gpio1IocLen = 0x1000u;
    }
    if (fdo->IsRk3562Hw && !fdo->Gpio0IocBase) {
        PHYSICAL_ADDRESS ioc0Phys;
        ioc0Phys.QuadPart = (LONGLONG)RK3562_GPIO0_IOC_PHYS;
        fdo->Gpio0IocBase = (volatile UCHAR *)MmMapIoSpaceEx(ioc0Phys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        if (!fdo->Gpio0IocBase) {
            SdioRamoopsLog(fdo, "MAGISDIO: GPIO0_IOC MMIO map failed\n");
            SdioUnlockMutex(&fdo->BusIoLock);
            MagiSdioRecordDiag(Device, 0u, FALSE, FALSE, 0u, 0u, STATUS_INSUFFICIENT_RESOURCES);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        fdo->Gpio0IocLen = 0x1000u;
    }

    /* Cache external board-extracted SWT6621S vendor firmware blobs in NonPagedPool during
     * PrepareHardware so D0Entry never touches disk. Vendor blobs are non-redistributable
     * and intentionally staged outside the PnpLockdown=1 Driver Store (%13%) package. */
    if (!fdo->FwDramBuf) {
        (VOID)SkwCacheFirmwareBlob(
            L"\\SystemRoot\\System32\\drivers\\MagiFw\\SWT6621S_DRAM_SDIO.bin",
            &fdo->FwDramBuf,
            &fdo->FwDramLen,
            &fdo->FwDramPadded);
    }
    if (!fdo->FwIramBuf) {
        if (SkwCacheFirmwareBlob(
                L"\\SystemRoot\\System32\\drivers\\MagiFw\\SWT6621S_IRAM_SDIO.bin",
                &fdo->FwIramBuf,
                &fdo->FwIramLen,
                &fdo->FwIramPadded) &&
            fdo->FwIramBuf && fdo->FwIramLen >= 0x100u) {
            /* Patch optional NV calibration header strictly once into IRAM between LE32 0x4E565354 ("TSVN") and 0x4E564544 ("DEVN"). */
            PUCHAR nvBuf = NULL;
            ULONG  nvLen = 0u;
            ULONG  nvPad = 0u;
            if (SkwCacheFirmwareBlob(
                    L"\\SystemRoot\\System32\\drivers\\MagiFw\\SWT6621S_NV_SDIO.bin",
                    &nvBuf,
                    &nvLen,
                    &nvPad)) {
                BOOLEAN nvApplied = magisdio_patch_iram_nv(
                                        fdo->FwIramBuf, fdo->FwIramLen, nvBuf, nvLen)
                                        ? TRUE
                                        : FALSE;
                SdioRamoopsLog(fdo, nvApplied ? "MAGISDIO: IRAM NV patched\n" : "MAGISDIO: IRAM NV invalid\n");
                if (nvBuf) {
                    ExFreePoolWithTag(nvBuf, MAGI_SDIO_POOL_TAG);
                }
            }
        }
    }

    {
        ULONG   diagVerId  = 0u;
        ULONG   diagBootMs = 0u;
        UCHAR   diagCpGpio = 0u;
        BOOLEAN diagSdio   = FALSE;
        BOOLEAN diagFw     = FALSE;
        KIRQL   oldIrql;

        NTSTATUS probeSt = SdioPowerAndProbeLocked(fdo);
        fdo->NeedHardwareReinit = FALSE;
        diagVerId  = fdo->VerId;
        diagBootMs = fdo->BootReadyMs;
        KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
        diagCpGpio = fdo->CpGpioCfg;
        diagSdio   = fdo->SdioDetected;
        diagFw     = fdo->FirmwareLoaded;
        KeReleaseSpinLock(&fdo->PortLock, oldIrql);
        SdioUnlockMutex(&fdo->BusIoLock);

        if (!NT_SUCCESS(probeSt)) {
            MagiSdioRecordDiag(Device, diagVerId, diagSdio, diagFw, diagBootMs, diagCpGpio, probeSt);
            SdioLogHex32(fdo, "MAGISDIO: controller bringup fail=", (ULONG)probeSt);
            return probeSt;
        }

        {
            NTSTATUS enumSt = MagiSdioEnumerateChildren(fdo);
            MagiSdioRecordDiag(Device, diagVerId, diagSdio, diagFw, diagBootMs, diagCpGpio, enumSt);
            if (!NT_SUCCESS(enumSt)) {
                SdioLogHex32(fdo, "MAGISDIO: EnumChildren fail=", (ULONG)enumSt);
                return enumSt;
            }
        }
    }
    SdioRamoopsLog(fdo, "MAGISDIO: PrepareHardware OK\n");
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiSdioD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(Device);
    NTSTATUS           resumeSt = STATUS_SUCCESS;
    UNREFERENCED_PARAMETER(PreviousState);

    /* Re-initialize DW-MSHC, card, and cached firmware when resuming from Dx. Active CP services
     * are restarted in MagiSdioD0EntryPostInterruptsEnabled once BusActive == 1 and interrupts are enabled. */
    SdioLockMutex(&fdo->BusIoLock);
    if (fdo->NeedHardwareReinit && fdo->SdioBase) {
        BOOLEAN  hadCachedFw  = (fdo->FwDramBuf != NULL && fdo->FwIramBuf != NULL) ? TRUE : FALSE;
        BOOLEAN  hadActiveSvc = (magisdio_svc_mask(&fdo->SvcState) != 0u) ? TRUE : FALSE;
        NTSTATUS probeSt;
        KIRQL    oldIrql;

        InterlockedExchange(&fdo->PendingSvcRestartMask, 0);
        fdo->BootRxPending      = FALSE;
        fdo->PendingIntExtAck   = FALSE;
        fdo->PendingAckCpSeq    = 0u;
        fdo->HasPendingAckCpSeq = FALSE;
        KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
        fdo->SdioDetected   = FALSE;
        fdo->FirmwareLoaded = FALSE;
        MagiSdioResetAllServiceReadyLocked(fdo);
        KeReleaseSpinLock(&fdo->PortLock, oldIrql);
        InterlockedExchange(&fdo->CpReady, 0);

        probeSt = SdioPowerAndProbeLocked(fdo);
        if (NT_SUCCESS(probeSt) && fdo->SdioDetected && fdo->FirmwareLoaded) {
            LONG restartMask = hadActiveSvc ? (LONG)magisdio_svc_mask(&fdo->SvcState) : 0;
            InterlockedExchange(&fdo->PendingSvcRestartMask, restartMask);
        } else if (!NT_SUCCESS(probeSt) || hadCachedFw || hadActiveSvc || !fdo->SdioDetected) {
            RtlZeroMemory(&fdo->SvcState, sizeof(fdo->SvcState));
            SdioCleanupFailedProbeLocked(fdo);
            if (!NT_SUCCESS(probeSt)) {
                resumeSt = probeSt;
            } else if (hadCachedFw || hadActiveSvc) {
                resumeSt = STATUS_IO_DEVICE_ERROR;
            }
        } else {
            /* FW-absent resume with healthy detected card and no active services: preserve bus info. */
            RtlZeroMemory(&fdo->SvcState, sizeof(fdo->SvcState));
        }
        if (NT_SUCCESS(resumeSt)) {
            fdo->NeedHardwareReinit = FALSE;
        }
    }
    if (NT_SUCCESS(resumeSt)) {
        /* KMDF connects interrupts prior to EvtDeviceD0Entry only when an interrupt resource was assigned.
         * Update InterruptConnected and clear BusStopEvent INSIDE BusIoLock (before DIRQL
         * EvtInterruptEnable sets BusActive = 1) so no BusActive == 1 && BusStopEvent == SIGNALED
         * window exists; if EvtInterruptEnable fails, KMDF invokes D0Exit which re-signals BusStopEvent. */
        KIRQL oldIrql;
        if (fdo->HasInterruptResource) {
            InterlockedExchange(&fdo->InterruptConnected, 1);
            KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
            KeClearEvent(&fdo->BusStopEvent);
            KeReleaseSpinLock(&fdo->PortLock, oldIrql);
        } else {
            InterlockedExchange(&fdo->InterruptConnected, 0);
            KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
            InterlockedExchange(&fdo->BusActive, 1);
            KeClearEvent(&fdo->BusStopEvent);
            KeReleaseSpinLock(&fdo->PortLock, oldIrql);
        }
    }
    SdioUnlockMutex(&fdo->BusIoLock);

    return resumeSt;
}

_Use_decl_annotations_
static NTSTATUS MagiSdioD0EntryPostInterruptsEnabled(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(Device);
    NTSTATUS           svcSt = STATUS_SUCCESS;
    LONG               pendingMask;
    KIRQL              oldIrql;
    UNREFERENCED_PARAMETER(PreviousState);

    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    InterlockedExchange(&fdo->BusActive, 1);
    KeClearEvent(&fdo->BusStopEvent);
    if (fdo->SdioBase &&
        InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) != 0 &&
        fdo->SdioDetected && fdo->FirmwareLoaded && fdo->RxPollTimer &&
        fdo->RxBackoffUntil == 0ULL) {
        /* Start RX polling BEFORE Dx service restart so RxWorkItem can drain WIFIREADY/BTREADY. */
        fdo->ExtIrqPollDiv = 20u;
        WdfTimerStart(fdo->RxPollTimer, WDF_REL_TIMEOUT_IN_MS(5));
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);

    /* Restart active CP services after Dx resume under SvcOpLock (SvcOpLock -> BusIoLock -> PortLock)
     * while PendingSvcRestartMask blocks concurrent child I/O until restart completes. */
    SdioLockMutex(&fdo->SvcOpLock);
    pendingMask = InterlockedCompareExchange(&fdo->PendingSvcRestartMask, 0, 0);
    if (pendingMask != 0) {
        ULONG svcIdx;
        ULONG startedMask = 0u;
        for (svcIdx = 0u; svcIdx < (ULONG)MagiSdioServiceCount; svcIdx++) {
            MAGI_SDIO_SERVICE svc = (MAGI_SDIO_SERVICE)svcIdx;
            UCHAR             svcCmd = magisdio_svc_cmd_byte(svc, true);
            BOOLEAN           cmdSent = FALSE;
            BOOLEAN           svcOk   = FALSE;

            if ((pendingMask & (1L << svcIdx)) == 0) {
                continue;
            }

            SdioLockMutex(&fdo->BusIoLock);
            if (fdo->SdioBase && fdo->SdioDetected && fdo->FirmwareLoaded &&
                fdo->SvcState.refcount[svcIdx] > 0u) {
                KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
                MagiSdioResetServiceReadyLocked(fdo, svc);
                KeReleaseSpinLock(&fdo->PortLock, oldIrql);
                if (svc == MagiSdioServiceBt && fdo->IsRk3562Hw && fdo->Gpio0Base) {
                    SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, TRUE);
                }
                SkwWakeCpIfAsleepLocked(fdo);
                if (SdioCmd52Locked(fdo, TRUE, 0u, SKW_FN0_CP_SVC_CMD_REG, svcCmd, NULL)) {
                    cmdSent = TRUE;
                }
            } else {
                /* Refcount already dropped or bus not ready; skip without error if refcount == 0. */
                if (fdo->SvcState.refcount[svcIdx] == 0u) {
                    svcOk = TRUE;
                }
            }
            SdioUnlockMutex(&fdo->BusIoLock);

            if (cmdSent) {
                PVOID         waitObjs[2];
                LARGE_INTEGER waitTimeout;
                NTSTATUS      waitSt;

                KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
                if (fdo->RxWorkItem && InterlockedCompareExchange(&fdo->BusActive, 1, 1) != 0) {
                    WdfWorkItemEnqueue(fdo->RxWorkItem);
                }
                KeReleaseSpinLock(&fdo->PortLock, oldIrql);

                waitObjs[0]          = &fdo->ServiceReadyEvent[svcIdx];
                waitObjs[1]          = &fdo->BusStopEvent;
                waitTimeout.QuadPart = -(LONGLONG)MAGI_SDIO_MS_TO_100NS(2000u);
                waitSt = KeWaitForMultipleObjects(
                    2u, waitObjs, WaitAny, Executive, KernelMode, FALSE, &waitTimeout, NULL);
                if (waitSt == STATUS_WAIT_0) {
                    svcOk = TRUE;
                    startedMask |= (1u << svcIdx);
                }
            }

            if (!svcOk) {
                ULONG rbIdx;
                SdioLockMutex(&fdo->BusIoLock);
                SdioLogHex32(fdo, "MAGISDIO: D0Entry SVC fail=", (ULONG)svcCmd);
                for (rbIdx = 0u; rbIdx < (ULONG)MagiSdioServiceCount; rbIdx++) {
                    if ((startedMask & (1u << rbIdx)) != 0u || (rbIdx == svcIdx && cmdSent)) {
                        UCHAR stopCmd = magisdio_svc_cmd_byte((MAGI_SDIO_SERVICE)rbIdx, false);
                        SkwWakeCpIfAsleepLocked(fdo);
                        (VOID)SdioCmd52Locked(fdo, TRUE, 0u, SKW_FN0_CP_SVC_CMD_REG, stopCmd, NULL);
                    }
                }
                if (fdo->IsRk3562Hw && fdo->Gpio0Base) {
                    SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
                }
                /* Never call SdioCleanupFailedProbeLocked while GSIV 89 is live; clear BusActive and
                 * let KMDF unwind cleanly through D0ExitPreInterruptsDisabled -> EvtInterruptDisable -> D0Exit. */
                KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
                InterlockedExchange(&fdo->BusActive, 0);
                KeSetEvent(&fdo->BusStopEvent, IO_NO_INCREMENT, FALSE);
                MagiSdioResetAllServiceReadyLocked(fdo);
                KeReleaseSpinLock(&fdo->PortLock, oldIrql);
                RtlZeroMemory(&fdo->SvcState, sizeof(fdo->SvcState));
                InterlockedExchange(&fdo->PendingSvcRestartMask, 0);
                SdioUnlockMutex(&fdo->BusIoLock);
                svcSt = STATUS_IO_DEVICE_ERROR;
                break;
            }
        }
        if (NT_SUCCESS(svcSt)) {
            InterlockedExchange(&fdo->PendingSvcRestartMask, 0);
        }
    }
    SdioUnlockMutex(&fdo->SvcOpLock);

    return svcSt;
}

_Use_decl_annotations_
static NTSTATUS MagiSdioD0ExitPreInterruptsDisabled(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(Device);
    KIRQL              oldIrql;
    UNREFERENCED_PARAMETER(TargetState);

    /* Atomically clear BusActive and flush TxRing under PortLock so no callback can re-arm timers/work items. */
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    InterlockedExchange(&fdo->BusActive, 0);
    KeSetEvent(&fdo->BusStopEvent, IO_NO_INCREMENT, FALSE);
    MagiSdioResetAllServiceReadyLocked(fdo);
    if (fdo->TxRing) {
        fdo->TxRing->Head  = 0u;
        fdo->TxRing->Tail  = 0u;
        fdo->TxRing->Count = 0u;
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);

    /* Mask & W1C SDIO card IRQ while interrupt is still connected to quiesce ISR before draining. */
    if (fdo->Interrupt && InterlockedCompareExchange(&fdo->InterruptConnected, 1, 1) != 0) {
        WdfInterruptAcquireLock(fdo->Interrupt);
        if (fdo->SdioBase && InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) != 0) {
            ULONG mask = READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
            if (mask != 0xFFFFFFFFu) {
                WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK), mask & ~DWMMC_INT_SDIO);
                WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_RINTSTS), DWMMC_INT_SDIO);
                (VOID)READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
            }
        }
        WdfInterruptReleaseLock(fdo->Interrupt);
    }

    if (fdo->RxPollTimer) {
        WdfTimerStop(fdo->RxPollTimer, TRUE);
    }
    KeFlushQueuedDpcs();

    /* Drain both work items and synchronous bus I/O BEFORE EvtInterruptDisable disconnects GSIV 89. */
    if (fdo->RxWorkItem) {
        WdfWorkItemFlush(fdo->RxWorkItem);
    }
    if (fdo->TxWorkItem) {
        WdfWorkItemFlush(fdo->TxWorkItem);
    }
    if (fdo->RxPollTimer) {
        WdfTimerStop(fdo->RxPollTimer, TRUE);
    }
    SdioLockMutex(&fdo->BusIoLock);
    InterlockedExchange(&fdo->InterruptConnected, 0);
    SdioUnlockMutex(&fdo->BusIoLock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiSdioD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_SDIO_FDO_CTX fdo = MagiSdioGetFdoCtx(Device);
    KIRQL              oldIrql;
    UNREFERENCED_PARAMETER(TargetState);

    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    InterlockedExchange(&fdo->BusActive, 0);
    KeSetEvent(&fdo->BusStopEvent, IO_NO_INCREMENT, FALSE);
    MagiSdioResetAllServiceReadyLocked(fdo);
    if (fdo->TxRing) {
        fdo->TxRing->Head  = 0u;
        fdo->TxRing->Tail  = 0u;
        fdo->TxRing->Count = 0u;
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);

    if (fdo->RxPollTimer) {
        WdfTimerStop(fdo->RxPollTimer, TRUE);
    }
    KeFlushQueuedDpcs();

    if (fdo->RxWorkItem) {
        WdfWorkItemFlush(fdo->RxWorkItem);
    }
    if (fdo->TxWorkItem) {
        WdfWorkItemFlush(fdo->TxWorkItem);
    }
    if (fdo->RxPollTimer) {
        WdfTimerStop(fdo->RxPollTimer, TRUE);
    }

    /* Clear interrupt flags BEFORE any BusIoLock MMIO so DwMmcResetCtrlLocked cannot call
     * WdfInterruptAcquireLock if KMDF skipped EvtInterruptDisable after an EvtInterruptEnable failure. */
    InterlockedExchange(&fdo->InterruptEnabled, 0);
    InterlockedExchange(&fdo->InterruptConnected, 0);

    /* Barrier 1 (SvcOpLock): drain any prior-epoch SetServiceState woken by BusStopEvent before Dx teardown. */
    SdioLockMutex(&fdo->SvcOpLock);
    SdioUnlockMutex(&fdo->SvcOpLock);

    /* Barrier 2 (BusIoLock): wait for any in-flight synchronous SendPortPacket MMIO to finish, then power down Dx. */
    SdioLockMutex(&fdo->BusIoLock);
    if (fdo->SdioBase && InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) != 0) {
        BOOLEAN wasDetected;
        KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
        wasDetected = fdo->SdioDetected;
        KeReleaseSpinLock(&fdo->PortLock, oldIrql);
        if (wasDetected &&
            READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_STATUS)) != 0xFFFFFFFFu) {
            (VOID)SdioCmd52Locked(fdo, TRUE, 0u, SKW_FN0_CCCR_IEN_REG, 0x00u, NULL);
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CLKENA), 0u);
        (VOID)DwMmcUpdateClockNoWaitPrvLocked(fdo);
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_PWREN), 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CTYPE), 0u);
    }
    InterlockedExchange(&fdo->SdioMmioReady, 0);
    if (fdo->IsRk3562Hw && fdo->Gpio0Base) {
        SdioSetGpio0(fdo, SKW_WIFI_HOST_WAKE_PIN, FALSE);
        SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
        SdioSetGpio0(fdo, SKW_WIFI_RST_PIN, FALSE);
    }
    InterlockedExchange(&fdo->RxIrqPending, 0);
    fdo->RxNextPktNum         = 0u;
    fdo->LastCpIrqSeq         = 0u;
    fdo->HasCpIrqSeq          = FALSE;
    fdo->BootReadyMs          = 0u;
    fdo->ConsecutiveEmptyDat1 = 0u;
    fdo->BusPowerEpoch++;
    fdo->NeedHardwareReinit   = TRUE;
    InterlockedExchange(&fdo->PendingSvcRestartMask, 0);
    fdo->BootRxPending        = FALSE;
    fdo->PendingIntExtAck     = FALSE;
    fdo->PendingAckCpSeq      = 0u;
    fdo->HasPendingAckCpSeq   = FALSE;
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    fdo->SdioDetected   = FALSE;
    fdo->FirmwareLoaded = FALSE;
    fdo->SdioVid        = 0u;
    fdo->SdioPid        = 0u;
    fdo->ClockKhz       = 0u;
    fdo->BusWidth       = 0u;
    fdo->ExtIrqPollDiv  = 0u;
    fdo->RxBackoffUntil = 0ULL;
    fdo->RxWorkActive   = FALSE;
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);
    InterlockedExchange(&fdo->CpReady, 0);
    InterlockedExchange(&fdo->InterruptConnected, 0);
    SdioUnlockMutex(&fdo->BusIoLock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiSdioReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_SDIO_FDO_CTX        fdo = MagiSdioGetFdoCtx(Device);
    volatile UCHAR *          sdioBase = NULL;
    SIZE_T                    sdioLen  = 0u;
    volatile UCHAR *          gpioBase     = NULL;
    SIZE_T                    gpioLen      = 0u;
    volatile UCHAR *          periCruBase  = NULL;
    SIZE_T                    periCruLen   = 0u;
    volatile UCHAR *          gpio1IocBase = NULL;
    SIZE_T                    gpio1IocLen  = 0u;
    volatile UCHAR *          gpio0IocBase = NULL;
    SIZE_T                    gpio0IocLen  = 0u;
    volatile MAGI_SDIO_PRAM * ramoopsBase = NULL;
    KIRQL                     oldIrql;

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    InterlockedExchange(&fdo->BusActive, 0);
    KeSetEvent(&fdo->BusStopEvent, IO_NO_INCREMENT, FALSE);
    MagiSdioResetAllServiceReadyLocked(fdo);
    if (fdo->TxRing) {
        fdo->TxRing->Head  = 0u;
        fdo->TxRing->Tail  = 0u;
        fdo->TxRing->Count = 0u;
    }
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);

    InterlockedExchange(&fdo->InterruptEnabled, 0);
    InterlockedExchange(&fdo->InterruptConnected, 0);
    if (fdo->RxPollTimer) {
        WdfTimerStop(fdo->RxPollTimer, TRUE);
    }
    KeFlushQueuedDpcs();
    if (fdo->RxWorkItem) {
        WdfWorkItemFlush(fdo->RxWorkItem);
    }
    if (fdo->TxWorkItem) {
        WdfWorkItemFlush(fdo->TxWorkItem);
    }
    if (fdo->RxPollTimer) {
        WdfTimerStop(fdo->RxPollTimer, TRUE);
    }

    SdioLockMutex(&fdo->BusIoLock);
    if (fdo->SdioBase && InterlockedCompareExchange(&fdo->SdioMmioReady, 1, 1) != 0) {
        BOOLEAN wasDetected;
        KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
        wasDetected = fdo->SdioDetected;
        KeReleaseSpinLock(&fdo->PortLock, oldIrql);
        if (wasDetected &&
            READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_STATUS)) != 0xFFFFFFFFu) {
            (VOID)SdioCmd52Locked(fdo, TRUE, 0u, SKW_FN0_CCCR_IEN_REG, 0x00u, NULL);
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK), 0u);
        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_INTMASK));
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CLKENA), 0u);
        (VOID)DwMmcUpdateClockNoWaitPrvLocked(fdo);
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_PWREN), 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(fdo->SdioBase + DWMMC_CTYPE), 0u);
    }
    InterlockedExchange(&fdo->SdioMmioReady, 0);
    if (fdo->IsRk3562Hw && fdo->Gpio0Base) {
        SdioSetGpio0(fdo, SKW_WIFI_HOST_WAKE_PIN, FALSE);
        SdioSetGpio0(fdo, SKW_BT_WAKE_PIN, FALSE);
        SdioSetGpio0(fdo, SKW_WIFI_RST_PIN, FALSE);
    }
    RtlZeroMemory(&fdo->SvcState, sizeof(fdo->SvcState));
    InterlockedExchange(&fdo->RxIrqPending, 0);
    fdo->RxNextPktNum         = 0u;
    fdo->LastCpIrqSeq         = 0u;
    fdo->HasCpIrqSeq          = FALSE;
    fdo->BootReadyMs          = 0u;
    fdo->ConsecutiveEmptyDat1 = 0u;
    InterlockedExchange(&fdo->RxDecodeErrCount, 0);
    InterlockedExchange(&fdo->TxAsyncErrCount, 0);
    fdo->HasInterruptResource = FALSE;
    fdo->NeedHardwareReinit   = FALSE;
    InterlockedExchange(&fdo->PendingSvcRestartMask, 0);
    fdo->BootRxPending        = FALSE;
    fdo->PendingIntExtAck     = FALSE;
    fdo->PendingAckCpSeq      = 0u;
    fdo->HasPendingAckCpSeq   = FALSE;
    fdo->VerId                = 0u;
    fdo->BusPowerEpoch++;
    KeAcquireSpinLock(&fdo->PortLock, &oldIrql);
    fdo->CpGpioCfg            = 0u;
    fdo->SdioDetected         = FALSE;
    fdo->FirmwareLoaded       = FALSE;
    fdo->SdioVid              = 0u;
    fdo->SdioPid              = 0u;
    fdo->ExtIrqPollDiv        = 0u;
    fdo->RxBackoffUntil       = 0ULL;
    fdo->RxWorkActive         = FALSE;
    fdo->ClockKhz             = 0u;
    fdo->BusWidth             = 0u;
    KeReleaseSpinLock(&fdo->PortLock, oldIrql);
    InterlockedExchange(&fdo->CpReady, 0);
    fdo->IsRk3562Hw           = FALSE;
    KeAcquireSpinLock(&g_MagiSdioRamoopsLock, &oldIrql);
    ramoopsBase      = fdo->RamoopsBase;
    fdo->RamoopsBase = NULL;
    KeReleaseSpinLock(&g_MagiSdioRamoopsLock, oldIrql);
    sdioBase            = fdo->SdioBase;
    sdioLen             = fdo->SdioLen;
    fdo->SdioBase       = NULL;
    fdo->SdioLen        = 0u;
    gpioBase            = fdo->Gpio0Base;
    gpioLen             = fdo->Gpio0Len;
    fdo->Gpio0Base      = NULL;
    fdo->Gpio0Len       = 0u;
    periCruBase         = fdo->PeriCruBase;
    periCruLen          = fdo->PeriCruLen;
    fdo->PeriCruBase    = NULL;
    fdo->PeriCruLen     = 0u;
    gpio1IocBase        = fdo->Gpio1IocBase;
    gpio1IocLen         = fdo->Gpio1IocLen;
    fdo->Gpio1IocBase   = NULL;
    fdo->Gpio1IocLen    = 0u;
    gpio0IocBase        = fdo->Gpio0IocBase;
    gpio0IocLen         = fdo->Gpio0IocLen;
    fdo->Gpio0IocBase   = NULL;
    fdo->Gpio0IocLen    = 0u;
    fdo->DiagChipIdW0     = 0u;
    fdo->DiagBootTmoPseg  = 0u;
    fdo->DiagBootTmoRint  = 0u;
    fdo->DiagBootPreRint  = 0u;
    fdo->DiagBootGpio0Ext = 0u;
    fdo->DiagCpAonTick0   = 0u;
    fdo->DiagCpAonTick1   = 0u;
    fdo->DiagCpBootTrace0 = 0u;
    fdo->DiagCpMainStage  = 0u;
    fdo->DiagDramBytes    = 0u;
    fdo->DiagIramBytes    = 0u;
    SdioUnlockMutex(&fdo->BusIoLock);

    if (ramoopsBase) {
        MmUnmapIoSpace((PVOID)ramoopsBase, MAGI_SDIO_RAMOOPS_SIZE);
    }
    if (sdioBase && sdioLen > 0u) {
        MmUnmapIoSpace((PVOID)sdioBase, sdioLen);
    }
    if (gpioBase && gpioLen > 0u) {
        MmUnmapIoSpace((PVOID)gpioBase, gpioLen);
    }
    if (periCruBase && periCruLen > 0u) {
        MmUnmapIoSpace((PVOID)periCruBase, periCruLen);
    }
    if (gpio1IocBase && gpio1IocLen > 0u) {
        MmUnmapIoSpace((PVOID)gpio1IocBase, gpio1IocLen);
    }
    if (gpio0IocBase && gpio0IocLen > 0u) {
        MmUnmapIoSpace((PVOID)gpio0IocBase, gpio0IocLen);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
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
    if (fdo->FwDramBuf) {
        ExFreePoolWithTag(fdo->FwDramBuf, MAGI_SDIO_POOL_TAG);
        fdo->FwDramBuf    = NULL;
        fdo->FwDramLen    = 0u;
        fdo->FwDramPadded = 0u;
    }
    if (fdo->FwIramBuf) {
        ExFreePoolWithTag(fdo->FwIramBuf, MAGI_SDIO_POOL_TAG);
        fdo->FwIramBuf    = NULL;
        fdo->FwIramLen    = 0u;
        fdo->FwIramPadded = 0u;
    }
}

_Use_decl_annotations_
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
    fdo->SdioVid    = 0u;
    fdo->SdioPid    = 0u;
    fdo->RxNextPktNum = 0u;
    /* Locally administered unicast MAC for bring-up (02:4D:41:47:49:01 = "MAGI"). */
    fdo->MacAddr[0] = 0x02u;
    fdo->MacAddr[1] = 0x4Du;
    fdo->MacAddr[2] = 0x41u;
    fdo->MacAddr[3] = 0x47u;
    fdo->MacAddr[4] = 0x49u;
    fdo->MacAddr[5] = 0x01u;

    KeInitializeMutex(&fdo->SvcOpLock, 0u);
    for (i = 0u; i < (ULONG)MagiSdioServiceCount; i++) {
        KeInitializeEvent(&fdo->ServiceReadyEvent[i], NotificationEvent, FALSE);
        fdo->ServiceReadySeq[i] = 0u;
    }
    KeInitializeEvent(&fdo->BusStopEvent, NotificationEvent, TRUE);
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
    fdo->RxFrameBuf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, MAGI_SDIO_RX_BUF_BYTES, MAGI_SDIO_POOL_TAG);
    fdo->TxDrainBuf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, MAGI_SDIO_MAX_PACKET_BYTES, MAGI_SDIO_POOL_TAG);
    if (!fdo->TxRing || !fdo->TxFrameBuf || !fdo->RxFrameBuf || !fdo->TxDrainBuf) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WDF_INTERRUPT_CONFIG_INIT(&intCfg, MagiSdioEvtInterruptIsr, MagiSdioEvtInterruptDpc);
    intCfg.EvtInterruptEnable  = MagiSdioEvtInterruptEnable;
    intCfg.EvtInterruptDisable = MagiSdioEvtInterruptDisable;
    /* WdfInterruptCreate automatically parents the interrupt object to device;
     * specifying ParentObject without AutomaticSerialization fails with
     * STATUS_WDF_PARENT_ASSIGNMENT_NOT_ALLOWED. */
    st = WdfInterruptCreate(device, &intCfg, WDF_NO_OBJECT_ATTRIBUTES, &fdo->Interrupt);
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

    /* One-shot fallback timer (re-armed on RX stall, DAT1 backoff, or polling-only mode). */
    WDF_TIMER_CONFIG_INIT(&tcfg, MagiSdioRxPollTimer);
    tcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    return WdfTimerCreate(&tcfg, &attrs, &fdo->RxPollTimer);
}

_Use_decl_annotations_
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    KeInitializeSpinLock(&g_MagiSdioRamoopsLock);
    WDF_DRIVER_CONFIG_INIT(&cfg, MagiSdioDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
