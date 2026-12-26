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

static BOOLEAN APIENTRY MagiSyncDisarmIrqsRoutine(_In_opt_ PVOID Context)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Context;
    if (!ctx) {
        return FALSE;
    }
    WriteBooleanRelease(&ctx->IrqsArmed, FALSE);
    KeMemoryBarrier();
    return TRUE;
}

static BOOLEAN APIENTRY MagiSyncMaskIrqsRoutine(_In_opt_ PVOID Context)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Context;
    volatile UCHAR *  maliBase;
    SIZE_T            maliBytes;

    if (!ctx) {
        return FALSE;
    }
    WriteBooleanRelease(&ctx->IrqsArmed, FALSE);
    maliBase  = (volatile UCHAR *)ReadPointerAcquire((PVOID volatile *)&ctx->MaliMmioVa);
    maliBytes = ctx->MaliMmioBytes;
    if (maliBase && maliBytes >= 0x2050u && (ctx->PmuDomainPowered || ctx->GpuPowered)) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(maliBase + MALI_REG_GPU_IRQ_MASK), 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(maliBase + MALI_REG_GPU_IRQ_CLEAR), 0xFFFFFFFFu);
        WRITE_REGISTER_ULONG((volatile ULONG *)(maliBase + MALI_REG_JOB_IRQ_MASK), 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(maliBase + MALI_REG_JOB_IRQ_CLEAR), 0xFFFFFFFFu);
        WRITE_REGISTER_ULONG((volatile ULONG *)(maliBase + MALI_REG_MMU_IRQ_MASK), 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(maliBase + MALI_REG_MMU_IRQ_CLEAR), 0xFFFFFFFFu);
        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(maliBase + MALI_REG_MMU_IRQ_MASK));
        MagiArm64DsbSy();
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
        if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            KIRQL oldIrql;
            KeAcquireSpinLock(&Ctx->IrqFallbackLock, &oldIrql);
            (VOID)Routine(Arg);
            KeReleaseSpinLock(&Ctx->IrqFallbackLock, oldIrql);
        } else {
            (VOID)Routine(Arg);
        }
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
        /* Fallback when dxgkrnl has no interrupt attached (e.g. display-only KMDOD): serialize via IrqFallbackLock. */
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ctx->IrqFallbackLock, &oldIrql);
        (VOID)Routine(Arg);
        KeReleaseSpinLock(&Ctx->IrqFallbackLock, oldIrql);
    }
}

