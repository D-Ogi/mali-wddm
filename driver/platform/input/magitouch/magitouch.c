/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 KMDF + VHF Multi-Touch HID Driver (magitouch.sys) for Silead GSL3673
 * on Rockchip RK3562 I2C2 (0xFFA10000 @ addr 0x40, GPIO0_B7 RST, GPIO0_C3 IRQ, ACPI\RKCP3673).
 */

#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata"
#include <ntddk.h>
#include <wdf.h>
#include <vhf.h>

#include "magitouch_hid.h"

#define MAGI_TOUCH_POOL_TAG ((ULONG)'HGTM')

typedef struct _MAGI_TOUCH_DEV_CTX {
    WDFDEVICE            Device;
    VHFHANDLE            VhfHandle;
    WDFTIMER             PollTimer;
    WDFWAITLOCK          PollLock;
    volatile UCHAR *     I2cBase;
    SIZE_T               I2cLen;
    volatile UCHAR *     Gpio0Base;
    BOOLEAN              IsRk3562Hw;
    BOOLEAN              FirmwareLoaded;
    volatile LONG        D0Active;
    USHORT               ScanTick;
    magi_touch_tracker_t Tracker;
} MAGI_TOUCH_DEV_CTX, *PMAGI_TOUCH_DEV_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_TOUCH_DEV_CTX, MagiTouchGetCtx)

static VOID MagiTouchSleepMs(_In_ ULONG Millis)
{
    LARGE_INTEGER delay;
    delay.QuadPart = -((LONGLONG)Millis * 10000LL);
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

static VOID RkGpio0SetOutput(_In_ PMAGI_TOUCH_DEV_CTX Ctx, _In_ ULONG Pin, _In_ BOOLEAN High)
{
    ULONG drOff  = (Pin < 16u) ? RK_GPIO_SWPORT_DR_L : RK_GPIO_SWPORT_DR_H;
    ULONG ddrOff = (Pin < 16u) ? RK_GPIO_SWPORT_DDR_L : RK_GPIO_SWPORT_DDR_H;
    ULONG bit    = 1u << (Pin & 15u);
    ULONG mask   = bit << 16;

    if (!Ctx->IsRk3562Hw || !Ctx->Gpio0Base) {
        return;
    }
    /* Atomic hardware write-masked GPIO direction = output, data = High/Low. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0Base + ddrOff), mask | bit);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0Base + drOff), mask | (High ? bit : 0u));
}

static BOOLEAN RkI2cWaitIpd(_In_ PMAGI_TOUCH_DEV_CTX Ctx, _In_ ULONG Mask)
{
    ULONG i;
    /* Short-spin <= 50 us (normal 400 KHz transfer takes ~25 us), then yield at PASSIVE_LEVEL up to 10 ms. */
    for (i = 0u; i < 25u; i++) {
        ULONG ipd = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD));
        if ((ipd & (1u << 6)) != 0u) { /* NAK */
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), 0xFFu);
            return FALSE;
        }
        if ((ipd & Mask) == Mask) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), Mask);
            return TRUE;
        }
        KeStallExecutionProcessor(2u);
    }
    for (i = 0u; i < 10u; i++) {
        ULONG ipd;
        MagiTouchSleepMs(1u);
        ipd = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD));
        if ((ipd & (1u << 6)) != 0u) { /* NAK */
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), 0xFFu);
            return FALSE;
        }
        if ((ipd & Mask) == Mask) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), Mask);
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN RkI2cWriteBytes(
    _In_ PMAGI_TOUCH_DEV_CTX Ctx,
    _In_ UCHAR Addr7,
    _In_ UCHAR Reg,
    _In_reads_(Len) const UCHAR * Data,
    _In_ ULONG Len)
{
    ULONG txBuf[8];
    UCHAR * bytes = (UCHAR *)txBuf;
    ULONG total = 2u + Len;
    ULONG words;
    ULONG i;

    if (!Ctx->I2cBase || total > 32u) {
        return FALSE;
    }

    RtlZeroMemory(txBuf, sizeof(txBuf));
    bytes[0] = (UCHAR)(Addr7 << 1);
    bytes[1] = Reg;
    if (Len > 0u && Data) {
        RtlCopyMemory(bytes + 2, Data, Len);
    }

    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), 0xFFu);
    /* Start + TX mode + I2C enable + ACK */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0x00000009u);
    if (!RkI2cWaitIpd(Ctx, 1u << 4)) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0u);
        return FALSE;
    }

    words = (total + 3u) / 4u;
    for (i = 0u; i < words; i++) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_TXDATA_BASE + i * 4u), txBuf[i]);
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0x00000001u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_MTXCNT), total);
    if (!RkI2cWaitIpd(Ctx, 1u << 2)) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0u);
        return FALSE;
    }

    /* Stop */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0x00000011u);
    (VOID)RkI2cWaitIpd(Ctx, 1u << 5);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0u);
    return TRUE;
}

