/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 KMDF Bluetooth HCI Transport Driver (BTHX, magibt.sys)
 * for SeekWave SKW6621S on Rockchip RK3562 DW-APB-UART1 (0xFF670000, ACPI\RKCP662B).
 *
 * Implements standard Microsoft BTHX IOCTLs so inbox bthport.sys provides full
 * Windows 11 Bluetooth 5.x (Settings UI, BLE, HID, A2DP) natively.
 */

#include <ntddk.h>
#include <wdf.h>
#include <bthxddi.h>

#include "magibt_hci.h"

#define RK_GPIO_SWPORT_DR_H   0x0004u
#define RK_GPIO_SWPORT_DDR_H  0x000Cu

typedef struct _MAGI_BT_CTX {
    WDFDEVICE        Device;
    WDFQUEUE         ReadQueue;
    WDFTIMER         RxTimer;
    volatile UCHAR * UartBase;
    SIZE_T           UartLen;
    volatile UCHAR * Gpio0Base;
    BTHX_VERSION     NegotiatedVersion;
    magi_h4_framer_t Framer;
    BOOLEAN          UartReady;
} MAGI_BT_CTX, *PMAGI_BT_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_BT_CTX, MagiBtGetCtx)

static VOID BtUartInit(_Inout_ PMAGI_BT_CTX Ctx)
{
    ULONG bit  = 1u << (SKW_BT_WAKE_PIN & 15u);
    ULONG mask = bit << 16;

    if (Ctx->Gpio0Base) {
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

static VOID BtUartWriteBytes(_In_ PMAGI_BT_CTX Ctx, _In_reads_(Len) const UCHAR * Data, _In_ ULONG Len)
{
    ULONG i;
    ULONG wait;

    if (!Ctx->UartBase || !Ctx->UartReady) {
        return;
    }

    for (i = 0u; i < Len; i++) {
        for (wait = 0u; wait < 10000u; wait++) {
            if ((READ_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_LSR)) & UART_LSR_THRE) != 0u) {
                break;
            }
            KeStallExecutionProcessor(1u);
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->UartBase + UART_RBR_THR_DLL), Data[i]);
    }
}