static VOID MagiQuiesceAndMaskAllIrqsNoFlush(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG count;
    ULONG msg;
    KIRQL oldIrql;
    if (!Ctx) {
        return;
    }
    Ctx->Started = FALSE;
    /* Disarm preemption timers under PreemptTimerLock so no DPC or callback can re-arm them. */
    KeAcquireSpinLock(&Ctx->PreemptTimerLock, &oldIrql);
    Ctx->TimersArmed    = FALSE;
    WriteBooleanRelease(&Ctx->SwVSyncEnabled, FALSE);
    (VOID)KeCancelTimer(&Ctx->SwVSyncTimer);
    for (msg = 0u; msg < MAGI_NUM_GPU_NODES; msg++) {
        (VOID)KeCancelTimer(&Ctx->PreemptTimer[msg]);
    }
    KeReleaseSpinLock(&Ctx->PreemptTimerLock, oldIrql);

    /* M2: Step 1 - Disarm IrqsArmed on msg 0 and drain MSI vectors 1..count-1 BEFORE masking hardware IRQ registers
     * so no concurrent MagiMmuSyncReunmaskRoutine on msg 1 can observe IrqsArmed==TRUE and re-enable MMU_IRQ_MASK. */
    MagiSyncIrqMsg(Ctx, 0u, MagiSyncDisarmIrqsRoutine, Ctx);
    if (Ctx->IsMessageSignaled && Ctx->Dxgk.DxgkCbSynchronizeExecution &&
        Ctx->Dxgk.DeviceHandle && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        count = (Ctx->InterruptCount > 64u) ? 64u : ((Ctx->InterruptCount > 0u) ? Ctx->InterruptCount : 1u);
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

    /* Step 2 - Mask and clear all hardware IRQ registers (VOP2 exclusively on MagiJmIrqMessage),
     * then drain any in-flight ISRs on MSI vectors 1..count-1. */
    MagiVopQuiesceAtDirql(Ctx);
    MagiSyncIrqMsg(Ctx, 0u, MagiSyncMaskIrqsRoutine, Ctx);
    if (Ctx->IsMessageSignaled && Ctx->Dxgk.DxgkCbSynchronizeExecution &&
        Ctx->Dxgk.DeviceHandle && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        count = (Ctx->InterruptCount > 64u) ? 64u : ((Ctx->InterruptCount > 0u) ? Ctx->InterruptCount : 1u);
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
    InterlockedExchange(&Ctx->PendingMmuUnlockMask, 0);
    InterlockedExchange(&Ctx->PendingDeferredAsBind, 0);
    InterlockedExchange(&Ctx->PendingDpc, 0);
}

VOID MagiTeardownAdapterHardware(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    if (!Ctx) {
        return;
    }

    /* Step 1 (under JmLock): stop all JM slots without GPU reset, quiesce VOP2 at DIRQL, mask IRQs, disarm timers. */
    ExAcquireFastMutex(&Ctx->JmLock);
    ExAcquireFastMutex(&Ctx->DisplayLock);
    Ctx->SourceVisible  = FALSE;
    Ctx->VidPnCommitted = FALSE;
    ExReleaseFastMutex(&Ctx->DisplayLock);
    MagiVopQuiesceAtDirql(Ctx);
    MagiJmStopAllSlotsNoReset(Ctx);
    MagiQuiesceAndMaskAllIrqsNoFlush(Ctx);
    ExReleaseFastMutex(&Ctx->JmLock);

    /* Step 2 (PASSIVE_LEVEL): drain any already-running DPCs while MMIO is still mapped, then re-cancel timers. */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        KeFlushQueuedDpcs();
    }
    MagiJmCancelPreemptTimers(Ctx);
    MagiVopCancelSwVSyncTimer(Ctx);

    /* Step 3 (under JmLock): serialize MMU cleanup and MMIO unmap against MagiProcessNotifyCallback. */
    ExAcquireFastMutex(&Ctx->JmLock);
    MagiMmuCleanup(Ctx);
    {
        KIRQL oldIrql;
        ULONG s;
        KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
        for (s = 1u; s < MAGI_MAX_AS_SLOTS; s++) {
            if (Ctx->AsSlotOwner[s] == NULL &&
                InterlockedCompareExchange(&Ctx->AsActiveCount[s], 0, 0) == 0) {
                Ctx->UsedAsMask      &= ~(1u << s);
                Ctx->AsSlotRootPa[s]  = 0ULL;
            }
        }
        KeReleaseSpinLock(&Ctx->AsLock, oldIrql);
    }
    MagiUnmapPostDisplay(Ctx);
    MagiUnmapMaliMmio(Ctx);
    Ctx->PmuDomainPowered  = FALSE;
    Ctx->IsMessageSignaled = FALSE;
    Ctx->InterruptCount    = 0u;
    RtlZeroMemory(&Ctx->Dxgk, sizeof(Ctx->Dxgk));
    ExReleaseFastMutex(&Ctx->JmLock);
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
    KeInitializeSpinLock(&ctx->AsLock);
    KeInitializeSpinLock(&ctx->PreemptTimerLock);
    KeInitializeSpinLock(&ctx->IrqFallbackLock);
    InitializeListHead(&ctx->ProcessList);
    ExInitializeFastMutex(&ctx->MmuLock);
    ExInitializeFastMutex(&ctx->JmLock);
    ExInitializeFastMutex(&ctx->DisplayLock);
    ExInitializeFastMutex(&ctx->ScmiLock);
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        KeInitializeEvent(&ctx->JmFenceEvent[s], SynchronizationEvent, FALSE);
    }
    MagiJmInitPreemptTimers(ctx);
    MagiVopInitSwVSyncTimer(ctx);
    if (!NT_SUCCESS(MagiJmAllocPendingRings(ctx))) {
        ExFreePoolWithTag(ctx, MAGI_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ExAcquireFastMutex(&g_MagiRegistryLock);
    if (!magi_adapter_registry_acquire(
            &g_MagiAdapterRegistry,
            (uintptr_t)PhysicalDeviceObject,
            ctx,
            FALSE,
            &slot)) {
        ExReleaseFastMutex(&g_MagiRegistryLock);
        MagiJmFreePendingRings(ctx);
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
    ctx->IsMessageSignaled = FALSE;
    ctx->InterruptCount    = 0u;

    /* Map ACPI/PnP translated resources (Mali MMIO, VOP2, PMU) before touching registers. */
    RtlZeroMemory(&devInfo, sizeof(devInfo));
    status = ctx->Dxgk.DxgkCbGetDeviceInformation(ctx->Dxgk.DeviceHandle, &devInfo);
    if (NT_SUCCESS(status)) {
        (VOID)MagiMapResourcesAndPmu(ctx, devInfo.TranslatedResourceList);
    }

    /* Query real ACPI _HID/_CID from PDO for ADR-0021 fail-closed board admission. */
    {
        char    pdoHid[32];
        char    pdoCid[32];
        BOOLEAN pmuOk = TRUE;
        MagiQueryPdoAcpiIds(ctx->Pdo, pdoHid, sizeof(pdoHid), pdoCid, sizeof(pdoCid));
        ctx->BoardEnv = magi_board_admit(pdoHid, pdoCid, 0u);
        if (ctx->BoardEnv.pmu_allowed) {
            pmuOk = MagiPowerOnRk3562PmuGpuDomain(ctx);
        }

        /* Positive-control read-only Mali-G52 identity sweep only if pd_gpu power-on succeeded
         * (prevents AXI SError on power-gated Mali MMIO), then re-verify board envelope. */
        if (pmuOk) {
            (VOID)MagiProbeMaliMmioReadOnly(ctx, NULL);
            if (!ctx->BoardEnv.pmu_allowed && ctx->MaliProbed) {
                ctx->PmuDomainPowered = TRUE;
            }
        }
        ctx->BoardEnv = magi_board_admit(
            pdoHid,
            pdoCid,
            (pmuOk && ctx->MaliMmioVa != NULL) ? ctx->GpuId.raw : 0u);
        ctx->Caps.board_id = (uint32_t)ctx->BoardEnv.board_id;
    }

    /* Acquire UEFI GOP post-display ownership from Windows Boot Manager / EDK II. */
    status = MagiAcquireAndMapPostDisplay(ctx);
    if (!NT_SUCCESS(status)) {
        MagiKmdRamoopsLog(ctx, "MAGIKMD: AcquirePostDisplay failed\n");
        MagiUnmapMaliMmio(ctx);
        ctx->PmuDomainPowered  = FALSE;
        ctx->IsMessageSignaled = FALSE;
        ctx->InterruptCount    = 0u;
        RtlZeroMemory(&ctx->Dxgk, sizeof(ctx->Dxgk));
        return status;
    }

    /* Discover live VOP2 scanout register only when board provider admits VOP flips. */
    if (ctx->BoardEnv.vop_flip_allowed) {
        MagiVopProbeLiveWindow(ctx);
    }

    /* Arm ISR handling BEFORE unmasking Mali GPU/MMU/JOB IRQs so level-triggered GSIVs cannot storm. */
    KeMemoryBarrier();
    WriteBooleanRelease(&ctx->IrqsArmed, TRUE);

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
        if (!ctx->MmuReady && NT_SUCCESS(MagiMmuInit(ctx))) {
            MagiJmInit(ctx);
        }
        ctx->Caps.flags |= MAGI_CAP_FLAG_FULL_WDDM;
        ctx->Caps.flags &= ~MAGI_CAP_FLAG_DISPLAY_ONLY;
        if (ctx->MaliProbed && ctx->GpuPowered && ctx->MmuReady) {
            ctx->Caps.flags |= MAGI_CAP_FLAG_JM_SUBMIT;
        }
    }

    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&ctx->PreemptTimerLock, &oldIrql);
        ctx->TimersArmed = TRUE;
        KeReleaseSpinLock(&ctx->PreemptTimerLock, oldIrql);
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

    MagiTeardownAdapterHardware(ctx);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MagiRemoveDevice(
    _In_ PVOID MiniportDeviceContext)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)MiniportDeviceContext;
    if (!ctx) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Detach from global registry FIRST so MagiProcessNotifyCallback can never touch ctx during teardown. */
    ExAcquireFastMutex(&g_MagiRegistryLock);
    (VOID)magi_adapter_registry_release(&g_MagiAdapterRegistry, (uintptr_t)ctx->Pdo);
    ExReleaseFastMutex(&g_MagiRegistryLock);

    MagiTeardownAdapterHardware(ctx);
    MagiJmFreePendingRings(ctx);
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

    if (!ctx || !ReadBooleanAcquire(&ctx->IrqsArmed)) {
        return FALSE;
    }

    /* Keep all DxgkCbNotifyInterrupt emitters (JM + VOP VSync) on MagiJmIrqMessage(ctx) == caps->InterruptMessageNumber. */
    if (ctx->IsMessageSignaled && ctx->InterruptCount >= 3u) {
        switch (MessageNumber) {
            case 0u: handled = MagiGpuHandleIrq(ctx); break;
            case 1u: handled = MagiMmuHandleIrq(ctx); break;
            case 2u:
                if (MagiJmHandleIrq(ctx))  handled = TRUE;
                if (MagiVopHandleIrq(ctx)) handled = TRUE;
                break;
            default: handled = FALSE;                 break;
        }
    } else if (ctx->IsMessageSignaled && ctx->InterruptCount == 2u) {
        /* 2-vector MSI matches MagiJmIrqMessage()==0 and MagiMmuIrqMessage()==1. */
        switch (MessageNumber) {
            case 0u:
                if (MagiGpuHandleIrq(ctx)) handled = TRUE;
                if (MagiJmHandleIrq(ctx))  handled = TRUE;
                if (MagiVopHandleIrq(ctx)) handled = TRUE;
                break;
            case 1u:
                handled = MagiMmuHandleIrq(ctx);
                break;
            default:
                handled = FALSE;
                break;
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
    if (ctx->Started) {
        MagiMmuProcessPendingFaultsDpc(ctx);
        if (ctx->FullWddmActive) {
            MagiWddmProcessDeferredJobsDpc(ctx);
        }
    }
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
    if (ctx) {
        MagiJmResetForDeviceReset(ctx);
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

#ifdef MAGI_WDDM_LAB_FLAVOUR
    tagLen = sizeof(MAGI_FLAVOUR_MARKER) - 1u;
#else
    tagLen = sizeof(MAGI_FLAVOUR_MARKER);
#endif
    copyLen = (pCollectDbgInfo->BufferSize < tagLen) ? pCollectDbgInfo->BufferSize : tagLen;
    RtlCopyMemory(pCollectDbgInfo->pBuffer, g_MagiFlavourMarker, copyLen);
#ifdef MAGI_WDDM_LAB_FLAVOUR
    if (pCollectDbgInfo->BufferSize > copyLen) {
        SIZE_T rem     = pCollectDbgInfo->BufferSize - copyLen;
        SIZE_T labLen  = sizeof(MAGI_LAB_ESC_MARKER);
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
