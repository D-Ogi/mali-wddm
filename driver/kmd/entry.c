/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Magi ARM64 Windows 11 WDDM Display-Only Kernel-Mode Driver (magikmd.sys)
 * Stage M3 (UEFI GOP KMDOD) + Stage M4 (read-only Mali-G52 MMIO positive control).
 */

#include "magikmd.h"

const char g_MagiFlavourMarker[] = MAGI_FLAVOUR_MARKER;

static NTSTATUS APIENTRY MagiAddDevice(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _Outptr_ PVOID * MiniportDeviceContext)
{
    PMAGI_ADAPTER_CTX ctx;

    if (!PhysicalDeviceObject || !MiniportDeviceContext) {
        return STATUS_INVALID_PARAMETER;
    }

    ctx = (PMAGI_ADAPTER_CTX)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(MAGI_ADAPTER_CTX),
        MAGI_POOL_TAG);
    if (!ctx) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ctx->Pdo = PhysicalDeviceObject;
    *MiniportDeviceContext = ctx;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiStartDevice(
    _In_ PVOID MiniportDeviceContext,
    _In_ PDXGK_START_INFO DxgkStartInfo,
    _In_ PDXGKRNL_INTERFACE DxgkInterface,
    _Out_ PULONG NumberOfVideoPresentSources,
    _Out_ PULONG NumberOfChildren)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    DXGK_DEVICE_INFO  devInfo;
    NTSTATUS          status;

    if (!ctx || !DxgkStartInfo || !DxgkInterface ||
        !NumberOfVideoPresentSources || !NumberOfChildren) {
        return STATUS_INVALID_PARAMETER;
    }

    ctx->Dxgk        = *DxgkInterface;
    ctx->AdapterLuid = DxgkStartInfo->AdapterLuid;

    /* Populate baseline capability contract before hardware probing. */
    MagiPopulateBaseCaps(ctx);

    /* Query ACPI/PnP translated resources (Mali MMIO window) if provided. */
    RtlZeroMemory(&devInfo, sizeof(devInfo));
    status = ctx->Dxgk.DxgkCbGetDeviceInformation(ctx->Dxgk.DeviceHandle, &devInfo);
    if (NT_SUCCESS(status)) {
        (VOID)MagiProbeMaliMmioReadOnly(ctx, devInfo.TranslatedResourceList);
    }

    /* Acquire UEFI GOP post-display ownership from Windows Boot Manager / EDK II. */
    status = MagiAcquireAndMapPostDisplay(ctx);
    if (!NT_SUCCESS(status)) {
        MagiUnmapMaliMmio(ctx);
        return status;
    }

    ctx->Started = TRUE;
    *NumberOfVideoPresentSources = 1u;
    *NumberOfChildren            = 1u;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiStopDevice(
    _In_ PVOID MiniportDeviceContext)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    if (!ctx) {
        return STATUS_INVALID_PARAMETER;
    }

    ctx->Started        = FALSE;
    ctx->SourceVisible  = FALSE;
    ctx->VidPnCommitted = FALSE;
    MagiUnmapPostDisplay(ctx);
    MagiUnmapMaliMmio(ctx);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiRemoveDevice(
    _In_ PVOID MiniportDeviceContext)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    if (!ctx) {
        return STATUS_INVALID_PARAMETER;
    }

    MagiUnmapPostDisplay(ctx);
    MagiUnmapMaliMmio(ctx);
    ExFreePoolWithTag(ctx, MAGI_POOL_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiDispatchIoRequest(
    _In_ PVOID MiniportDeviceContext,
    _In_ ULONG VidPnSourceId,
    _In_ PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(VidPnSourceId);
    UNREFERENCED_PARAMETER(VideoRequestPacket);
    return STATUS_NOT_IMPLEMENTED;
}

static BOOLEAN APIENTRY MagiInterruptRoutine(
    _In_ PVOID MiniportDeviceContext,
    _In_ ULONG MessageNumber)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(MessageNumber);
    return FALSE;
}

static VOID APIENTRY MagiDpcRoutine(
    _In_ PVOID MiniportDeviceContext)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
}

static NTSTATUS APIENTRY MagiSetPowerState(
    _In_ PVOID MiniportDeviceContext,
    _In_ ULONG HardwareUid,
    _In_ DEVICE_POWER_STATE DevicePowerState,
    _In_ POWER_ACTION ActionType)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(HardwareUid);
    UNREFERENCED_PARAMETER(DevicePowerState);
    UNREFERENCED_PARAMETER(ActionType);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiNotifyAcpiEvent(
    _In_ PVOID MiniportDeviceContext,
    _In_ DXGK_EVENT_TYPE EventType,
    _In_ ULONG Event,
    _In_ PVOID Argument,
    _Out_ PULONG AcpiFlags)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(EventType);
    UNREFERENCED_PARAMETER(Event);
    UNREFERENCED_PARAMETER(Argument);
    if (AcpiFlags) {
        *AcpiFlags = 0u;
    }
    return STATUS_SUCCESS;
}

static VOID APIENTRY MagiResetDevice(
    _In_ PVOID MiniportDeviceContext)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
}

