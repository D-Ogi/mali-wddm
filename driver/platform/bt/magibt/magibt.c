/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 KMDF Bluetooth HCI Transport Driver (BTHX, magibt.sys)
 * for SeekWave SWT6621S over shared SDIO bus (MAGISDIO\SKW6621_BT, Ports 2 & 5).
 *
 * Implements standard Microsoft BTHX IOCTLs as a LowerFilters driver beneath inbox
 * bthport.sys, routing HCI Commands/Events over Port 2 (BTCMD) and ACL over Port 5
 * (BTDATA) via GUID_MAGI_SDIO_INTERFACE exposed by magisdio.sys.
 */

#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata"
#include <ntddk.h>
#include <wdf.h>
#include <bthxddi.h>
#include <initguid.h>

#include "../../../contract/magi_sdio_iface.h"
#include "magibt_hci.h"

#define MAGI_BT_RING_SLOTS 8u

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
    WDFDEVICE              Device;
    WDFQUEUE               EventReadQueue;
    WDFQUEUE               AclReadQueue;
    WDFSPINLOCK            RxLock;
    WDFWAITLOCK            TxLock;
    MAGI_SDIO_INTERFACE_V1 SdioIface;
    BOOLEAN                SdioBound;
    BOOLEAN                CmdPortReg;
    BOOLEAN                DataPortReg;
    BOOLEAN                ServiceEnabled;
    BOOLEAN                TransportReady;
    BOOLEAN                RxActive;
    BTHX_VERSION           NegotiatedVersion;
    MAGI_BT_RING           EventRing;
    MAGI_BT_RING           AclRing;
    UCHAR                  TxBuf[MAGI_BT_MAX_PKT];
    ULONG                  RxOverflowDrops;
} MAGI_BT_CTX, *PMAGI_BT_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_BT_CTX, MagiBtGetCtx)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD MagiBtDeviceAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE MagiBtPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE MagiBtReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY MagiBtD0Entry;
static EVT_WDF_DEVICE_D0_EXIT MagiBtD0Exit;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL MagiBtIoDeviceControl;
static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL MagiBtIoInternalDeviceControl;

