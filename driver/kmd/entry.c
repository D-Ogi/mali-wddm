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
static FAST_MUTEX       g_MagiRegistryLock;
BOOLEAN                 g_MagiProcessNotifyOn = FALSE;

/*
 * Scan all REG_MULTI_SZ ACPI hardware/compatible ID entries and pick the canonical
 * 8-char ACPI ID (e.g. "MALI0052", "RKCP3562"), skipping ACPI.sys synthetic entry 0
 * ("ACPI\VEN_MALI&DEV_0052") and wildcard entries ("*MALI0052").
 */
static BOOLEAN MagiExtractAcpiIdToken(_In_opt_ PCWSTR MultiSz, _Out_writes_(OutCap) char * OutBuf, _In_ SIZE_T OutCap)
{
    PCWSTR p = MultiSz;
    if (!OutBuf || OutCap == 0u) {
        return FALSE;
    }
    OutBuf[0] = '\0';
    if (!p) {
        return FALSE;
    }
    while (*p != L'\0') {
        PCWSTR cur = p;
        PCWSTR slash = NULL;
        PCWSTR tok;
        BOOLEAN hasAmp = FALSE;
        SIZE_T n = 0u;
        while (*cur != L'\0') {
            if (*cur == L'\\') {
                slash = cur;
            }
            cur++;
        }
        tok = slash ? (slash + 1) : p;
        if (tok[0] != L'\0' && tok[0] != L'*') {
            PCWSTR scan = tok;
            while (*scan != L'\0') {
                if (*scan == L'&') {
                    hasAmp = TRUE;
                    break;
                }
                scan++;
            }
            if (!hasAmp) {
                while (tok[n] != L'\0' && n + 1u < OutCap) {
                    WCHAR ch = tok[n];
                    OutBuf[n] = (ch >= 0x20 && ch <= 0x7E) ? (char)ch : '?';
                    n++;
                }
                OutBuf[n] = '\0';
                if (n > 0u) {
                    return TRUE;
                }
            }
        }
        p = cur + 1;
    }
    return FALSE;
}

static VOID MagiQueryPdoAcpiIds(
    _In_ PDEVICE_OBJECT Pdo,
    _Out_writes_(HidCap) char * HidOut,
    _In_ SIZE_T HidCap,
    _Out_writes_(CidCap) char * CidOut,
    _In_ SIZE_T CidCap)
{
    WCHAR buf[256];
    ULONG retLen = 0u;
    NTSTATUS st;

    HidOut[0] = '\0';
    CidOut[0] = '\0';
    if (!Pdo) {
        return;
    }

    RtlZeroMemory(buf, sizeof(buf));
    st = IoGetDeviceProperty(Pdo, DevicePropertyHardwareID, sizeof(buf) - (2u * sizeof(WCHAR)), buf, &retLen);
    if (NT_SUCCESS(st) && retLen >= sizeof(WCHAR)) {
        (VOID)MagiExtractAcpiIdToken(buf, HidOut, HidCap);
    }

    RtlZeroMemory(buf, sizeof(buf));
    st = IoGetDeviceProperty(Pdo, DevicePropertyCompatibleIDs, sizeof(buf) - (2u * sizeof(WCHAR)), buf, &retLen);
    if (NT_SUCCESS(st) && retLen >= sizeof(WCHAR)) {
        (VOID)MagiExtractAcpiIdToken(buf, CidOut, CidCap);
    }
}

static VOID MagiProcessNotifyCallback(
    _In_ HANDLE ParentId,
    _In_ HANDLE ProcessId,
    _In_ BOOLEAN Create)
{
    ULONG i;
    UNREFERENCED_PARAMETER(ParentId);
    if (Create) {
        return;
    }
    ExAcquireFastMutex(&g_MagiRegistryLock);
    for (i = 0u; i < MAGI_MAX_ADAPTER_SLOTS; i++) {
        if (g_MagiAdapterRegistry.slots[i].active && g_MagiAdapterRegistry.slots[i].adapter_ctx) {
            MagiMmuCleanupProcessBos((PMAGI_ADAPTER_CTX)g_MagiAdapterRegistry.slots[i].adapter_ctx, ProcessId);
        }
    }
    ExReleaseFastMutex(&g_MagiRegistryLock);
}

