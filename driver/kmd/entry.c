/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Magi ARM64 Windows 11 WDDM Kernel-Mode Driver (magikmd.sys)
 *
 * Dual-mode gate modeled on Nagi (ADR 0008):
 *   EnableFullWddm = 0 : Safe Display-Only KMDOD fallback (DxgkInitializeDisplayOnlyDriver)
 *   EnableFullWddm >= 1: Full WDDM 2.0+ GPU Miniport (DxgkInitialize, 3-engine Mali JM + LPAE MMU + VOP2 flip)
 */

#include "magikmd.h"

const char              g_MagiFlavourMarker[] = MAGI_FLAVOUR_MARKER;
BOOLEAN                 g_MagiEnableFullWddm  = TRUE;
magi_adapter_registry_t g_MagiAdapterRegistry;

static BOOLEAN MagiReadFullWddmGate(_In_ PUNICODE_STRING RegistryPath)
{
    OBJECT_ATTRIBUTES               oa;
    HANDLE                          hKey = NULL;
    HANDLE                          hParam = NULL;
    UNICODE_STRING                  paramName;
    UNICODE_STRING                  valName;
    UCHAR                           buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG                           resLen = 0u;
    NTSTATUS                        status;
    BOOLEAN                         enable = FALSE;

    InitializeObjectAttributes(&oa, RegistryPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    status = ZwOpenKey(&hKey, KEY_READ, &oa);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }

    RtlInitUnicodeString(&paramName, L"Parameters");
    InitializeObjectAttributes(&oa, &paramName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, hKey, NULL);
    status = ZwOpenKey(&hParam, KEY_READ, &oa);
    if (NT_SUCCESS(status)) {
        RtlInitUnicodeString(&valName, L"EnableFullWddm");
        status = ZwQueryValueKey(hParam, &valName, KeyValuePartialInformation, buf, sizeof(buf), &resLen);
        if (NT_SUCCESS(status)) {
            PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
            if (info->Type == REG_DWORD && info->DataLength >= sizeof(ULONG)) {
                ULONG v = *(const ULONG *)info->Data;
                enable = (v != 0u) ? TRUE : FALSE;
            }
        }
        ZwClose(hParam);
    }

    ZwClose(hKey);
    return enable;
}