static __inline BOOLEAN BtRingIsEmpty(_In_ const MAGI_BT_RING * Ring)
{
    return (Ring->Count == 0u) ? TRUE : FALSE;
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

/* Extract kernel-mode METHOD_NEITHER (primary) or buffered IOCTL buffers passed by bthmini.sys. */
static PVOID BtGetInputBuffer(_In_ WDFREQUEST Request, _Out_opt_ SIZE_T * OutLen)
{
    PIRP irp = WdfRequestWdmGetIrp(Request);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    if (OutLen) {
        *OutLen = (SIZE_T)sp->Parameters.DeviceIoControl.InputBufferLength;
    }
    if (irp->RequestorMode != KernelMode) {
        return NULL;
    }
    if (sp->Parameters.DeviceIoControl.Type3InputBuffer) {
        return sp->Parameters.DeviceIoControl.Type3InputBuffer;
    }
    if (irp->AssociatedIrp.SystemBuffer) {
        return irp->AssociatedIrp.SystemBuffer;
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
    if (irp->RequestorMode != KernelMode) {
        return NULL;
    }
    if (irp->UserBuffer) {
        return irp->UserBuffer;
    }
    if (irp->AssociatedIrp.SystemBuffer) {
        return irp->AssociatedIrp.SystemBuffer;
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

/* RX callback invoked by magisdio.sys at PASSIVE_LEVEL under EX_RUNDOWN_REF. */
_IRQL_requires_(PASSIVE_LEVEL)
static VOID MagiBtSdioRxCallback(
    _In_opt_ PVOID ClientContext,
    _In_ UCHAR Port,
    _In_reads_bytes_(Length) const UCHAR * Data,
    _In_ ULONG Length)
{
    PMAGI_BT_CTX   ctx = (PMAGI_BT_CTX)ClientContext;
    UCHAR          pktType;
    UCHAR          expectedH4;
    WDFQUEUE       targetQ;
    MAGI_BT_RING * ring;
    ULONG          minPayload;
    ULONG          maxPayload;
    ULONG          off = 0u;

    if (!ctx || !Data || Length == 0u) {
        return;
    }

    if (Port == MAGI_SDIO_PORT_BT_CMD) {
        pktType    = HciPacketEvent;
        expectedH4 = H4_TYPE_EVENT;
        targetQ    = ctx->EventReadQueue;
        ring       = &ctx->EventRing;
        minPayload = 2u;
        maxPayload = 257u;
    } else if (Port == MAGI_SDIO_PORT_BT_DATA) {
        pktType    = HciPacketAclData;
        expectedH4 = H4_TYPE_ACL_DATA;
        targetQ    = ctx->AclReadQueue;
        ring       = &ctx->AclRing;
        minPayload = 4u;
        maxPayload = MAGI_BT_MAX_PKT - 1u;
    } else {
        return;
    }

    /* Demux one or more H4-framed HCI packets (trimming 0..3 trailing SDIO2 zero-pad bytes). */
    while (off < Length) {
        ULONG      rem = Length - off;
        uint32_t   expLen;
        ULONG      payloadLen;
        WDFREQUEST compReqs[8];
        NTSTATUS   compSts[8];
        SIZE_T     compInfos[8];
        ULONG      compCount = 0u;
        ULONG      i;

        /* Skip 1..3 trailing zero-pad bytes after at least one complete H4 packet. */
        if (off > 0u && rem < 4u && Data[off] == 0u) {
            BOOLEAN allZero = TRUE;
            for (i = 0u; i < rem; i++) {
                if (Data[off + i] != 0u) {
                    allZero = FALSE;
                    break;
                }
            }
            if (allZero) {
                break;
            }
        }

        if (Data[off] != expectedH4) {
            WdfSpinLockAcquire(ctx->RxLock);
            ctx->RxOverflowDrops++;
            WdfSpinLockRelease(ctx->RxLock);
            break;
        }

        expLen = magi_h4_expected_length(Data + off, (uint32_t)rem);
        if (expLen < (1u + minPayload) || expLen > (uint32_t)rem || (expLen - 1u) > maxPayload) {
            WdfSpinLockAcquire(ctx->RxLock);
            ctx->RxOverflowDrops++;
            WdfSpinLockRelease(ctx->RxLock);
            break;
        }

        payloadLen = (ULONG)(expLen - 1u);

        {
            BOOLEAN pushed = FALSE;
            WdfSpinLockAcquire(ctx->RxLock);
            if (!ctx->RxActive) {
                /* Transport deactivated; drop late packet safely. */
            } else if (!BtRingPush(ring, pktType, Data + off + 1u, payloadLen)) {
                ctx->RxOverflowDrops++;
            } else {
                pushed = TRUE;
            }
            WdfSpinLockRelease(ctx->RxLock);

            if (pushed) {
                do {
                    compCount = 0u;
                    WdfSpinLockAcquire(ctx->RxLock);
                    while (ctx->RxActive && compCount < 8u && !BtRingIsEmpty(ring)) {
                        WDFREQUEST req = NULL;
                        NTSTATUS   st;
                        SIZE_T     info = 0u;
                        if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(targetQ, &req))) {
                            break;
                        }
                        st = BtFillReadRequest(req, BtRingPeek(ring), &info);
                        compReqs[compCount]  = req;
                        compSts[compCount]   = st;
                        compInfos[compCount] = info;
                        compCount++;
                        if (NT_SUCCESS(st)) {
                            BtRingPop(ring);
                        }
                    }
                    WdfSpinLockRelease(ctx->RxLock);

                    for (i = 0u; i < compCount; i++) {
                        WdfRequestCompleteWithInformation(compReqs[i], compSts[i], compInfos[i]);
                    }
                } while (compCount == 8u);
            }
        }
        off += (ULONG)expLen;
    }
}

static VOID MagiBtDeactivateSdio(_Inout_ PMAGI_BT_CTX Ctx)
{
    if (!Ctx) {
        return;
    }

    WdfSpinLockAcquire(Ctx->RxLock);
    Ctx->RxActive = FALSE;
    WdfSpinLockRelease(Ctx->RxLock);

    if (Ctx->EventReadQueue) {
        WdfIoQueueStopAndPurgeSynchronously(Ctx->EventReadQueue);
    }
    if (Ctx->AclReadQueue) {
        WdfIoQueueStopAndPurgeSynchronously(Ctx->AclReadQueue);
    }

    WdfWaitLockAcquire(Ctx->TxLock, NULL);
    Ctx->TransportReady = FALSE;
    WdfWaitLockRelease(Ctx->TxLock);

    if (Ctx->SdioBound) {
        /* Unregister ports outside TxLock so EX_RUNDOWN_REF drains all in-flight RX callbacks cleanly. */
        if (Ctx->CmdPortReg) {
            Ctx->SdioIface.UnregisterPort(Ctx->SdioIface.Header.Context, MAGI_SDIO_PORT_BT_CMD);
            Ctx->CmdPortReg = FALSE;
        }
        if (Ctx->DataPortReg) {
            Ctx->SdioIface.UnregisterPort(Ctx->SdioIface.Header.Context, MAGI_SDIO_PORT_BT_DATA);
            Ctx->DataPortReg = FALSE;
        }
        if (Ctx->ServiceEnabled) {
            (VOID)Ctx->SdioIface.SetServiceState(
                Ctx->SdioIface.Header.Context, MagiSdioServiceBt, FALSE);
            Ctx->ServiceEnabled = FALSE;
        }
    }

    WdfSpinLockAcquire(Ctx->RxLock);
    RtlZeroMemory(&Ctx->EventRing, sizeof(Ctx->EventRing));
    RtlZeroMemory(&Ctx->AclRing, sizeof(Ctx->AclRing));
    WdfSpinLockRelease(Ctx->RxLock);
}

static VOID MagiBtDispatchIoControl(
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

    if (IoControlCode == IOCTL_BTHX_GET_VERSION ||
        IoControlCode == IOCTL_BTHX_SET_VERSION ||
        IoControlCode == IOCTL_BTHX_QUERY_CAPABILITIES ||
        IoControlCode == IOCTL_BTHX_WRITE_HCI ||
        IoControlCode == IOCTL_BTHX_READ_HCI) {
        if (WdfRequestWdmGetIrp(Request)->RequestorMode != KernelMode) {
            WdfRequestCompleteWithInformation(Request, STATUS_ACCESS_DENIED, 0u);
            return;
        }
    }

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
                /* Windows bthmini.sys requires ScoSupportHCIBypass (2) and MaxScoChannels == 1 for BTHX v1. */
                caps->ScoSupport           = ScoSupportHCIBypass;
                caps->MaxScoChannels       = 1u;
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
            if (wr && outWritten && outLen >= sizeof(ULONG) &&
                inLen >= FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) &&
                (wr->Type == HciPacketCommand || wr->Type == HciPacketAclData) &&
                wr->DataLen > 0u &&
                wr->DataLen <= MAGI_BT_MAX_PKT - 1u &&
                inLen >= FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + wr->DataLen) {
                UCHAR    pktType  = (UCHAR)wr->Type;
                ULONG    dataLen  = wr->DataLen;
                UCHAR    sdioPort = (pktType == (UCHAR)HciPacketCommand)
                                        ? MAGI_SDIO_PORT_BT_CMD
                                        : MAGI_SDIO_PORT_BT_DATA;
                NTSTATUS txSt = STATUS_DEVICE_NOT_READY;

                /* Default queue runs at WdfExecutionLevelPassive; TxLock serializes TxBuf + SDIO TX. */
                WdfWaitLockAcquire(ctx->TxLock, NULL);
                if (ctx->SdioBound && ctx->TransportReady && ctx->ServiceEnabled) {
                    ctx->TxBuf[0] = pktType;
                    RtlCopyMemory(&ctx->TxBuf[1], wr->Data, dataLen);
                    txSt = ctx->SdioIface.SendPortPacket(
                        ctx->SdioIface.Header.Context,
                        sdioPort,
                        ctx->TxBuf,
                        1u + dataLen);
                }
                WdfWaitLockRelease(ctx->TxLock);

                if (NT_SUCCESS(txSt)) {
                    *outWritten = dataLen;
                    info        = sizeof(ULONG);
                    status      = STATUS_SUCCESS;
                } else {
                    *outWritten = 0u;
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
            SIZE_T outLen = 0u;
            const VOID * pktTypePtr = BtGetInputBuffer(Request, &inLen);
            PVOID outBuf = BtGetOutputBuffer(Request, &outLen);
            BTHX_HCI_PACKET_TYPE reqType = HciPacketCommand;
            ULONG minPayload = 0u;
            WDFQUEUE targetQ = NULL;
            MAGI_BT_RING * ring = NULL;
            BOOLEAN haveData = FALSE;

            /* bthmini.sys passes a 4-byte BTHX_HCI_PACKET_TYPE selector (HciPacketEvent / HciPacketAclData). */
            if (!pktTypePtr || inLen != sizeof(BTHX_HCI_PACKET_TYPE)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            RtlCopyMemory(&reqType, pktTypePtr, sizeof(reqType));
            if (reqType == HciPacketEvent) {
                targetQ    = ctx->EventReadQueue;
                ring       = &ctx->EventRing;
                minPayload = 2u;
            } else if (reqType == HciPacketAclData) {
                targetQ    = ctx->AclReadQueue;
                ring       = &ctx->AclRing;
                minPayload = 4u;
            } else {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            if (!outBuf || outLen < FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + minPayload) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            WdfSpinLockAcquire(ctx->RxLock);
            if (!ctx->RxActive) {
                status   = STATUS_DEVICE_NOT_READY;
                haveData = TRUE;
            } else if (!BtRingIsEmpty(ring)) {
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
                return;
            }
            break;
        }

        default:
        {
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

_Use_decl_annotations_
static VOID MagiBtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ SIZE_T OutputBufferLength,
    _In_ SIZE_T InputBufferLength,
    _In_ ULONG IoControlCode)
{
    MagiBtDispatchIoControl(Queue, Request, OutputBufferLength, InputBufferLength, IoControlCode);
}

_Use_decl_annotations_
static VOID MagiBtIoInternalDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ SIZE_T OutputBufferLength,
    _In_ SIZE_T InputBufferLength,
    _In_ ULONG IoControlCode)
{
    MagiBtDispatchIoControl(Queue, Request, OutputBufferLength, InputBufferLength, IoControlCode);
}

_Use_decl_annotations_
static NTSTATUS MagiBtPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_BT_CTX ctx = MagiBtGetCtx(Device);
    NTSTATUS     st;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    WdfSpinLockAcquire(ctx->RxLock);
    RtlZeroMemory(&ctx->EventRing, sizeof(ctx->EventRing));
    RtlZeroMemory(&ctx->AclRing, sizeof(ctx->AclRing));
    WdfSpinLockRelease(ctx->RxLock);

    if (ctx->SdioBound) {
        return STATUS_SUCCESS;
    }

    RtlZeroMemory(&ctx->SdioIface, sizeof(ctx->SdioIface));
    st = WdfFdoQueryForInterface(
        Device,
        &GUID_MAGI_SDIO_INTERFACE,
        (PINTERFACE)&ctx->SdioIface,
        sizeof(ctx->SdioIface),
        MAGI_SDIO_IFACE_VERSION_1,
        NULL);
    if (!NT_SUCCESS(st)) {
        RtlZeroMemory(&ctx->SdioIface, sizeof(ctx->SdioIface));
        return st;
    }

    if (ctx->SdioIface.Header.Size < sizeof(MAGI_SDIO_INTERFACE_V1) ||
        ctx->SdioIface.Header.Version != MAGI_SDIO_IFACE_VERSION_1 ||
        !ctx->SdioIface.Header.InterfaceDereference ||
        !ctx->SdioIface.RegisterPort ||
        !ctx->SdioIface.UnregisterPort ||
        !ctx->SdioIface.SetServiceState ||
        !ctx->SdioIface.SendPortPacket ||
        !ctx->SdioIface.QueryBusInfo) {
        if (ctx->SdioIface.Header.InterfaceDereference) {
            ctx->SdioIface.Header.InterfaceDereference(ctx->SdioIface.Header.Context);
        }
        RtlZeroMemory(&ctx->SdioIface, sizeof(ctx->SdioIface));
        return STATUS_REVISION_MISMATCH;
    }

    ctx->SdioBound = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiBtD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_BT_CTX ctx = MagiBtGetCtx(Device);
    NTSTATUS     st;

    UNREFERENCED_PARAMETER(PreviousState);

    if (!ctx || !ctx->SdioBound) {
        return STATUS_SUCCESS;
    }

    if (ctx->EventReadQueue) {
        WdfIoQueueStart(ctx->EventReadQueue);
    }
    if (ctx->AclReadQueue) {
        WdfIoQueueStart(ctx->AclReadQueue);
    }
    WdfSpinLockAcquire(ctx->RxLock);
    ctx->RxActive = TRUE;
    WdfSpinLockRelease(ctx->RxLock);

    if (!ctx->CmdPortReg) {
        st = ctx->SdioIface.RegisterPort(
            ctx->SdioIface.Header.Context, MAGI_SDIO_PORT_BT_CMD, MagiBtSdioRxCallback, ctx);
        if (!NT_SUCCESS(st)) {
            MagiBtDeactivateSdio(ctx);
            return st;
        }
        ctx->CmdPortReg = TRUE;
    }
    if (!ctx->DataPortReg) {
        st = ctx->SdioIface.RegisterPort(
            ctx->SdioIface.Header.Context, MAGI_SDIO_PORT_BT_DATA, MagiBtSdioRxCallback, ctx);
        if (!NT_SUCCESS(st)) {
            MagiBtDeactivateSdio(ctx);
            return st;
        }
        ctx->DataPortReg = TRUE;
    }
    if (!ctx->ServiceEnabled) {
        st = ctx->SdioIface.SetServiceState(
            ctx->SdioIface.Header.Context, MagiSdioServiceBt, TRUE);
        if (!NT_SUCCESS(st)) {
            MagiBtDeactivateSdio(ctx);
            return st;
        }
        ctx->ServiceEnabled = TRUE;
    }

    WdfWaitLockAcquire(ctx->TxLock, NULL);
    ctx->TransportReady = TRUE;
    WdfWaitLockRelease(ctx->TxLock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiBtD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_BT_CTX ctx = MagiBtGetCtx(Device);
    UNREFERENCED_PARAMETER(TargetState);
    MagiBtDeactivateSdio(ctx);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiBtReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_BT_CTX           ctx = MagiBtGetCtx(Device);
    MAGI_SDIO_INTERFACE_V1 localIface;
    BOOLEAN                needDeref = FALSE;

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    MagiBtDeactivateSdio(ctx);
    if (ctx) {
        RtlZeroMemory(&localIface, sizeof(localIface));
        WdfWaitLockAcquire(ctx->TxLock, NULL);
        if (ctx->SdioBound) {
            localIface     = ctx->SdioIface;
            needDeref      = TRUE;
            ctx->SdioBound = FALSE;
            RtlZeroMemory(&ctx->SdioIface, sizeof(ctx->SdioIface));
        }
        WdfWaitLockRelease(ctx->TxLock);
        if (needDeref && localIface.Header.InterfaceDereference) {
            localIface.Header.InterfaceDereference(localIface.Header.Context);
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiBtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attrs;
    WDF_IO_QUEUE_CONFIG          qcfg;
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
    qcfg.EvtIoInternalDeviceControl = MagiBtIoInternalDeviceControl;
    /* WdfIoQueueCreate automatically parents the queue to device and rejects non-NULL ParentObject. */
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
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
    return WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->AclReadQueue);
}

_Use_decl_annotations_
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&cfg, MagiBtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