static BOOLEAN APIENTRY MagiSyncMaskIrqsRoutine(_In_opt_ PVOID Context)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Context;
    if (!ctx) {
        return FALSE;
    }
    ctx->IrqsArmed = FALSE;
    if (ctx->MaliMmioVa && ctx->MaliMmioBytes >= 0x2050u) {
        WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)ctx->MaliMmioVa + MALI_REG_GPU_IRQ_MASK), 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)ctx->MaliMmioVa + MALI_REG_GPU_IRQ_CLEAR), 0xFFFFFFFFu);
        WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)ctx->MaliMmioVa + MALI_REG_JOB_IRQ_MASK), 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)ctx->MaliMmioVa + MALI_REG_JOB_IRQ_CLEAR), 0xFFFFFFFFu);
        WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)ctx->MaliMmioVa + MALI_REG_MMU_IRQ_MASK), 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)ctx->MaliMmioVa + MALI_REG_MMU_IRQ_CLEAR), 0xFFFFFFFFu);
    }
    if (ctx->BoardEnv.vop_flip_allowed && ctx->VopMmioVa && ctx->VopMmioBytes >= 0x100u) {
        WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)ctx->VopMmioVa + RK3562_VOP2_VP0_INTR_EN), 0xFFFF0000u);
        WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)ctx->VopMmioVa + RK3562_VOP2_VP0_INTR_CLEAR), 0xFFFFFFFFu);
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiSyncBarrierRoutine(_In_opt_ PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    return TRUE;
}

ULONG MagiJmIrqMessage(_In_ PMAGI_ADAPTER_CTX Ctx)
{
    /* Line-based ACPI GSIV interrupts require MessageNumber=0 per WDK; only MSI uses message index 2. */
    return (Ctx && Ctx->IsMessageSignaled && Ctx->InterruptCount >= 3u) ? 2u : 0u;
}

ULONG MagiMmuIrqMessage(_In_ PMAGI_ADAPTER_CTX Ctx)
{
    /* Line-based ACPI GSIV interrupts require MessageNumber=0 per WDK; only MSI uses message index 1. */
    return (Ctx && Ctx->IsMessageSignaled && Ctx->InterruptCount >= 2u) ? 1u : 0u;
}

/* Execute Routine ONCE synchronized with the target interrupt message (never silently drops Routine). */
VOID MagiSyncIrqMsg(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG MessageNumber,
    _In_ PKSYNCHRONIZE_ROUTINE Routine,
    _In_opt_ PVOID Arg)
{
    BOOLEAN  syncRes = FALSE;
    ULONG    msg;
    NTSTATUS st;
    if (!Ctx || !Routine) {
        return;
    }
    if (!Ctx->Dxgk.DxgkCbSynchronizeExecution || !Ctx->Dxgk.DeviceHandle || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        (VOID)Routine(Arg);
        return;
    }
    msg = (Ctx->IsMessageSignaled && Ctx->InterruptCount > 0u && MessageNumber < Ctx->InterruptCount) ? MessageNumber : 0u;
    st = Ctx->Dxgk.DxgkCbSynchronizeExecution(
        Ctx->Dxgk.DeviceHandle,
        Routine,
        Arg,
        msg,
        &syncRes);
    if (!NT_SUCCESS(st) && msg != 0u) {
        st = Ctx->Dxgk.DxgkCbSynchronizeExecution(
            Ctx->Dxgk.DeviceHandle,
            Routine,
            Arg,
            0u,
            &syncRes);
    }
    if (!NT_SUCCESS(st)) {
        /* Fallback when dxgkrnl has no interrupt attached (e.g. display-only KMDOD). */
        (VOID)Routine(Arg);
    }
}