static BOOLEAN RkI2cReadBytes(
    _In_ PMAGI_TOUCH_DEV_CTX Ctx,
    _In_ UCHAR Addr7,
    _In_ UCHAR Reg,
    _Out_writes_(Len) UCHAR * Out,
    _In_ ULONG Len)
{
    ULONG rxBuf[8];
    ULONG words;
    ULONG i;

    if (!Ctx->I2cBase || !Out || Len == 0u || Len > 32u) {
        return FALSE;
    }

    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), 0xFFu);
    /* Mode 1 = register-address TX then RX, I2C_EN | START | LASTACK | ACTACK */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0x0000006Bu);
    if (!RkI2cWaitIpd(Ctx, 1u << 4)) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0u);
        return FALSE;
    }

    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_MRXADDR), (1u << 24) | ((ULONG)Addr7 << 1));
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_MRXRADDR), (1u << 24) | (ULONG)Reg);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0x00000063u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_MRXCNT), Len);
    if (!RkI2cWaitIpd(Ctx, 1u << 3)) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0u);
        return FALSE;
    }

    words = (Len + 3u) / 4u;
    for (i = 0u; i < words; i++) {
        rxBuf[i] = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_RXDATA_BASE + i * 4u));
    }
    RtlCopyMemory(Out, rxBuf, Len);

    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0x00000011u);
    (VOID)RkI2cWaitIpd(Ctx, 1u << 5);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), 0u);
    return TRUE;
}