static VOID APIENTRY MagiUnload(VOID)
{
}

static NTSTATUS APIENTRY MagiQueryInterface(
    _In_ PVOID MiniportDeviceContext,
    _In_ PQUERY_INTERFACE QueryInterface)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(QueryInterface);
    return STATUS_NOT_SUPPORTED;
}

static VOID APIENTRY MagiControlEtwLogging(
    _In_ BOOLEAN Enable,
    _In_ ULONG Flags,
    _In_ UCHAR Level)
{
    UNREFERENCED_PARAMETER(Enable);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(Level);
}

static NTSTATUS APIENTRY MagiCollectDbgInfo(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_COLLECTDBGINFO * pCollectDbgInfo)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;
    SIZE_T            tagLen;
    SIZE_T            copyLen;

    if (!ctx || !pCollectDbgInfo || !pCollectDbgInfo->pBuffer || pCollectDbgInfo->BufferSize == 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    tagLen  = sizeof(MAGI_FLAVOUR_MARKER);
    copyLen = (pCollectDbgInfo->BufferSize < tagLen) ? pCollectDbgInfo->BufferSize : tagLen;
    RtlCopyMemory(pCollectDbgInfo->pBuffer, g_MagiFlavourMarker, copyLen);
#ifdef MAGI_WDDM_LAB_FLAVOUR
    if (pCollectDbgInfo->BufferSize > copyLen) {
        SIZE_T rem = pCollectDbgInfo->BufferSize - copyLen;
        SIZE_T labLen = sizeof(MAGI_LAB_ESC_MARKER);
        SIZE_T labCopy = (rem < labLen) ? rem : labLen;
        RtlCopyMemory((UCHAR *)pCollectDbgInfo->pBuffer + copyLen, g_MagiLabEscMarker, labCopy);
    }
#endif
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    KMDDOD_INITIALIZATION_DATA initData;

    if (!DriverObject || !RegistryPath) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(&initData, sizeof(initData));
    initData.Version = DXGKDDI_INTERFACE_VERSION_WDDM2_0;

    initData.DxgkDdiAddDevice                       = MagiAddDevice;
    initData.DxgkDdiStartDevice                     = MagiStartDevice;
    initData.DxgkDdiStopDevice                      = MagiStopDevice;
    initData.DxgkDdiRemoveDevice                    = MagiRemoveDevice;
    initData.DxgkDdiDispatchIoRequest               = MagiDispatchIoRequest;
    initData.DxgkDdiInterruptRoutine                = MagiInterruptRoutine;
    initData.DxgkDdiDpcRoutine                      = MagiDpcRoutine;
    initData.DxgkDdiQueryChildRelations             = MagiQueryChildRelations;
    initData.DxgkDdiQueryChildStatus                = MagiQueryChildStatus;
    initData.DxgkDdiQueryDeviceDescriptor           = MagiQueryDeviceDescriptor;
    initData.DxgkDdiSetPowerState                   = MagiSetPowerState;
    initData.DxgkDdiNotifyAcpiEvent                 = MagiNotifyAcpiEvent;
    initData.DxgkDdiResetDevice                     = MagiResetDevice;
    initData.DxgkDdiUnload                          = MagiUnload;
    initData.DxgkDdiQueryInterface                  = MagiQueryInterface;
    initData.DxgkDdiControlEtwLogging               = MagiControlEtwLogging;
    initData.DxgkDdiQueryAdapterInfo                = MagiQueryAdapterInfo;
    initData.DxgkDdiSetPalette                      = MagiSetPalette;
    initData.DxgkDdiSetPointerPosition              = MagiSetPointerPosition;
    initData.DxgkDdiSetPointerShape                 = MagiSetPointerShape;
    initData.DxgkDdiEscape                          = MagiEscape;
    initData.DxgkDdiCollectDbgInfo                  = MagiCollectDbgInfo;
    initData.DxgkDdiIsSupportedVidPn                = MagiIsSupportedVidPn;
    initData.DxgkDdiRecommendFunctionalVidPn        = MagiRecommendFunctionalVidPn;
    initData.DxgkDdiEnumVidPnCofuncModality         = MagiEnumVidPnCofuncModality;
    initData.DxgkDdiSetVidPnSourceVisibility        = MagiSetVidPnSourceVisibility;
    initData.DxgkDdiCommitVidPn                     = MagiCommitVidPn;
    initData.DxgkDdiUpdateActiveVidPnPresentPath    = MagiUpdateActiveVidPnPresentPath;
    initData.DxgkDdiRecommendMonitorModes           = MagiRecommendMonitorModes;
    initData.DxgkDdiPresentDisplayOnly              = MagiPresentDisplayOnly;
    initData.DxgkDdiStopDeviceAndReleasePostDisplayOwnership =
        MagiStopDeviceAndReleasePostDisplayOwnership;
    initData.DxgkDdiSystemDisplayEnable             = MagiSystemDisplayEnable;
    initData.DxgkDdiSystemDisplayWrite              = MagiSystemDisplayWrite;

    return DxgkInitializeDisplayOnlyDriver(DriverObject, RegistryPath, &initData);
}
