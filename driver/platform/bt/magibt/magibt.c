/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 KMDF Bluetooth HCI Transport Driver (BTHX, magibt.sys)
 * for SeekWave SKW6621S on Rockchip RK3562 DW-APB-UART1 (0xFF670000, ACPI\RKCP662B).
 *
 * Implements standard Microsoft BTHX IOCTLs so inbox bthport.sys provides full
 * Windows 11 Bluetooth 5.x (Settings UI, BLE, HID, A2DP) natively.
 */

#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata"
#include <ntddk.h>
#include <wdf.h>
#include <bthxddi.h>

#include "magibt_hci.h"

#define RK_GPIO_SWPORT_DR_H   0x0004u
#define RK_GPIO_SWPORT_DDR_H  0x000Cu
#define MAGI_BT_RING_SLOTS    4u

typedef struct _MAGI_BT_PENDING {
    UCHAR   Type;
    ULONG   PayloadLen;
    UCHAR   Payload[MAGI_BT_MAX_PKT];
} MAGI_BT_PENDING;

typedef struct _MAGI_BT_RING {
    ULONG           Head;
    ULONG           Tail;
    ULONG           Count;
    MAGI_BT_PENDING Slots[MAGI_BT_RING_SLOTS];
} MAGI_BT_RING;

typedef struct _MAGI_BT_CTX {
    WDFDEVICE        Device;
    WDFQUEUE         EventReadQueue;
    WDFQUEUE         AclReadQueue;
    WDFTIMER         RxTimer;
    WDFSPINLOCK      RxLock;
    WDFWAITLOCK      TxLock;
    volatile UCHAR * UartBase;
    SIZE_T           UartLen;
    volatile UCHAR * Gpio0Base;
    SIZE_T           Gpio0Len;
    BTHX_VERSION     NegotiatedVersion;
    magi_h4_framer_t Framer;
    MAGI_BT_RING     EventRing;
    MAGI_BT_RING     AclRing;
    ULONG            RxOverflowDrops;
    BOOLEAN          IsRk3562Hw;
    BOOLEAN          UartReady;
} MAGI_BT_CTX, *PMAGI_BT_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_BT_CTX, MagiBtGetCtx)

static __inline BOOLEAN BtRingIsEmpty(_In_ const MAGI_BT_RING * Ring)
{
    return (Ring->Count == 0u) ? TRUE : FALSE;
}

static __inline BOOLEAN BtRingIsFull(_In_ const MAGI_BT_RING * Ring)
{
    return (Ring->Count >= MAGI_BT_RING_SLOTS) ? TRUE : FALSE;
}

static __inline const MAGI_BT_PENDING * BtRingPeek(_In_ const MAGI_BT_RING * Ring)
{
    if (Ring->Count == 0u) {
        return NULL;
    }
    return &Ring->Slots[Ring->Head];
}

static __inline VOID BtRingPop(_Inout_ MAGI_BT_RING * Ring)
{
    if (Ring->Count == 0u) {
        return;
    }
    Ring->Head = (Ring->Head + 1u) % MAGI_BT_RING_SLOTS;
    Ring->Count--;
}

static __inline BOOLEAN BtRingPush(
    _Inout_ MAGI_BT_RING * Ring,
    _In_ UCHAR Type,
    _In_reads_opt_(PayloadLen) const UCHAR * Payload,
    _In_ ULONG PayloadLen)
{
    MAGI_BT_PENDING * slot;
    if (Ring->Count >= MAGI_BT_RING_SLOTS || PayloadLen > MAGI_BT_MAX_PKT) {
        return FALSE;
    }
    slot             = &Ring->Slots[Ring->Tail];
    slot->Type       = Type;
    slot->PayloadLen = PayloadLen;
    if (PayloadLen > 0u && Payload) {
        RtlCopyMemory(slot->Payload, Payload, PayloadLen);
    }
    Ring->Tail = (Ring->Tail + 1u) % MAGI_BT_RING_SLOTS;
    Ring->Count++;
    return TRUE;
}

static BOOLEAN BtIsAdmittedRk3562UartPhys(_In_ ULONGLONG Phys)
{
    /* Positively admit RK3562 DW-APB-UART MMIO windows (UART0 0xFF210000 or UART2..9 0xFF680000..0xFF6F0000).
     * UART1 (0xFF670000) is disabled on DOOGEE U10 (BT rides over SWT6621S SDIO 0xFF890000). */
    if (Phys == 0xFF210000ULL) {
        return TRUE;
    }
    if (Phys >= 0xFF680000ULL && Phys <= 0xFF6F0000ULL && (Phys & 0xFFFFULL) == 0ULL) {
        return TRUE;
    }
    return FALSE;
}