static VOID MagiBtRxPollTimer(_In_ WDFTIMER Timer)
{
    WDFDEVICE    dev = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PMAGI_BT_CTX ctx = MagiBtGetCtx(dev);
    ULONG        budget = 256u;

    if (!ctx || !ctx->UartBase || !ctx->UartReady) {
        return;
    }

    while (budget-- > 0u) {
        ULONG lsr = READ_REGISTER_ULONG((volatile ULONG *)(ctx->UartBase + UART_LSR));
        UCHAR b;
        if ((lsr & UART_LSR_DR) == 0u) {
            break;
        }
        b = (UCHAR)(READ_REGISTER_ULONG((volatile ULONG *)(ctx->UartBase + UART_RBR_THR_DLL)) & 0xFFu);
        if (magi_h4_framer_push(&ctx->Framer, b)) {
            WDFREQUEST req = NULL;
            if (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ctx->ReadQueue, &req))) {
                PBTHX_HCI_READ_WRITE_CONTEXT outCtx = NULL;
                SIZE_T outLen = 0u;
                ULONG  payloadLen = (ctx->Framer.len > 1u) ? (ctx->Framer.len - 1u) : 0u;
                if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(
                        req,
                        sizeof(BTHX_HCI_READ_WRITE_CONTEXT) + payloadLen,
                        (PVOID *)&outCtx,
                        &outLen))) {
                    outCtx->DataLen = payloadLen;
                    outCtx->Type    = ctx->Framer.buf[0];
                    if (payloadLen > 0u) {
                        RtlCopyMemory(outCtx->Data, &ctx->Framer.buf[1], payloadLen);
                    }
                    WdfRequestCompleteWithInformation(
                        req,
                        STATUS_SUCCESS,
                        FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + payloadLen);
                } else {
                    WdfRequestComplete(req, STATUS_BUFFER_TOO_SMALL);
                }
            }
            magi_h4_framer_reset(&ctx->Framer);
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
            PBTHX_VERSION ver = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(BTHX_VERSION), (PVOID *)&ver, NULL);
            if (NT_SUCCESS(status)) {
                ver->Version = BTHX_DDI_VERSION_1;
                info = sizeof(BTHX_VERSION);
            }
            break;
        }

        case IOCTL_BTHX_SET_VERSION:
        {
            PBTHX_VERSION ver = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(BTHX_VERSION), (PVOID *)&ver, NULL);
            if (NT_SUCCESS(status)) {
                ctx->NegotiatedVersion = *ver;
            }
            break;
        }

        case IOCTL_BTHX_QUERY_CAPABILITIES:
        {
            PBTHX_CAPABILITIES caps = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(BTHX_CAPABILITIES), (PVOID *)&caps, NULL);
            if (NT_SUCCESS(status)) {
                RtlZeroMemory(caps, sizeof(*caps));
                caps->MaxAclTransferInSize = 1024u;
                caps->ScoSupport           = ScoSupportNone;
                caps->MaxScoChannels       = 0u;
                caps->IsDeviceIdleCapable  = FALSE;
                caps->IsDeviceWakeCapable  = FALSE;
                info = sizeof(BTHX_CAPABILITIES);
            }
            break;
        }

        case IOCTL_BTHX_WRITE_HCI:
        {
            PBTHX_HCI_READ_WRITE_CONTEXT wr = NULL;
            SIZE_T len = 0u;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(BTHX_HCI_READ_WRITE_CONTEXT), (PVOID *)&wr, &len);
            if (NT_SUCCESS(status) && wr->DataLen <= MAGI_BT_MAX_PKT - 1u) {
                UCHAR h4Type = (UCHAR)wr->Type;
                BtUartWriteBytes(ctx, &h4Type, 1u);
                if (wr->DataLen > 0u) {
                    BtUartWriteBytes(ctx, wr->Data, wr->DataLen);
                }
                info = wr->DataLen;
                status = STATUS_SUCCESS;
            }
            break;
        }

        case IOCTL_BTHX_READ_HCI:
            status = WdfRequestForwardToIoQueue(Request, ctx->ReadQueue);
            if (NT_SUCCESS(status)) {
                return; /* Completed asynchronously when H4 packet arrives */
            }
            break;

        default:
            status = STATUS_NOT_SUPPORTED;
            break;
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
        if (desc && desc->Type == CmResourceTypeMemory && !ctx->UartBase) {
            ctx->UartBase = (volatile UCHAR *)MmMapIoSpaceEx(
                desc->u.Memory.Start,
                desc->u.Memory.Length,
                PAGE_READWRITE | PAGE_NOCACHE);
            ctx->UartLen = desc->u.Memory.Length;
        }
    }

    gpioPhys.QuadPart = (LONGLONG)RK_GPIO0_BASE;
    ctx->Gpio0Base = (volatile UCHAR *)MmMapIoSpaceEx(gpioPhys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    magi_h4_framer_reset(&ctx->Framer);
    BtUartInit(ctx);
    WdfTimerStart(ctx->RxTimer, WDF_REL_TIMEOUT_IN_MS(5));
    return STATUS_SUCCESS;
}

static NTSTATUS MagiBtReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_BT_CTX ctx = MagiBtGetCtx(Device);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (ctx->RxTimer) {
        WdfTimerStop(ctx->RxTimer, TRUE);
    }
    if (ctx->UartBase) {
        MmUnmapIoSpace((PVOID)ctx->UartBase, ctx->UartLen);
        ctx->UartBase = NULL;
    }
    if (ctx->Gpio0Base) {
        MmUnmapIoSpace((PVOID)ctx->Gpio0Base, 0x1000u);
        ctx->Gpio0Base = NULL;
    }
    ctx->UartReady = FALSE;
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

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = MagiBtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = MagiBtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, MAGI_BT_CTX);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = MagiBtGetCtx(device);
    ctx->Device = device;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl = MagiBtIoDeviceControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchManual);
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->ReadQueue);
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