static VOID GslLoadRuntimeFirmware(_Inout_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    UNICODE_STRING    fwPath;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK   iosb;
    HANDLE            hFile = NULL;
    FILE_STANDARD_INFORMATION fsi;
    PUCHAR            buf = NULL;
    NTSTATUS          status;
    UCHAR             cmd;

    /* Hardware reset pulse on GPIO0_B7 (pin 15). */
    RkGpio0SetOutput(Ctx, GSL3673_RST_PIN, FALSE);
    MagiTouchSleepMs(10u);
    RkGpio0SetOutput(Ctx, GSL3673_RST_PIN, TRUE);
    MagiTouchSleepMs(20u);

    /* Configure I2C2 clock divider for ~400 KHz fast mode (safe default). */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CLKDIV), 0x00060006u);

    RtlInitUnicodeString(&fwPath, L"\\SystemRoot\\System32\\drivers\\MagiFw\\gsl3673_u10.fw");
    InitializeObjectAttributes(&oa, &fwPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    status = ZwCreateFile(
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
    if (!NT_SUCCESS(status)) {
        return; /* Firmware blob not provisioned yet; driver stays cleanly loaded. */
    }

    status = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (NT_SUCCESS(status) && fsi.EndOfFile.QuadPart >= 8 && fsi.EndOfFile.QuadPart <= (256 * 1024)) {
        SIZE_T len = (SIZE_T)fsi.EndOfFile.QuadPart;
        buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, len, MAGI_TOUCH_POOL_TAG);
        if (buf) {
            status = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, buf, (ULONG)len, NULL, NULL);
            if (NT_SUCCESS(status) && iosb.Information >= 8u) {
                const gsl_fw_entry_t * entries = (const gsl_fw_entry_t *)buf;
                SIZE_T count = iosb.Information / sizeof(gsl_fw_entry_t);
                SIZE_T i;

                /* Silead GSL3673 pre-download reset & register clear sequence (abort immediately on I2C error). */
                BOOLEAN fwOk = TRUE;
                cmd = 0x88u;
                if (!RkI2cWriteBytes(Ctx, GSL3673_I2C_ADDR, GSL_REG_STATUS, &cmd, 1u)) {
                    fwOk = FALSE;
                }
                if (fwOk) {
                    MagiTouchSleepMs(10u);
                    cmd = 0x01u;
                    fwOk = RkI2cWriteBytes(Ctx, GSL3673_I2C_ADDR, 0x80u, &cmd, 1u);
                }
                if (fwOk) {
                    MagiTouchSleepMs(5u);
                    cmd = 0x04u;
                    fwOk = RkI2cWriteBytes(Ctx, GSL3673_I2C_ADDR, 0xE4u, &cmd, 1u);
                }
                if (fwOk) {
                    MagiTouchSleepMs(5u);
                    cmd = 0x00u;
                    fwOk = RkI2cWriteBytes(Ctx, GSL3673_I2C_ADDR, 0xBCu, &cmd, 1u);
                }
                if (fwOk) {
                    MagiTouchSleepMs(10u);
                    for (i = 0u; i < count; i++) {
                        UCHAR reg = (UCHAR)(entries[i].offset & 0xFFu);
                        UCHAR v4[4];
                        v4[0] = (UCHAR)(entries[i].val & 0xFFu);
                        v4[1] = (UCHAR)((entries[i].val >> 8) & 0xFFu);
                        v4[2] = (UCHAR)((entries[i].val >> 16) & 0xFFu);
                        v4[3] = (UCHAR)((entries[i].val >> 24) & 0xFFu);
                        /* Silead GSL3673 accepts 4-byte LE writes for both 0xF0 page select and data regs. */
                        if (!RkI2cWriteBytes(Ctx, GSL3673_I2C_ADDR, reg, v4, 4u)) {
                            fwOk = FALSE;
                            break;
                        }
                    }
                }
                if (fwOk) {
                    /* Release DSP reset and verify startup. */
                    cmd = 0x00u;
                    fwOk = RkI2cWriteBytes(Ctx, GSL3673_I2C_ADDR, GSL_REG_STATUS, &cmd, 1u);
                }
                if (fwOk) {
                    MagiTouchSleepMs(20u);
                    Ctx->FirmwareLoaded = TRUE;
                }
            }
            ExFreePoolWithTag(buf, MAGI_TOUCH_POOL_TAG);
        }
    }

    ZwClose(hFile);
}

static VOID MagiTouchGetFeature(
    _In_ PVOID VhfClientContext,
    _In_ VHFOPERATIONHANDLE VhfOperationHandle,
    _In_opt_ PVOID VhfOperationContext,
    _In_ PHID_XFER_PACKET HidTransferPacket)
{
    UNREFERENCED_PARAMETER(VhfClientContext);
    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket &&
        HidTransferPacket->reportBuffer != NULL &&
        HidTransferPacket->reportId == MAGI_TOUCH_FEATURE_MAX_ID &&
        HidTransferPacket->reportBufferLen >= 2u) {
        HidTransferPacket->reportBuffer[0] = MAGI_TOUCH_FEATURE_MAX_ID;
        HidTransferPacket->reportBuffer[1] = (UCHAR)MAGI_TOUCH_MAX_CONTACTS;
        VhfAsyncOperationComplete(VhfOperationHandle, STATUS_SUCCESS);
        return;
    }

    VhfAsyncOperationComplete(VhfOperationHandle, STATUS_INVALID_DEVICE_REQUEST);
}