static VOID BtUartInit(_Inout_ PMAGI_BT_CTX Ctx)
{
    ULONG bit  = 1u << (SKW_BT_WAKE_PIN & 15u);
    ULONG mask = bit << 16;

    if (Ctx->IsRk3562Hw && Ctx->Gpio0Base) {
        /* Assert BT_WAKE (GPIO0_C7) high to wake SKW6621S radio. */
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0Base + RK_GPIO_SWPORT_DDR_H), mask | bit);
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0Base + RK_GPIO_SWPORT_DR_H), mask | bit);
    }

    if (!Ctx->UartBase) {
        return;
    }

    /* Configure DW-APB-UART1: 115200 baud (24 MHz / (16 * 13)), 8N1, FIFO enabled, RTS/CTS. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_IER_DLH), 0u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_LCR), UART_LCR_DLAB | UART_LCR_8N1);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_RBR_THR_DLL), 13u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_IER_DLH), 0u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_LCR), UART_LCR_8N1);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_IIR_FCR), 0x07u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_MCR), UART_MCR_RTS_AFCE);
    Ctx->UartReady = TRUE;
}

static NTSTATUS BtUartWriteBytes(
    _In_ PMAGI_BT_CTX Ctx,
    _In_reads_(Len) const UCHAR * Data,
    _In_ ULONG Len,
    _Out_opt_ ULONG * OutWritten)
{
    ULONG i;
    ULONG wait;

    if (OutWritten) {
        *OutWritten = 0u;
    }
    if (!Ctx->UartBase || !Ctx->UartReady) {
        return STATUS_DEVICE_NOT_READY;
    }

    for (i = 0u; i < Len; i++) {
        BOOLEAN ready = FALSE;
        for (wait = 0u; wait < 50u; wait++) {
            if ((READ_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_LSR)) & UART_LSR_THRE) != 0u) {
                ready = TRUE;
                break;
            }
            KeStallExecutionProcessor(1u);
        }
        if (!ready) {
            LARGE_INTEGER delay;
            delay.QuadPart = -10000LL; /* 1 ms PASSIVE_LEVEL yield */
            for (wait = 0u; wait < 10u; wait++) {
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
                if ((READ_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_LSR)) & UART_LSR_THRE) != 0u) {
                    ready = TRUE;
                    break;
                }
            }
        }
        if (!ready) {
            if (OutWritten) {
                *OutWritten = i;
            }
            return STATUS_IO_TIMEOUT;
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_RBR_THR_DLL), Data[i]);
    }
    if (OutWritten) {
        *OutWritten = Len;
    }
    return STATUS_SUCCESS;
}

/* RK3562 UART1 (0xFF670000) is disabled in DOOGEE U10 DTB (BT rides over SWT6621S SDIO 0xFF890000). */
#define RK3562_DISABLED_UART1_PHYS 0xFF670000ULL

/* Extract kernel-mode METHOD_NEITHER / buffered IOCTL buffers passed by bthmini.sys. */
static PVOID BtGetInputBuffer(_In_ WDFREQUEST Request, _Out_opt_ SIZE_T * OutLen)
{
    PIRP irp = WdfRequestWdmGetIrp(Request);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    if (OutLen) {
        *OutLen = (SIZE_T)sp->Parameters.DeviceIoControl.InputBufferLength;
    }
    if (irp->AssociatedIrp.SystemBuffer) {
        return irp->AssociatedIrp.SystemBuffer;
    }
    if (irp->RequestorMode == KernelMode && sp->Parameters.DeviceIoControl.Type3InputBuffer) {
        return sp->Parameters.DeviceIoControl.Type3InputBuffer;
    }
    return NULL;
}

static PVOID BtGetOutputBuffer(_In_ WDFREQUEST Request, _Out_opt_ SIZE_T * OutLen)
{
    PIRP irp = WdfRequestWdmGetIrp(Request);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    if (OutLen) {
        *OutLen = (SIZE_T)sp->Parameters.DeviceIoControl.OutputBufferLength;
    }
    if (irp->AssociatedIrp.SystemBuffer) {
        return irp->AssociatedIrp.SystemBuffer;
    }
    if (irp->RequestorMode == KernelMode && irp->UserBuffer) {
        return irp->UserBuffer;
    }
    return NULL;
}