VOID MagiQuiesceAndMaskAllIrqs(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG count;
    ULONG msg;
    if (!Ctx) {
        return;
    }
    Ctx->Started = FALSE;
    /* Mask hardware IRQs ONCE under message 0, then drain any additional MSI messages via no-op barriers. */
    MagiSyncIrqMsg(Ctx, 0u, MagiSyncMaskIrqsRoutine, Ctx);
    if (Ctx->IsMessageSignaled && Ctx->Dxgk.DxgkCbSynchronizeExecution &&
        Ctx->Dxgk.DeviceHandle && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        count = (Ctx->InterruptCount > 1u && Ctx->InterruptCount <= 4u) ? Ctx->InterruptCount : 1u;
        for (msg = 1u; msg < count; msg++) {
            BOOLEAN syncRes = FALSE;
            (VOID)Ctx->Dxgk.DxgkCbSynchronizeExecution(
                Ctx->Dxgk.DeviceHandle,
                MagiSyncBarrierRoutine,
                NULL,
                msg,
                &syncRes);
        }
    }
    /* Drain any already-queued/running MagiDpcRoutine before callers unmap MMIO. */
    InterlockedExchange(&Ctx->PendingMmuUnlockMask, 0);
    InterlockedExchange(&Ctx->PendingDpc, 0);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        KeFlushQueuedDpcs();
    }
}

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
    ULONG s;
    ctx->Pdo            = PhysicalDeviceObject;
    ctx->FullWddmActive = g_MagiEnableFullWddm;
    ctx->NextUserGpuVa  = 0x00200000ULL;
    KeInitializeSpinLock(&ctx->AsLock);
    InitializeListHead(&ctx->ProcessList);
    ExInitializeFastMutex(&ctx->MmuLock);
    ExInitializeFastMutex(&ctx->JmLock);
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        KeInitializeEvent(&ctx->JmFenceEvent[s], SynchronizationEvent, FALSE);
    }

    ExAcquireFastMutex(&g_MagiRegistryLock);
    if (!magi_adapter_registry_acquire(
            &g_MagiAdapterRegistry,
            (uintptr_t)PhysicalDeviceObject,
            ctx,
            FALSE,
            &slot)) {
        ExReleaseFastMutex(&g_MagiRegistryLock);
        ExFreePoolWithTag(ctx, MAGI_POOL_TAG);
        return STATUS_DEVICE_BUSY;
    }
    ExReleaseFastMutex(&g_MagiRegistryLock);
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

    RtlZeroMemory(&ctx->Dxgk, sizeof(ctx->Dxgk));
    {
        SIZE_T copySz = (DxgkInterface->Size > 0u && DxgkInterface->Size < sizeof(ctx->Dxgk))
                            ? (SIZE_T)DxgkInterface->Size
                            : sizeof(ctx->Dxgk);
        RtlCopyMemory(&ctx->Dxgk, DxgkInterface, copySz);
    }
    ctx->AdapterLuid = DxgkStartInfo->AdapterLuid;

    /* Populate baseline capability contract before hardware probing. */
    MagiPopulateBaseCaps(ctx);

    /* Map ACPI/PnP translated resources (Mali MMIO, VOP2, PMU) before touching registers. */
    RtlZeroMemory(&devInfo, sizeof(devInfo));
    status = ctx->Dxgk.DxgkCbGetDeviceInformation(ctx->Dxgk.DeviceHandle, &devInfo);
    if (NT_SUCCESS(status)) {
        (VOID)MagiMapResourcesAndPmu(ctx, devInfo.TranslatedResourceList);
    }

    /* Query real ACPI _HID/_CID from PDO for ADR-0021 fail-closed board admission. */
    {
        char pdoHid[32];
        char pdoCid[32];
        MagiQueryPdoAcpiIds(ctx->Pdo, pdoHid, sizeof(pdoHid), pdoCid, sizeof(pdoCid));
        ctx->BoardEnv = magi_board_admit(pdoHid, pdoCid, 0u);
        if (ctx->BoardEnv.pmu_allowed) {
            (VOID)MagiPowerOnRk3562PmuGpuDomain(ctx);
        }

        /* Positive-control read-only Mali-G52 identity sweep, then re-verify board envelope.
         * Pass live GPU_ID whenever Mali MMIO is mapped so unsupported silicon is rejected by ADR-0021. */
        (VOID)MagiProbeMaliMmioReadOnly(ctx, NULL);
        ctx->BoardEnv = magi_board_admit(
            pdoHid,
            pdoCid,
            (ctx->MaliMmioVa != NULL) ? ctx->GpuId.raw : 0u);
        ctx->Caps.board_id = (uint32_t)ctx->BoardEnv.board_id;
    }

    /* Acquire UEFI GOP post-display ownership from Windows Boot Manager / EDK II. */
    status = MagiAcquireAndMapPostDisplay(ctx);
    if (!NT_SUCCESS(status)) {
        MagiKmdRamoopsLog(ctx, "MAGIKMD: AcquirePostDisplay failed\n");
        MagiUnmapMaliMmio(ctx);
        return status;
    }

    /* Discover live VOP2 scanout register only when board provider admits VOP flips. */
    if (ctx->BoardEnv.vop_flip_allowed) {
        MagiVopProbeLiveWindow(ctx);
    }

    /* Arm ISR handling BEFORE unmasking Mali GPU/MMU/JOB IRQs so level-triggered GSIVs cannot storm. */
    ctx->IrqsArmed = TRUE;
    KeMemoryBarrier();

    /* Power up Mali-G52 cores (only if PMU admitted), then init LPAE MMU and 3-engine JM
     * even in KMDOD mode (EnableFullWddm == 0) so GPU selftest and BO/JM escapes work. */
    if (ctx->MaliProbed && ctx->BoardEnv.pmu_allowed) {
        (VOID)MagiPowerUpMaliCores(ctx);
    }
    if (ctx->MaliProbed && ctx->GpuPowered) {
        if (NT_SUCCESS(MagiMmuInit(ctx))) {
            MagiJmInit(ctx);
            ctx->Caps.flags |= MAGI_CAP_FLAG_JM_SUBMIT;
        }
    }
    if (ctx->FullWddmActive) {
        if (!ctx->MmuReady) {
            (VOID)MagiMmuInit(ctx);
            MagiJmInit(ctx);
        }
        ctx->Caps.flags |= MAGI_CAP_FLAG_FULL_WDDM | MAGI_CAP_FLAG_JM_SUBMIT;
        ctx->Caps.flags &= ~MAGI_CAP_FLAG_DISPLAY_ONLY;
    }

    ctx->Started = TRUE;
    *NumberOfVideoPresentSources = 1u;
    *NumberOfChildren            = 1u;
    MagiKmdRamoopsLog(ctx, "MAGIKMD: StartDevice OK\n");
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiStopDevice(
    _In_ PVOID MiniportDeviceContext)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    if (!ctx) {
        return STATUS_INVALID_PARAMETER;
    }

    ctx->SourceVisible  = FALSE;
    ctx->VidPnCommitted = FALSE;
    MagiVopSetVSyncEnable(ctx, FALSE);
    MagiQuiesceAndMaskAllIrqs(ctx);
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

    MagiQuiesceAndMaskAllIrqs(ctx);
    MagiMmuCleanup(ctx);
    MagiUnmapPostDisplay(ctx);
    MagiUnmapMaliMmio(ctx);
    ExAcquireFastMutex(&g_MagiRegistryLock);
    (VOID)magi_adapter_registry_release(&g_MagiAdapterRegistry, (uintptr_t)ctx->Pdo);
    ExReleaseFastMutex(&g_MagiRegistryLock);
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

    if (!ctx || !ctx->IrqsArmed) {
        return FALSE;
    }

    /* Only MSI multi-message adapters dispatch exclusively by MessageNumber; line-based ACPI GSIV
     * interrupts deliver MessageNumber == 0 and must service all 4 hardware IRQ sources. */
    if (ctx->IsMessageSignaled && ctx->InterruptCount >= 4u) {
        switch (MessageNumber) {
            case 0u: handled = MagiGpuHandleIrq(ctx); break;
            case 1u: handled = MagiMmuHandleIrq(ctx); break;
            case 2u: handled = MagiJmHandleIrq(ctx);  break;
            case 3u: handled = MagiVopHandleIrq(ctx); break;
            default: handled = FALSE;                 break;
        }
    } else if (ctx->IsMessageSignaled && ctx->InterruptCount == 3u) {
        switch (MessageNumber) {
            case 0u: handled = MagiGpuHandleIrq(ctx); break;
            case 1u: handled = MagiMmuHandleIrq(ctx); break;
            case 2u: handled = MagiJmHandleIrq(ctx);  break;
            default: handled = FALSE;                 break;
        }
    } else if (MessageNumber == 0u) {
        if (MagiGpuHandleIrq(ctx)) handled = TRUE;
        if (MagiMmuHandleIrq(ctx)) handled = TRUE;
        if (MagiJmHandleIrq(ctx))  handled = TRUE;
        if (MagiVopHandleIrq(ctx)) handled = TRUE;
    }

    if (InterlockedExchange(&ctx->PendingDpc, 0) != 0 && ctx->Dxgk.DxgkCbQueueDpc) {
        ctx->Dxgk.DxgkCbQueueDpc(ctx->Dxgk.DeviceHandle);
    }
    return handled;
}