static VOID MagiTouchPollTimer(_In_ WDFTIMER Timer)
{
    WDFDEVICE            dev = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PMAGI_TOUCH_DEV_CTX  ctx = MagiTouchGetCtx(dev);
    UCHAR                raw[44];
    magi_hid_touch_report_t report;
    HID_XFER_PACKET      pkt;

    if (!ctx || !ctx->VhfHandle || !ctx->I2cBase || !ctx->FirmwareLoaded) {
        return;
    }

    /* Read 44-byte GSL3673 touch packet (0x80..0xAB) in 24-byte + 20-byte RK-I2C bursts. */
    if (RkI2cReadBytes(ctx, GSL3673_I2C_ADDR, GSL_REG_DATA, raw, 24u) &&
        RkI2cReadBytes(ctx, GSL3673_I2C_ADDR, (UCHAR)(GSL_REG_DATA + 24u), raw + 24, 20u)) {
        ctx->ScanTick += 100u; /* 10 ms = 100 * 100 us */
        if (magi_touch_parse_gsl_packet(raw, ctx->ScanTick, &ctx->Tracker, &report) &&
            report.contact_count > 0u) {
            pkt.reportBuffer    = (PUCHAR)&report;
            pkt.reportBufferLen = sizeof(report);
            pkt.reportId        = MAGI_TOUCH_REPORT_ID;
            (VOID)VhfReadReportSubmit(ctx->VhfHandle, &pkt);
        }
    }

    /* Re-arm one-shot passive timer under PollLock to eliminate D0Exit TOCTOU. */
    if (ctx->PollLock) {
        WdfWaitLockAcquire(ctx->PollLock, NULL);
        if (ctx->D0Active != 0) {
            (VOID)WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(10));
        }
        WdfWaitLockRelease(ctx->PollLock);
    }
}

static NTSTATUS MagiTouchPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_TOUCH_DEV_CTX ctx = MagiTouchGetCtx(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG i;
    VHF_CONFIG vhfCfg;
    NTSTATUS status;
    PHYSICAL_ADDRESS gpioPhys;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    for (i = 0u; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc && desc->Type == CmResourceTypeMemory && !ctx->I2cBase && desc->u.Memory.Length >= 0x220u) {
            ctx->I2cBase = (volatile UCHAR *)MmMapIoSpaceEx(
                desc->u.Memory.Start,
                desc->u.Memory.Length,
                PAGE_READWRITE | PAGE_NOCACHE);
            ctx->I2cLen     = ctx->I2cBase ? desc->u.Memory.Length : 0u;
            ctx->IsRk3562Hw = (ctx->I2cBase != NULL && desc->u.Memory.Start.QuadPart == 0xFFA10000LL) ? TRUE : FALSE;
        }
    }

    if (ctx->IsRk3562Hw) {
        gpioPhys.QuadPart = (LONGLONG)RK_GPIO0_BASE;
        ctx->Gpio0Base = (volatile UCHAR *)MmMapIoSpaceEx(gpioPhys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    }

    if (ctx->I2cBase) {
        GslLoadRuntimeFirmware(ctx);
    }

    VHF_CONFIG_INIT(
        &vhfCfg,
        WdfDeviceWdmGetDeviceObject(Device),
        (USHORT)g_MagiTouchHidReportDescLen,
        (PUCHAR)g_MagiTouchHidReportDesc);
    vhfCfg.VendorID               = 0x2808u; /* Silead */
    vhfCfg.ProductID              = 0x3673u; /* GSL3673 */
    vhfCfg.VersionNumber          = 0x0100u;
    vhfCfg.VhfClientContext       = ctx;
    vhfCfg.EvtVhfAsyncOperationGetFeature = MagiTouchGetFeature;

    status = VhfCreate(&vhfCfg, &ctx->VhfHandle);
    if (!NT_SUCCESS(status)) {
        if (ctx->I2cBase) {
            MmUnmapIoSpace((PVOID)ctx->I2cBase, ctx->I2cLen);
            ctx->I2cBase = NULL;
        }
        if (ctx->Gpio0Base) {
            MmUnmapIoSpace((PVOID)ctx->Gpio0Base, 0x1000u);
            ctx->Gpio0Base = NULL;
        }
        return status;
    }

    status = VhfStart(ctx->VhfHandle);
    if (!NT_SUCCESS(status)) {
        VhfDelete(ctx->VhfHandle, TRUE);
        ctx->VhfHandle = NULL;
        if (ctx->I2cBase) {
            MmUnmapIoSpace((PVOID)ctx->I2cBase, ctx->I2cLen);
            ctx->I2cBase = NULL;
        }
        if (ctx->Gpio0Base) {
            MmUnmapIoSpace((PVOID)ctx->Gpio0Base, 0x1000u);
            ctx->Gpio0Base = NULL;
        }
        return status;
    }

    /* PollTimer is started in EvtDeviceD0Entry and stopped in EvtDeviceD0Exit. */
    return STATUS_SUCCESS;
}