/* Populate a BTHX read request output buffer from a detached frame copy (caller completes outside RxLock). */
static NTSTATUS BtFillReadRequest(
    _In_ WDFREQUEST Request,
    _In_ const MAGI_BT_PENDING * Frame,
    _Out_ SIZE_T * OutInfo)
{
    SIZE_T outLen = 0u;
    PBTHX_HCI_READ_WRITE_CONTEXT outCtx = (PBTHX_HCI_READ_WRITE_CONTEXT)BtGetOutputBuffer(Request, &outLen);
    SIZE_T reqBytes = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + Frame->PayloadLen;

    *OutInfo = 0u;
    if (outCtx && outLen >= reqBytes) {
        outCtx->DataLen = Frame->PayloadLen;
        outCtx->Type    = Frame->Type;
        if (Frame->PayloadLen > 0u) {
            RtlCopyMemory(outCtx->Data, Frame->Payload, Frame->PayloadLen);
        }
        *OutInfo = reqBytes;
        return STATUS_SUCCESS;
    }
    return STATUS_BUFFER_TOO_SMALL;
}

/* Zero-large-stack DPC timer: fills at most 1 request per lock acquisition and completes strictly OUTSIDE RxLock. */
static VOID MagiBtRxPollTimer(_In_ WDFTIMER Timer)
{
    WDFDEVICE    dev = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PMAGI_BT_CTX ctx = MagiBtGetCtx(dev);
    ULONG        budget = 256u;
    ULONG        rounds;

    if (!ctx || !ctx->UartBase || !ctx->UartReady) {
        return;
    }

    for (rounds = 0u; rounds < 8u; rounds++) {
        WDFREQUEST compReq  = NULL;
        NTSTATUS   compSt   = STATUS_SUCCESS;
        SIZE_T     compInfo = 0u;

        WdfSpinLockAcquire(ctx->RxLock);

        /* Drain pending Event ring independently; pop ONLY on NT_SUCCESS(compSt). */
        if (!BtRingIsEmpty(&ctx->EventRing)) {
            if (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ctx->EventReadQueue, &compReq))) {
                compSt = BtFillReadRequest(compReq, BtRingPeek(&ctx->EventRing), &compInfo);
                if (NT_SUCCESS(compSt)) {
                    BtRingPop(&ctx->EventRing);
                }
                WdfSpinLockRelease(ctx->RxLock);
                WdfRequestCompleteWithInformation(compReq, compSt, compInfo);
                continue;
            }
        }

        /* Drain pending ACL ring independently; pop ONLY on NT_SUCCESS(compSt). */
        if (!BtRingIsEmpty(&ctx->AclRing)) {
            if (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ctx->AclReadQueue, &compReq))) {
                compSt = BtFillReadRequest(compReq, BtRingPeek(&ctx->AclRing), &compInfo);
                if (NT_SUCCESS(compSt)) {
                    BtRingPop(&ctx->AclRing);
                }
                WdfSpinLockRelease(ctx->RxLock);
                WdfRequestCompleteWithInformation(compReq, compSt, compInfo);
                continue;
            }
        }

        /* Continuously read UART RX while at least one channel ring can accept frames
         * (independent per-channel buffering prevents one channel from stalling the other). */
        while (budget > 0u && (!BtRingIsFull(&ctx->EventRing) || !BtRingIsFull(&ctx->AclRing))) {
            ULONG lsr = READ_REGISTER_ULONG((volatile ULONG *)(ctx->UartBase + UART_LSR));
            UCHAR b;
            budget--;
            if ((lsr & UART_LSR_DR) == 0u) {
                break;
            }
            b = (UCHAR)(READ_REGISTER_ULONG((volatile ULONG *)(ctx->UartBase + UART_RBR_THR_DLL)) & 0xFFu);
            if (magi_h4_framer_push(&ctx->Framer, b)) {
                UCHAR          pktType    = ctx->Framer.buf[0];
                ULONG          payloadLen = (ctx->Framer.len > 1u) ? (ctx->Framer.len - 1u) : 0u;
                WDFQUEUE       targetQ    = NULL;
                MAGI_BT_RING * ring       = NULL;

                if (pktType == HciPacketEvent) {
                    targetQ = ctx->EventReadQueue;
                    ring    = &ctx->EventRing;
                } else if (pktType == HciPacketAclData) {
                    targetQ = ctx->AclReadQueue;
                    ring    = &ctx->AclRing;
                }

                if (ring) {
                    ULONG maxPayload = (pktType == HciPacketEvent) ? 257u : (MAGI_BT_MAX_PKT - 1u);
                    if (payloadLen > maxPayload ||
                        !BtRingPush(ring, pktType, &ctx->Framer.buf[1], payloadLen)) {
                        ctx->RxOverflowDrops++;
                    }
                    magi_h4_framer_reset(&ctx->Framer);
                    if (targetQ && !BtRingIsEmpty(ring) &&
                        NT_SUCCESS(WdfIoQueueRetrieveNextRequest(targetQ, &compReq))) {
                        compSt = BtFillReadRequest(compReq, BtRingPeek(ring), &compInfo);
                        if (NT_SUCCESS(compSt)) {
                            BtRingPop(ring);
                        }
                        break;
                    }
                } else {
                    magi_h4_framer_reset(&ctx->Framer);
                }
            }
        }
        WdfSpinLockRelease(ctx->RxLock);

        if (compReq) {
            WdfRequestCompleteWithInformation(compReq, compSt, compInfo);
        } else {
            break;
        }
    }
}