VOID APIENTRY MagiDpcRoutine(
    _In_ PVOID MiniportDeviceContext)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    ULONG s;
    if (!ctx) {
        return;
    }
    MagiMmuProcessPendingFaultsDpc(ctx);
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        KeSetEvent(&ctx->JmFenceEvent[s], IO_NO_INCREMENT, FALSE);
    }
    if (ctx->Dxgk.DxgkCbNotifyDpc) {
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
    if (ctx && ctx->MaliProbed && ctx->BoardEnv.pmu_allowed) {
        if (MagiPowerUpMaliCores(ctx)) {
            MagiMmuRestoreAllAs(ctx);
            MagiJmInit(ctx);
        }
    }
}

VOID APIENTRY MagiUnload(VOID)
{
    if (g_MagiProcessNotifyOn) {
        (VOID)PsSetCreateProcessNotifyRoutine(MagiProcessNotifyCallback, TRUE);
        g_MagiProcessNotifyOn = FALSE;
    }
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
    /* Display-only baseline version per WDDM KMDOD contract (Nagi entry.c:25). */
    initData.Version = DXGKDDI_INTERFACE_VERSION_WIN8;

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
    initData.DxgkDdiQueryVidPnHWCapability          = MagiQueryVidPnHWCapability;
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
    NTSTATUS status;
    if (!DriverObject || !RegistryPath) {
        return STATUS_INVALID_PARAMETER;
    }

    MagiKmdRamoopsInit();
    ExInitializeFastMutex(&g_MagiRegistryLock);
    magi_adapter_registry_init(&g_MagiAdapterRegistry);
    if (NT_SUCCESS(PsSetCreateProcessNotifyRoutine(MagiProcessNotifyCallback, FALSE))) {
        g_MagiProcessNotifyOn = TRUE;
    }

    g_MagiEnableFullWddm = MagiReadFullWddmGate(RegistryPath);
    if (g_MagiEnableFullWddm) {
        DRIVER_INITIALIZATION_DATA fullData;
        MagiBuildFullWddmTable(&fullData);
        status = DxgkInitialize(DriverObject, RegistryPath, &fullData);
    } else {
        status = InitializeDisplayOnly(DriverObject, RegistryPath);
    }

    if (!NT_SUCCESS(status)) {
        if (g_MagiProcessNotifyOn) {
            (VOID)PsSetCreateProcessNotifyRoutine(MagiProcessNotifyCallback, TRUE);
            g_MagiProcessNotifyOn = FALSE;
        }
    }
    return status;
}