NTSTATUS APIENTRY MagiAddDevice(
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

    uint32_t slot = 0u;
    ctx->Pdo            = PhysicalDeviceObject;
    ctx->FullWddmActive = g_MagiEnableFullWddm;

    if (!magi_adapter_registry_acquire(
            &g_MagiAdapterRegistry,
            (uintptr_t)PhysicalDeviceObject,
            ctx,
            FALSE,
            &slot)) {
        ExFreePoolWithTag(ctx, MAGI_POOL_TAG);
        return STATUS_DEVICE_BUSY;
    }
    ctx->AdapterSlot = slot;

    *MiniportDeviceContext = ctx;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiStartDevice(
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

    /* Query ACPI/PnP translated resources (Mali MMIO, VOP2, PMU) if provided. */
    RtlZeroMemory(&devInfo, sizeof(devInfo));
    status = ctx->Dxgk.DxgkCbGetDeviceInformation(ctx->Dxgk.DeviceHandle, &devInfo);
    if (NT_SUCCESS(status)) {
        (VOID)MagiProbeMaliMmioReadOnly(ctx, devInfo.TranslatedResourceList);
    }

    /* Positive fail-closed board admission (Nagi ADR 0021) before any PMU/VOP2 writes. */
    ctx->BoardEnv = magi_board_admit(
        "MALI0052",
        "RK3562GPU",
        ctx->MaliProbed ? ctx->GpuId.raw : 0u);

    /* Acquire UEFI GOP post-display ownership from Windows Boot Manager / EDK II. */
    status = MagiAcquireAndMapPostDisplay(ctx);
    if (!NT_SUCCESS(status)) {
        MagiUnmapMaliMmio(ctx);
        return status;
    }

    /* Discover live VOP2 scanout register only when board provider admits VOP flips. */
    if (ctx->BoardEnv.vop_flip_allowed) {
        MagiVopProbeLiveWindow(ctx);
    }

    /* Power up Mali-G52 cores (only if PMU admitted), LPAE GPU MMU, and 3-engine JM. */
    if (ctx->MaliProbed && ctx->BoardEnv.pmu_allowed) {
        (VOID)MagiPowerUpMaliCores(ctx);
    }
    if (ctx->FullWddmActive) {
        (VOID)MagiMmuInit(ctx);
        MagiJmInit(ctx);
        ctx->Caps.flags |= MAGI_CAP_FLAG_FULL_WDDM | MAGI_CAP_FLAG_JM_SUBMIT;
        ctx->Caps.flags &= ~MAGI_CAP_FLAG_DISPLAY_ONLY;
    }

    ctx->Started = TRUE;
    *NumberOfVideoPresentSources = 1u;
    *NumberOfChildren            = 1u;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiStopDevice(
    _In_ PVOID MiniportDeviceContext)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    if (!ctx) {
        return STATUS_INVALID_PARAMETER;
    }

    ctx->Started        = FALSE;
    ctx->SourceVisible  = FALSE;
    ctx->VidPnCommitted = FALSE;
    MagiVopSetVSyncEnable(ctx, FALSE);
    MagiMmuCleanup(ctx);
    MagiUnmapPostDisplay(ctx);
    MagiUnmapMaliMmio(ctx);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiRemoveDevice(
    _In_ PVOID MiniportDeviceContext)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    if (!ctx) {
        return STATUS_INVALID_PARAMETER;
    }

    MagiMmuCleanup(ctx);
    MagiUnmapPostDisplay(ctx);
    MagiUnmapMaliMmio(ctx);
    (VOID)magi_adapter_registry_release(&g_MagiAdapterRegistry, (uintptr_t)ctx->Pdo);
    ExFreePoolWithTag(ctx, MAGI_POOL_TAG);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiDispatchIoRequest(
    _In_ PVOID MiniportDeviceContext,
    _In_ ULONG VidPnSourceId,
    _In_ PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(VidPnSourceId);
    UNREFERENCED_PARAMETER(VideoRequestPacket);
    return STATUS_NOT_IMPLEMENTED;
}

BOOLEAN APIENTRY MagiInterruptRoutine(
    _In_ PVOID MiniportDeviceContext,
    _In_ ULONG MessageNumber)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    BOOLEAN           handled = FALSE;

    UNREFERENCED_PARAMETER(MessageNumber);
    if (!ctx || !ctx->Started) {
        return FALSE;
    }

    if (MagiJmHandleIrq(ctx)) {
        handled = TRUE;
    }
    if (MagiMmuHandleIrq(ctx)) {
        handled = TRUE;
    }
    if (MagiVopHandleIrq(ctx)) {
        handled = TRUE;
    }

    if (ctx->PendingDpc && ctx->Dxgk.DxgkCbQueueDpc) {
        ctx->PendingDpc = FALSE;
        ctx->Dxgk.DxgkCbQueueDpc(ctx->Dxgk.DeviceHandle);
    }
    return handled;
}

VOID APIENTRY MagiDpcRoutine(
    _In_ PVOID MiniportDeviceContext)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    if (ctx && ctx->Dxgk.DxgkCbNotifyDpc) {
        ctx->Dxgk.DxgkCbNotifyDpc(ctx->Dxgk.DeviceHandle);
    }
}

NTSTATUS APIENTRY MagiSetPowerState(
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

NTSTATUS APIENTRY MagiNotifyAcpiEvent(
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

VOID APIENTRY MagiResetDevice(
    _In_ PVOID MiniportDeviceContext)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    if (ctx && ctx->MaliProbed) {
        (VOID)MagiPowerUpMaliCores(ctx);
    }
}

VOID APIENTRY MagiUnload(VOID)
{
}

NTSTATUS APIENTRY MagiQueryInterface(
    _In_ PVOID MiniportDeviceContext,
    _In_ PQUERY_INTERFACE QueryInterface)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(QueryInterface);
    return STATUS_NOT_SUPPORTED;
}

VOID APIENTRY MagiControlEtwLogging(
    _In_ BOOLEAN Enable,
    _In_ ULONG Flags,
    _In_ UCHAR Level)
{
    UNREFERENCED_PARAMETER(Enable);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(Level);
}

NTSTATUS APIENTRY MagiCollectDbgInfo(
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

static NTSTATUS InitializeDisplayOnly(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    KMDDOD_INITIALIZATION_DATA initData;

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

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    if (!DriverObject || !RegistryPath) {
        return STATUS_INVALID_PARAMETER;
    }

    magi_adapter_registry_init(&g_MagiAdapterRegistry);
    g_MagiEnableFullWddm = MagiReadFullWddmGate(RegistryPath);
    if (g_MagiEnableFullWddm) {
        DRIVER_INITIALIZATION_DATA fullData;
        MagiBuildFullWddmTable(&fullData);
        return DxgkInitialize(DriverObject, RegistryPath, &fullData);
    }

    return InitializeDisplayOnly(DriverObject, RegistryPath);
}