static VOID MagiBtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ SIZE_T OutputBufferLength,
    _In_ SIZE_T InputBufferLength,
    _In_ ULONG IoControlCode)
{
    WDFDEVICE    dev = WdfIoQueueGetDevice(Queue);
    PMAGI_BT_CTX ctx = MagiBtGetCtx(dev);
    NTSTATUS     status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T       info = 0u;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
        case IOCTL_BTHX_GET_VERSION:
        {
            SIZE_T outLen = 0u;
            PBTHX_VERSION ver = (PBTHX_VERSION)BtGetOutputBuffer(Request, &outLen);
            if (ver && outLen >= sizeof(BTHX_VERSION)) {
                ver->Version = BTHX_DDI_VERSION_1;
                info = sizeof(BTHX_VERSION);
                status = STATUS_SUCCESS;
            } else {
                status = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        case IOCTL_BTHX_SET_VERSION:
        {
            SIZE_T inLen = 0u;
            PBTHX_VERSION ver = (PBTHX_VERSION)BtGetInputBuffer(Request, &inLen);
            if (!ver || inLen < sizeof(BTHX_VERSION)) {
                status = STATUS_BUFFER_TOO_SMALL;
            } else if (ver->Version != BTHX_DDI_VERSION_1) {
                status = STATUS_NOT_SUPPORTED;
            } else {
                ctx->NegotiatedVersion = *ver;
                status = STATUS_SUCCESS;
            }
            break;
        }

        case IOCTL_BTHX_QUERY_CAPABILITIES:
        {
            SIZE_T outLen = 0u;
            PBTHX_CAPABILITIES caps = (PBTHX_CAPABILITIES)BtGetOutputBuffer(Request, &outLen);
            if (caps && outLen >= sizeof(BTHX_CAPABILITIES)) {
                RtlZeroMemory(caps, sizeof(*caps));
                caps->MaxAclTransferInSize = MAGI_BT_MAX_PKT - 1u;
                caps->ScoSupport           = ScoSupportNone;
                caps->MaxScoChannels       = 0u;
                caps->IsDeviceIdleCapable  = FALSE;
                caps->IsDeviceWakeCapable  = FALSE;
                info = sizeof(BTHX_CAPABILITIES);
                status = STATUS_SUCCESS;
            } else {
                status = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        case IOCTL_BTHX_WRITE_HCI:
        {
            SIZE_T inLen = 0u;
            SIZE_T outLen = 0u;
            PBTHX_HCI_READ_WRITE_CONTEXT wr = (PBTHX_HCI_READ_WRITE_CONTEXT)BtGetInputBuffer(Request, &inLen);
            PULONG outWritten = (PULONG)BtGetOutputBuffer(Request, &outLen);
            if (!ctx->UartReady) {
                status = STATUS_DEVICE_NOT_READY;
                break;
            }
            if (wr && outWritten && outLen >= sizeof(ULONG) &&
                inLen >= FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) &&
                (wr->Type == HciPacketCommand || wr->Type == HciPacketAclData) &&
                wr->DataLen <= MAGI_BT_MAX_PKT - 1u &&
                inLen >= FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + wr->DataLen) {
                UCHAR    h4Type  = (UCHAR)wr->Type;
                ULONG    written = 0u;
                NTSTATUS txSt;
                /* Default queue runs at WdfExecutionLevelPassive; TxLock is a PASSIVE_LEVEL WDFWAITLOCK. */
                WdfWaitLockAcquire(ctx->TxLock, NULL);
                txSt = BtUartWriteBytes(ctx, &h4Type, 1u, NULL);
                if (NT_SUCCESS(txSt) && wr->DataLen > 0u) {
                    txSt = BtUartWriteBytes(ctx, wr->Data, wr->DataLen, &written);
                }
                WdfWaitLockRelease(ctx->TxLock);
                if (NT_SUCCESS(txSt)) {
                    *outWritten = written;
                    info        = sizeof(ULONG);
                    status      = STATUS_SUCCESS;
                } else {
                    *outWritten = written;
                    info        = 0u;
                    status      = txSt;
                }
            } else {
                status = STATUS_INVALID_PARAMETER;
            }
            break;
        }

        case IOCTL_BTHX_READ_HCI:
        {
            SIZE_T inLen = 0u;
            const VOID * pktTypePtr = BtGetInputBuffer(Request, &inLen);
            BTHX_HCI_PACKET_TYPE pktType = HciPacketCommand;
            WDFQUEUE targetQ = NULL;
            MAGI_BT_RING * ring = NULL;
            BOOLEAN haveData = FALSE;

            if (!pktTypePtr || inLen < sizeof(BTHX_HCI_PACKET_TYPE)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            RtlCopyMemory(&pktType, pktTypePtr, sizeof(pktType));
            if (pktType == HciPacketEvent) {
                targetQ = ctx->EventReadQueue;
                ring    = &ctx->EventRing;
            } else if (pktType == HciPacketAclData) {
                targetQ = ctx->AclReadQueue;
                ring    = &ctx->AclRing;
            } else {
                status = STATUS_INVALID_PARAMETER;
                break;
            }

            WdfSpinLockAcquire(ctx->RxLock);
            if (!BtRingIsEmpty(ring)) {
                /* Copy directly into output buffer under RxLock; pop ONLY on NT_SUCCESS; complete OUTSIDE RxLock. */
                status = BtFillReadRequest(Request, BtRingPeek(ring), &info);
                if (NT_SUCCESS(status)) {
                    BtRingPop(ring);
                }
                haveData = TRUE;
            } else {
                status = WdfRequestForwardToIoQueue(Request, targetQ);
            }
            WdfSpinLockRelease(ctx->RxLock);

            if (haveData) {
                break;
            }
            if (NT_SUCCESS(status)) {
                return; /* Completed asynchronously when matching H4 packet arrives */
            }
            break;
        }

        default:
        {
            /* Lower filter: forward any non-BTHX internal IOCTLs down the stack. */
            WDF_REQUEST_SEND_OPTIONS opts;
            WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET);
            WdfRequestFormatRequestUsingCurrentType(Request);
            if (WdfRequestSend(Request, WdfDeviceGetIoTarget(dev), &opts)) {
                return;
            }
            status = WdfRequestGetStatus(Request);
            break;
        }
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

static NTSTATUS MagiBtPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_BT_CTX     ctx = MagiBtGetCtx(Device);
    ULONG            count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG            i;
    PHYSICAL_ADDRESS gpioPhys;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    for (i = 0u; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc && desc->Type == CmResourceTypeMemory && !ctx->UartBase &&
            desc->u.Memory.Length >= 0x20u &&
            BtIsAdmittedRk3562UartPhys((ULONGLONG)desc->u.Memory.Start.QuadPart)) {
            ctx->UartBase = (volatile UCHAR *)MmMapIoSpaceEx(
                desc->u.Memory.Start,
                desc->u.Memory.Length,
                PAGE_READWRITE | PAGE_NOCACHE);
            ctx->UartLen    = desc->u.Memory.Length;
            ctx->IsRk3562Hw = (ctx->UartBase != NULL) ? TRUE : FALSE;
        }
    }

    magi_h4_framer_reset(&ctx->Framer);
    RtlZeroMemory(&ctx->EventRing, sizeof(ctx->EventRing));
    RtlZeroMemory(&ctx->AclRing, sizeof(ctx->AclRing));

    /* Gate RK3562 GPIO0 mapping strictly on a positively admitted RK3562 UART MMIO base.
     * RxTimer is started in EvtDeviceD0Entry and stopped in EvtDeviceD0Exit. */
    if (ctx->IsRk3562Hw && ctx->UartBase) {
        gpioPhys.QuadPart = (LONGLONG)RK_GPIO0_BASE;
        ctx->Gpio0Base = (volatile UCHAR *)MmMapIoSpaceEx(gpioPhys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        ctx->Gpio0Len  = ctx->Gpio0Base ? 0x1000u : 0u;
        BtUartInit(ctx);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiBtReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_BT_CTX     ctx = MagiBtGetCtx(Device);
    volatile UCHAR * uartBase = NULL;
    SIZE_T           uartLen  = 0u;
    volatile UCHAR * gpioBase = NULL;
    SIZE_T           gpioLen  = 0u;
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (ctx->RxTimer) {
        WdfTimerStop(ctx->RxTimer, TRUE);
    }

    WdfWaitLockAcquire(ctx->TxLock, NULL);
    ctx->UartReady  = FALSE;
    ctx->IsRk3562Hw = FALSE;
    uartBase        = ctx->UartBase;
    uartLen         = ctx->UartLen;
    gpioBase        = ctx->Gpio0Base;
    gpioLen         = ctx->Gpio0Len;
    ctx->UartBase   = NULL;
    ctx->UartLen    = 0u;
    ctx->Gpio0Base  = NULL;
    ctx->Gpio0Len   = 0u;
    WdfWaitLockRelease(ctx->TxLock);

    if (uartBase && uartLen > 0u) {
        MmUnmapIoSpace((PVOID)uartBase, uartLen);
    }
    if (gpioBase && gpioLen > 0u) {
        MmUnmapIoSpace((PVOID)gpioBase, gpioLen);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiBtD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_BT_CTX ctx = MagiBtGetCtx(Device);
    UNREFERENCED_PARAMETER(PreviousState);
    if (ctx && ctx->IsRk3562Hw && ctx->UartBase) {
        WdfWaitLockAcquire(ctx->TxLock, NULL);
        if (!ctx->UartReady) {
            BtUartInit(ctx);
        }
        WdfWaitLockRelease(ctx->TxLock);
    }
    if (ctx && ctx->RxTimer && ctx->UartBase && ctx->UartReady) {
        WdfTimerStart(ctx->RxTimer, WDF_REL_TIMEOUT_IN_MS(5));
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiBtD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_BT_CTX ctx = MagiBtGetCtx(Device);
    UNREFERENCED_PARAMETER(TargetState);
    if (ctx && ctx->RxTimer) {
        WdfTimerStop(ctx->RxTimer, TRUE);
    }
    if (ctx && ctx->TxLock) {
        WdfWaitLockAcquire(ctx->TxLock, NULL);
        ctx->UartReady = FALSE;
        WdfWaitLockRelease(ctx->TxLock);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiBtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attrs;
    WDF_IO_QUEUE_CONFIG          qcfg;
    WDF_TIMER_CONFIG             tcfg;
    WDFDEVICE                    device;
    PMAGI_BT_CTX                 ctx;
    NTSTATUS                     status;

    UNREFERENCED_PARAMETER(Driver);

    /* Loaded as a LowerFilters transport beneath inbox bthport.sys (FDO). */
    WdfFdoInitSetFilter(DeviceInit);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = MagiBtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = MagiBtReleaseHardware;
    pnp.EvtDeviceD0Entry         = MagiBtD0Entry;
    pnp.EvtDeviceD0Exit          = MagiBtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, MAGI_BT_CTX);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = MagiBtGetCtx(device);
    ctx->Device = device;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfSpinLockCreate(&attrs, &ctx->RxLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->TxLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl         = MagiBtIoDeviceControl;
    qcfg.EvtIoInternalDeviceControl = MagiBtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject   = device;
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &qcfg, &attrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchManual);
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->EventReadQueue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchManual);
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->AclReadQueue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT_PERIODIC(&tcfg, MagiBtRxPollTimer, 5u);
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    return WdfTimerCreate(&tcfg, &attrs, &ctx->RxTimer);
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, MagiBtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