static NTSTATUS MagiTouchReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_TOUCH_DEV_CTX ctx = MagiTouchGetCtx(Device);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (ctx->PollLock) {
        WdfWaitLockAcquire(ctx->PollLock, NULL);
        ctx->D0Active = 0;
        if (ctx->PollTimer) {
            (VOID)WdfTimerStop(ctx->PollTimer, FALSE);
        }
        WdfWaitLockRelease(ctx->PollLock);
    } else {
        ctx->D0Active = 0;
    }
    if (ctx->PollTimer) {
        WdfTimerStop(ctx->PollTimer, TRUE);
    }
    if (ctx->VhfHandle) {
        VhfDelete(ctx->VhfHandle, TRUE);
        ctx->VhfHandle = NULL;
    }
    if (ctx->I2cBase) {
        MmUnmapIoSpace((PVOID)ctx->I2cBase, ctx->I2cLen);
        ctx->I2cBase = NULL;
    }
    ctx->I2cLen         = 0u;
    ctx->IsRk3562Hw     = FALSE;
    ctx->FirmwareLoaded = FALSE;
    RtlZeroMemory(&ctx->Tracker, sizeof(ctx->Tracker));
    if (ctx->Gpio0Base) {
        MmUnmapIoSpace((PVOID)ctx->Gpio0Base, 0x1000u);
        ctx->Gpio0Base = NULL;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiTouchD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_TOUCH_DEV_CTX ctx = MagiTouchGetCtx(Device);
    UNREFERENCED_PARAMETER(PreviousState);
    if (ctx) {
        if (ctx->PollLock) {
            WdfWaitLockAcquire(ctx->PollLock, NULL);
            ctx->D0Active = 1;
            if (ctx->PollTimer && ctx->I2cBase && ctx->FirmwareLoaded) {
                (VOID)WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(10));
            }
            WdfWaitLockRelease(ctx->PollLock);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiTouchD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_TOUCH_DEV_CTX ctx = MagiTouchGetCtx(Device);
    UNREFERENCED_PARAMETER(TargetState);
    if (ctx) {
        if (ctx->PollLock) {
            WdfWaitLockAcquire(ctx->PollLock, NULL);
            ctx->D0Active = 0;
            if (ctx->PollTimer) {
                (VOID)WdfTimerStop(ctx->PollTimer, FALSE);
            }
            WdfWaitLockRelease(ctx->PollLock);
        } else {
            ctx->D0Active = 0;
        }
        if (ctx->PollTimer) {
            WdfTimerStop(ctx->PollTimer, TRUE);
        }
        RtlZeroMemory(&ctx->Tracker, sizeof(ctx->Tracker));
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiTouchDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attrs;
    WDF_TIMER_CONFIG             tcfg;
    WDFDEVICE                    device;
    PMAGI_TOUCH_DEV_CTX          ctx;
    NTSTATUS                     status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = MagiTouchPrepareHardware;
    pnp.EvtDeviceReleaseHardware = MagiTouchReleaseHardware;
    pnp.EvtDeviceD0Entry         = MagiTouchD0Entry;
    pnp.EvtDeviceD0Exit          = MagiTouchD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, MAGI_TOUCH_DEV_CTX);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = MagiTouchGetCtx(device);
    ctx->Device = device;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->PollLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT(&tcfg, MagiTouchPollTimer);
    tcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&tcfg, &attrs, &ctx->PollTimer);
    return status;
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, MagiTouchDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
