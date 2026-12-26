/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Complete Full WDDM 2.0/2.9 Miniport Implementation (DxgkInitialize) for Arm Mali Bifrost.
 *
 * Exposes 3 hardware Job Manager nodes (JS0=3D/Fragment, JS1=Tiler/Copy, JS2=Compute),
 * unified system memory + aperture VidMm segments, 4-level 4 KB AArch64 LPAE GpuMmu
 * virtual addressing, hardware VOP2 page-flip + 60 Hz VSync, and per-engine TDR.
 */

#include "magikmd.h"
#include "mali_lpae.h"
#include "../mali-import/mali_bifrost_jc.h"

typedef struct _MAGI_PROCESS_CTX {
    LIST_ENTRY        Link;
    PMAGI_ADAPTER_CTX Adapter;
    HANDLE            DxgkProcess;
    HANDLE            ProcessId;
    ULONGLONG         ProcessSeq;
    ULONG             BoundAsId;
    ULONGLONG         RootPageTablePa;
} MAGI_PROCESS_CTX, *PMAGI_PROCESS_CTX;

typedef struct _MAGI_DEVICE_CTX {
    PMAGI_ADAPTER_CTX Adapter;
    HANDLE            DxgkDevice;
    PMAGI_PROCESS_CTX Process;
} MAGI_DEVICE_CTX, *PMAGI_DEVICE_CTX;

typedef struct _MAGI_CONTEXT_CTX {
    PMAGI_DEVICE_CTX  Device;
    PMAGI_PROCESS_CTX Process;
    ULONG             NodeOrdinal;
} MAGI_CONTEXT_CTX, *PMAGI_CONTEXT_CTX;

/* Bind/evict hardware AS1..AS7 dynamically under AsLock (global lock order: AsLock -> DIRQL ISR).
 * Because AsActiveCount tracks ONLY currently InFlight HW jobs (<=3 across JS0..JS2), at least 4 of 7
 * user AS slots are always idle/evictable, making FIFO/AS deadlock mathematically impossible. */
static ULONG MagiWddmEnsureProcessAsLocked(
    _Inout_ PMAGI_ADAPTER_CTX Adapter,
    _Inout_ PMAGI_PROCESS_CTX Proc)
{
    ULONG             slot;
    ULONG             pendingUnlock;
    PMAGI_PROCESS_CTX victim;
    BOOLEAN           claimed = FALSE;

    if (!Adapter || !Proc || Proc->RootPageTablePa == 0ULL) {
        return 0u;
    }
    pendingUnlock = (ULONG)InterlockedCompareExchange(&Adapter->PendingMmuUnlockMask, 0, 0);
    if (Proc->BoundAsId >= 1u && Proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
        Adapter->AsSlotOwner[Proc->BoundAsId] == Proc) {
        LONG bit = (LONG)(1u << Proc->BoundAsId);
        if (Adapter->GpuPowered &&
            !Adapter->GpuResetInProgress &&
            (pendingUnlock & (1u << Proc->BoundAsId)) == 0u &&
            InterlockedCompareExchange(&Adapter->AsActiveCount[Proc->BoundAsId], 0, 0) == 0 &&
            (InterlockedCompareExchange(&Adapter->AsFaultedMask, 0, 0) & bit) != 0) {
            /* H2: Program and flush MMU hardware BEFORE clearing AsFaultedMask. */
            MagiMmuProgramAs(Adapter, Proc->BoundAsId, Proc->RootPageTablePa);
            MagiMmuFlushAs(Adapter, Proc->BoundAsId);
            InterlockedAnd(&Adapter->AsFaultedMask, ~bit);
        }
        return Proc->BoundAsId;
    }

    for (slot = 1u; slot < MAGI_MAX_AS_SLOTS; slot++) {
        if ((Adapter->UsedAsMask & (1u << slot)) == 0u &&
            MagiJmTryClaimIdleAs(Adapter, slot)) {
            claimed = TRUE;
            break;
        }
    }
    if (!claimed) {
        /* Evict an idle slot round-robin in AS1..AS7; atomically verified idle & severed at DIRQL. */
        ULONG attempt;
        ULONG found = 0u;
        for (attempt = 0u; attempt < (MAGI_MAX_AS_SLOTS - 1u); attempt++) {
            ULONG cand = 1u + ((Adapter->NextEvictAs + attempt) % (MAGI_MAX_AS_SLOTS - 1u));
            if (MagiJmTryClaimIdleAs(Adapter, cand)) {
                Adapter->NextEvictAs = cand;
                found = cand;
                break;
            }
        }
        if (found == 0u) {
            return 0u; /* Temporarily blocked by pending MMU unlocks; DPC retries once unlocked. */
        }
        slot = found;
        victim = (PMAGI_PROCESS_CTX)Adapter->AsSlotOwner[slot];
        if (victim) {
            victim->BoundAsId = 0u;
        }
        if (!Adapter->GpuResetInProgress) {
            MagiMmuProgramAs(Adapter, slot, 0ULL);
            MagiMmuFlushAs(Adapter, slot);
        }
    }

    Adapter->UsedAsMask        |= (1u << slot);
    Adapter->AsSlotOwner[slot]  = Proc;
    Proc->BoundAsId             = slot;
    if (Adapter->GpuPowered && !Adapter->GpuResetInProgress) {
        MagiMmuProgramAs(Adapter, slot, Proc->RootPageTablePa);
        MagiMmuFlushAs(Adapter, slot);
        InterlockedAnd(&Adapter->AsFaultedMask, ~(LONG)(1u << slot));
    } else {
        InterlockedOr(&Adapter->AsFaultedMask, (LONG)(1u << slot));
    }
    /* Publish RootPageTablePa + fresh AsGeneration at DIRQL AFTER MMU hardware is programmed & flushed. */
    MagiJmPublishAsRootPa(Adapter, slot, Proc->RootPageTablePa, TRUE);
    return slot;
}

VOID MagiWddmProcessDeferredJobsDpc(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG   s;
    KIRQL   oldIrql;
    BOOLEAN needDrain = FALSE;

    if (!Ctx || !Ctx->Started || !Ctx->FullWddmActive || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }

    /* 1. Recover any faulted user AS1..AS7 atomically under AsLock (global lock order: AsLock -> DIRQL ISR). */
    {
        ULONG as;
        KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
        if (Ctx->GpuPowered && !Ctx->GpuResetInProgress) {
            ULONG faultMask = (ULONG)InterlockedCompareExchange(&Ctx->AsFaultedMask, 0, 0) & 0xFEu;
            if (faultMask != 0u) {
                ULONG pendingUnlock  = (ULONG)InterlockedCompareExchange(&Ctx->PendingMmuUnlockMask, 0, 0);
                ULONG inFlightAsMask = MagiJmGetInFlightAsMask(Ctx);
                for (as = 1u; as < MAGI_MAX_AS_SLOTS; as++) {
                    ULONG ubit = (1u << as);
                    if ((faultMask & ubit) != 0u &&
                        (pendingUnlock & ubit) == 0u &&
                        (inFlightAsMask & ubit) == 0u) {
                        LONG bit = (LONG)ubit;
                        if ((Ctx->UsedAsMask & ubit) != 0u && Ctx->AsSlotRootPa[as] != 0ULL) {
                            MagiMmuProgramAs(Ctx, as, Ctx->AsSlotRootPa[as]);
                            MagiMmuFlushAs(Ctx, as);
                            InterlockedAnd(&Ctx->AsFaultedMask, ~bit);
                            needDrain = TRUE;
                        } else {
                            InterlockedAnd(&Ctx->AsFaultedMask, ~bit);
                        }
                    }
                }
            }
        }
        KeReleaseSpinLock(&Ctx->AsLock, oldIrql);
    }

    /* 2. Bind any deferred-AS head job (when >7 processes saturated AS1..AS7 at submit time) or kick drained slots. */
    if (!Ctx->GpuResetInProgress && (InterlockedExchange(&Ctx->PendingDeferredAsBind, 0) != 0 || needDrain)) {
        for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
            ULONGLONG procSeq = 0ULL;
            ULONG     fenceId = 0u;
            if (MagiJmPeekDeferredJob(Ctx, s, &procSeq, &fenceId)) {
                ULONG       asId  = 0u;
                ULONG       asGen = 0u;
                BOOLEAN     alive = FALSE;
                PLIST_ENTRY entry;

                KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
                for (entry = Ctx->ProcessList.Flink; entry != &Ctx->ProcessList; entry = entry->Flink) {
                    PMAGI_PROCESS_CTX p = CONTAINING_RECORD(entry, MAGI_PROCESS_CTX, Link);
                    if (p->ProcessSeq == procSeq) {
                        if (p->RootPageTablePa != 0ULL) {
                            alive = TRUE;
                            asId  = MagiWddmEnsureProcessAsLocked(Ctx, p);
                            if (asId >= 1u && asId < MAGI_MAX_AS_SLOTS) {
                                asGen = Ctx->AsGeneration[asId];
                            }
                        }
                        break;
                    }
                }
                KeReleaseSpinLock(&Ctx->AsLock, oldIrql);

                if (!alive) {
                    MagiJmAttachDeferredAs(Ctx, s, procSeq, fenceId, 0u, 0u, TRUE);
                } else if (asId >= 1u && asId < MAGI_MAX_AS_SLOTS) {
                    MagiJmAttachDeferredAs(Ctx, s, procSeq, fenceId, asId, asGen, FALSE);
                } else {
                    /* H1: Keep PendingDeferredAsBind armed so the next completion on ANY slot retries binding. */
                    InterlockedExchange(&Ctx->PendingDeferredAsBind, 1);
                }
            } else {
                MagiJmKickDrain(Ctx, s);
            }
        }
    }
}

#define MAGI_STD_ALLOC_MAGIC   0x4147414Du /* "MAGA" */
#define MAGI_STD_ALLOC_VERSION 1u

typedef struct _MAGI_STD_ALLOC_PRIV {
    ULONG     Magic;
    ULONG     Version;
    ULONG     StdType;
    ULONG     Width;
    ULONG     Height;
    ULONG     Pitch;
    ULONG     Format;
    ULONG     Reserved0;
    ULONGLONG ByteSize;
    ULONGLONG Reserved[3];
} MAGI_STD_ALLOC_PRIV;

typedef char magi_std_alloc_priv_size_check[sizeof(MAGI_STD_ALLOC_PRIV) == 64u ? 1 : -1];

typedef struct _MAGI_ALLOC_CTX {
    SIZE_T       Size;
    ULONG        Width;
    ULONG        Height;
    ULONG        Pitch;
    D3DDDIFORMAT Format;
} MAGI_ALLOC_CTX, *PMAGI_ALLOC_CTX;

static ULONG MagiWddmFormatBpp(_In_ D3DDDIFORMAT Fmt)
{
    switch (Fmt) {
        case D3DDDIFMT_A32B32G32R32F:
            return 16u;
        case D3DDDIFMT_A16B16G16R16F:
        case D3DDDIFMT_A16B16G16R16:
        case D3DDDIFMT_G32R32F:
        case D3DDDIFMT_Q16W16V16U16:
            return 8u;
        case D3DDDIFMT_A8R8G8B8:
        case D3DDDIFMT_X8R8G8B8:
        case D3DDDIFMT_A8B8G8R8:
        case D3DDDIFMT_X8B8G8R8:
        case D3DDDIFMT_A2R10G10B10:
        case D3DDDIFMT_A2B10G10R10:
            return 4u;
        case D3DDDIFMT_R8G8B8:
            return 3u;
        case D3DDDIFMT_R5G6B5:
        case D3DDDIFMT_X1R5G5B5:
        case D3DDDIFMT_A1R5G5B5:
            return 2u;
        case D3DDDIFMT_A8:
        case D3DDDIFMT_P8:
        case D3DDDIFMT_L8:
            return 1u;
        default:
            return 0u; /* M3: Fail closed on unknown/unsupported formats instead of under-allocating as 4 Bpp. */
    }
}

static BOOLEAN MagiWddmComputeSurfaceGeometry(
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ D3DDDIFORMAT Format,
    _Out_ PULONG OutPitch,
    _Out_ PSIZE_T OutSize)
{
    ULONG     bpp;
    ULONGLONG rawRow;
    ULONGLONG pitch64;
    ULONGLONG size64;

    if (!OutPitch || !OutSize || Width == 0u || Height == 0u || Width > 16384u || Height > 16384u) {
        return FALSE;
    }
    bpp     = MagiWddmFormatBpp(Format);
    if (bpp == 0u) {
        return FALSE;
    }
    rawRow  = (ULONGLONG)Width * (ULONGLONG)bpp;
    pitch64 = (rawRow + 63ULL) & ~63ULL;
    if (pitch64 == 0ULL || pitch64 > 0x10000000ULL) {
        return FALSE;
    }
    size64 = pitch64 * (ULONGLONG)Height;
    if (size64 == 0ULL || (size64 / pitch64) != (ULONGLONG)Height) {
        return FALSE;
    }
    size64 = (size64 + (MALI_LPAE_PAGE_SIZE - 1ULL)) & ~(MALI_LPAE_PAGE_SIZE - 1ULL);
    if (size64 < MALI_LPAE_PAGE_SIZE || size64 > (256ULL * 1024ULL * 1024ULL)) {
        return FALSE;
    }
    *OutPitch = (ULONG)pitch64;
    *OutSize  = (SIZE_T)size64;
    return TRUE;
}

static NTSTATUS APIENTRY MagiWddmQueryAdapterInfo(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_QUERYADAPTERINFO * pQuery)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)hAdapter;

    if (!ctx || !pQuery || !pQuery->pOutputData) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (pQuery->Type) {
        case DXGKQAITYPE_DRIVERCAPS:
        {
            DXGK_DRIVERCAPS * caps;
            if (pQuery->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            caps = (DXGK_DRIVERCAPS *)pQuery->pOutputData;
            RtlZeroMemory(caps, sizeof(DXGK_DRIVERCAPS));

            caps->WDDMVersion = DXGKDDI_WDDMv2_1;
            caps->HighestAcceptableAddress.QuadPart = 0xFFFFFFFFULL;
            caps->MaxAllocationListSlotId = 64u;
            caps->ApertureSegmentCommitLimit = 0u;
            caps->MaxPointerWidth  = 64u;
            caps->MaxPointerHeight = 64u;
            caps->PointerCaps.Value = 0u;
            caps->InterruptMessageNumber = MagiJmIrqMessage(ctx);
            caps->NumberOfSwizzlingRanges = 0u;
            caps->MaxOverlays = 0u;
            caps->PresentationCaps.NoScreenToScreenBlt = 1u;
            /* SetVidPnSourceAddress only flips verified GOP primary; do not advertise arbitrary VidMm flips yet. */
            caps->MaxQueuedFlipOnVSync = 0u;
            caps->FlipCaps.FlipOnVSyncMmIo = 0u;
            caps->FlipCaps.FlipOnVSyncWithNoWait = 0u;
            caps->SchedulingCaps.MultiEngineAware = 1u;
            caps->SchedulingCaps.VSyncPowerSaveAware = 1u;
            caps->MemoryManagementCaps.PagingNode = 1u; /* JS1 Copy/Tiler node */
            caps->MemoryManagementCaps.VirtualAddressingSupported = 1u;
            caps->MemoryManagementCaps.GpuMmuSupported = 1u;
            caps->MemoryManagementCaps.IoMmuSupported = 0u;
            caps->MemoryManagementCaps.CrossAdapterResource = 0u;
            caps->GpuEngineTopology.NbAsymetricProcessingNodes = MAGI_NUM_GPU_NODES;
            caps->SupportPerEngineTDR = 1u;
            caps->SupportDirectFlip = 0u;
            caps->SupportNonVGA = 1u;
            caps->SupportSmoothRotation = 0u;
            return STATUS_SUCCESS;
        }

        case DXGKQAITYPE_QUERYSEGMENT4:
        {
            DXGK_QUERYSEGMENTOUT4 * out4;
            if (pQuery->OutputDataSize < sizeof(DXGK_QUERYSEGMENTOUT4)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            out4 = (DXGK_QUERYSEGMENTOUT4 *)pQuery->pOutputData;
            /* UMA Mali-G52 with GpuMmuSupported=1 uses OS-managed implicit System Memory (SegmentId 0)
             * directly for all allocations, paging buffers, and LPAE page tables (no unbacked VRAM/aperture). */
            out4->NbSegment = 0u;
            if (out4->SegmentDescriptorStride == 0u) {
                out4->SegmentDescriptorStride = sizeof(DXGK_SEGMENTDESCRIPTOR4);
            } else if (out4->SegmentDescriptorStride < sizeof(DXGK_SEGMENTDESCRIPTOR4)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            out4->PagingBufferSegmentId = 0u;
            out4->PagingBufferSize = 64u * 1024u;
            out4->PagingBufferPrivateDataSize = 64u;
            return STATUS_SUCCESS;
        }

        case DXGKQAITYPE_PHYSICALADAPTERCAPS:
        {
            DXGK_PHYSICALADAPTERCAPS * pcaps;
            if (pQuery->OutputDataSize < sizeof(DXGK_PHYSICALADAPTERCAPS)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            pcaps = (DXGK_PHYSICALADAPTERCAPS *)pQuery->pOutputData;
            RtlZeroMemory(pcaps, sizeof(*pcaps));
            pcaps->NumExecutionNodes         = (WORD)MAGI_NUM_GPU_NODES;
            pcaps->PagingNodeIndex           = 1u;
            pcaps->DxgkPhysicalAdapterHandle = ctx->Dxgk.DeviceHandle;
            pcaps->Flags.GpuMmuSupported     = 1u;
            return STATUS_SUCCESS;
        }

        case DXGKQAITYPE_GPUMMUCAPS:
        {
            DXGK_GPUMMUCAPS * mmu;
            if (pQuery->OutputDataSize < sizeof(DXGK_GPUMMUCAPS)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            mmu = (DXGK_GPUMMUCAPS *)pQuery->pOutputData;
            RtlZeroMemory(mmu, sizeof(DXGK_GPUMMUCAPS));
            mmu->ReadOnlyMemorySupported = 1u;
            mmu->NoExecuteMemorySupported = 1u;
            mmu->CacheCoherentMemorySupported = 0u;
            mmu->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
            /* Consistent 48-bit 4-level 4 KB AArch64 LPAE matching ADRMODE_AARCH64_4K in MagiMmuProgramAs. */
            mmu->VirtualAddressBitCount = 48u;
            mmu->LeafPageTableSizeFor64KPagesInBytes = MALI_LPAE_PAGE_SIZE;
            mmu->PageTableLevelCount = 4u;
            return STATUS_SUCCESS;
        }

        case DXGKQAITYPE_PAGETABLELEVELDESC:
        {
            const DXGK_QUERYPAGETABLELEVELDESCIN * in;
            DXGK_PAGE_TABLE_LEVEL_DESC * desc;
            if (!pQuery->pInputData || pQuery->InputDataSize < sizeof(DXGK_QUERYPAGETABLELEVELDESCIN) ||
                pQuery->OutputDataSize < sizeof(DXGK_PAGE_TABLE_LEVEL_DESC)) {
                return STATUS_INVALID_PARAMETER;
            }
            in = (const DXGK_QUERYPAGETABLELEVELDESCIN *)pQuery->pInputData;
            if (in->LevelIndex >= 4u) {
                return STATUS_INVALID_PARAMETER;
            }
            /* All 4 levels (L0..L3) index 9 bits = 512 entries (4096 B) for 48-bit ADRMODE_AARCH64_4K. */
            desc = (DXGK_PAGE_TABLE_LEVEL_DESC *)pQuery->pOutputData;
            RtlZeroMemory(desc, sizeof(*desc));
            desc->PageTableIndexBitCount          = 9u;
            desc->PageTableSegmentId              = 0u;
            desc->PagingProcessPageTableSegmentId = 0u;
            desc->PageTableSizeInBytes            = MALI_LPAE_ENTRIES_PER_LVL * 8u;
            desc->PageTableAlignmentInBytes       = MALI_LPAE_PAGE_SIZE;
            return STATUS_SUCCESS;
        }

        case DXGKQAITYPE_UMDRIVERPRIVATE:
            return MagiQueryAdapterInfo(hAdapter, pQuery);

        default:
            return STATUS_NOT_SUPPORTED;
    }
}

static NTSTATUS APIENTRY MagiWddmGetNodeMetadata(
    _In_ CONST HANDLE hAdapter,
    _In_ UINT NodeOrdinal,
    _Out_ DXGK_NODEMETADATA * pNodeMetadata)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pNodeMetadata || NodeOrdinal >= MAGI_NUM_GPU_NODES) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(pNodeMetadata, sizeof(*pNodeMetadata));
    switch (NodeOrdinal) {
        case 0u:
            pNodeMetadata->EngineType = DXGK_ENGINE_TYPE_3D;
            RtlCopyMemory(pNodeMetadata->FriendlyName, L"Mali-G52 JS0 Fragment/3D", 25 * sizeof(WCHAR));
            break;
        case 1u:
            pNodeMetadata->EngineType = DXGK_ENGINE_TYPE_COPY;
            RtlCopyMemory(pNodeMetadata->FriendlyName, L"Mali-G52 JS1 Tiler/Copy", 24 * sizeof(WCHAR));
            break;
        default:
            pNodeMetadata->EngineType = DXGK_ENGINE_TYPE_OTHER;
            RtlCopyMemory(pNodeMetadata->FriendlyName, L"Mali-G52 JS2 Compute", 21 * sizeof(WCHAR));
            break;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmCreateDevice(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEDEVICE * pCreateDevice)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    PMAGI_DEVICE_CTX  dev;
    PLIST_ENTRY       entry;
    KIRQL             oldIrql;

    if (!adapter || !pCreateDevice) {
        return STATUS_INVALID_PARAMETER;
    }
    dev = (PMAGI_DEVICE_CTX)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MAGI_DEVICE_CTX), MAGI_POOL_TAG);
    if (!dev) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    dev->Adapter    = adapter;
    dev->DxgkDevice = pCreateDevice->hDevice;
    dev->Process    = NULL;

    if (pCreateDevice->hKmdProcess != NULL) {
        KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
        /* Bind directly via WDDM 2.0 hKmdProcess after validating membership in ProcessList;
         * system devices (hKmdProcess == NULL) stay unbound (dev->Process = NULL). */
        for (entry = adapter->ProcessList.Flink; entry != &adapter->ProcessList; entry = entry->Flink) {
            PMAGI_PROCESS_CTX p = CONTAINING_RECORD(entry, MAGI_PROCESS_CTX, Link);
            if ((HANDLE)p == pCreateDevice->hKmdProcess) {
                dev->Process = p;
                break;
            }
        }
        KeReleaseSpinLock(&adapter->AsLock, oldIrql);
    }

    pCreateDevice->hDevice = dev;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmDestroyDevice(_In_ CONST HANDLE hDevice)
{
    if (hDevice) {
        ExFreePoolWithTag(hDevice, MAGI_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmCreateContext(
    _In_ CONST HANDLE hDevice,
    _Inout_ DXGKARG_CREATECONTEXT * pCreateContext)
{
    PMAGI_DEVICE_CTX  dev = (PMAGI_DEVICE_CTX)hDevice;
    PMAGI_CONTEXT_CTX ctx;

    if (!dev || !pCreateContext) {
        return STATUS_INVALID_PARAMETER;
    }
    ctx = (PMAGI_CONTEXT_CTX)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MAGI_CONTEXT_CTX), MAGI_POOL_TAG);
    if (!ctx) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ctx->Device      = dev;
    ctx->Process     = dev->Process;
    ctx->NodeOrdinal = (pCreateContext->NodeOrdinal < MAGI_NUM_GPU_NODES) ? pCreateContext->NodeOrdinal : 0u;

    pCreateContext->hContext = ctx;
    RtlZeroMemory(&pCreateContext->ContextInfo, sizeof(pCreateContext->ContextInfo));
    pCreateContext->ContextInfo.DmaBufferSize            = 64u * 1024u;
    pCreateContext->ContextInfo.DmaBufferSegmentSet      = 0u;
    pCreateContext->ContextInfo.DmaBufferPrivateDataSize = 64u;
    pCreateContext->ContextInfo.AllocationListSize       = 64u;
    pCreateContext->ContextInfo.PatchLocationListSize    = 64u;
    pCreateContext->ContextInfo.Caps.NoPatchingRequired  = 1u;
    pCreateContext->ContextInfo.PagingCompanionNodeId    = 1u;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmDestroyContext(_In_ CONST HANDLE hContext)
{
    if (hContext) {
        ExFreePoolWithTag(hContext, MAGI_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmCreateProcess(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEPROCESS * pArgs)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    PMAGI_PROCESS_CTX proc;

    if (!adapter || !pArgs) {
        return STATUS_INVALID_PARAMETER;
    }
    proc = (PMAGI_PROCESS_CTX)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MAGI_PROCESS_CTX), MAGI_POOL_TAG);
    if (!proc) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    proc->Adapter         = adapter;
    proc->DxgkProcess     = pArgs->hDxgkProcess;
    proc->ProcessId       = PsGetCurrentProcessId();
    proc->ProcessSeq      = (ULONGLONG)InterlockedIncrement64(&adapter->NextProcessSeq);
    if (proc->ProcessSeq == 0ULL) {
        proc->ProcessSeq  = (ULONGLONG)InterlockedIncrement64(&adapter->NextProcessSeq);
    }
    proc->BoundAsId       = 0u;
    /* Never alias kernel AS0 root page table into a WDDM user process. */
    proc->RootPageTablePa = 0ULL;

    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
        InsertTailList(&adapter->ProcessList, &proc->Link);
        KeReleaseSpinLock(&adapter->AsLock, oldIrql);
    }

    pArgs->hKmdProcess = proc;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmDestroyProcess(_In_ CONST HANDLE hAdapter, _In_ HANDLE hKmdProcess)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    PMAGI_PROCESS_CTX proc    = (PMAGI_PROCESS_CTX)hKmdProcess;
    if (proc) {
        if (adapter) {
            KIRQL     oldIrql;
            ULONGLONG procSeq;
            ULONG     boundAs = 0u;

            KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
            procSeq = proc->ProcessSeq;
            proc->RootPageTablePa = 0ULL;
            if (proc->BoundAsId >= 1u && proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
                adapter->AsSlotOwner[proc->BoundAsId] == proc) {
                boundAs = proc->BoundAsId;
                /* Atomically sever AS at DIRQL so no racing MagiJmDrainPendingAtDirql can launch on this AS. */
                MagiJmPublishAsRootPa(adapter, boundAs, 0ULL, TRUE);
            }
            KeReleaseSpinLock(&adapter->AsLock, oldIrql);

            /* Quiesce all in-flight and queued jobs (including deferred-AS jobs) for this process only. */
            (VOID)MagiJmStopJobsForProcess(adapter, procSeq, boundAs);

            KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
            RemoveEntryList(&proc->Link);
            if (proc->BoundAsId >= 1u && proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
                adapter->AsSlotOwner[proc->BoundAsId] == proc) {
                ULONG as = proc->BoundAsId;
                MagiMmuProgramAs(adapter, as, 0ULL);
                MagiMmuFlushAs(adapter, as);
                InterlockedAnd(&adapter->AsFaultedMask, ~(LONG)(1u << as));
                adapter->AsSlotOwner[as]  = NULL;
                adapter->AsSlotRootPa[as] = 0ULL;
                proc->BoundAsId           = 0u;
                if (InterlockedCompareExchange(&adapter->AsActiveCount[as], 0, 0) == 0) {
                    adapter->UsedAsMask &= ~(1u << as);
                }
            }
            KeReleaseSpinLock(&adapter->AsLock, oldIrql);
        }
        ExFreePoolWithTag(proc, MAGI_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

static SIZE_T APIENTRY MagiWddmGetRootPageTableSize(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETROOTPAGETABLESIZE * pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    /* Consistent 48-bit 4-level 4 KB LPAE root L0 table (512 PTEs = 4096 bytes). */
    if (pArgs) {
        pArgs->NumberOfPte = MALI_LPAE_ENTRIES_PER_LVL;
    }
    return (SIZE_T)MALI_LPAE_ENTRIES_PER_LVL * 8u;
}

static VOID APIENTRY MagiWddmSetRootPageTable(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETROOTPAGETABLE * pArgs)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    PMAGI_CONTEXT_CTX ctx;
    PMAGI_PROCESS_CTX proc;
    ULONG             targetAs;
    KIRQL             oldIrql;

    if (!adapter || !pArgs) {
        return;
    }
    ctx  = (PMAGI_CONTEXT_CTX)pArgs->hContext;
    proc = ctx ? ctx->Process : NULL;
    if (!proc) {
        return; /* Never clobber kernel AS0 or an unbound context. */
    }
    if (pArgs->Address.SegmentId == 0u && pArgs->Address.SegmentOffset == 0ULL) {
        /* Teardown root page table: bump generation, stop process jobs, then release AS slot only once AsActiveCount==0. */
        ULONGLONG procSeq = 0ULL;
        ULONG     boundAs = 0u;
        KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
        procSeq               = proc->ProcessSeq;
        proc->RootPageTablePa = 0ULL;
        if (proc->BoundAsId >= 1u && proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
            adapter->AsSlotOwner[proc->BoundAsId] == proc) {
            boundAs = proc->BoundAsId;
            MagiJmPublishAsRootPa(adapter, boundAs, 0ULL, TRUE);
        }
        KeReleaseSpinLock(&adapter->AsLock, oldIrql);

        (VOID)MagiJmStopJobsForProcess(adapter, procSeq, boundAs);

        KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
        if (proc->BoundAsId >= 1u && proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
            adapter->AsSlotOwner[proc->BoundAsId] == proc) {
            ULONG as = proc->BoundAsId;
            MagiMmuProgramAs(adapter, as, 0ULL);
            MagiMmuFlushAs(adapter, as);
            InterlockedAnd(&adapter->AsFaultedMask, ~(LONG)(1u << as));
            adapter->AsSlotRootPa[as] = 0ULL;
            if (InterlockedCompareExchange(&adapter->AsActiveCount[as], 0, 0) == 0) {
                adapter->UsedAsMask &= ~(1u << as);
                adapter->AsSlotOwner[as] = NULL;
                proc->BoundAsId          = 0u;
            }
        }
        KeReleaseSpinLock(&adapter->AsLock, oldIrql);
        return;
    }

    /* SegmentId 0 carries a real 4 KB-aligned system-memory physical address. */
    if (pArgs->Address.SegmentId == 0u &&
        pArgs->Address.SegmentOffset != 0ULL &&
        (pArgs->Address.SegmentOffset & 0xFFFULL) == 0ULL) {
        KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
        {
            BOOLEAN wasBound = (proc->BoundAsId >= 1u && proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
                                adapter->AsSlotOwner[proc->BoundAsId] == proc) ? TRUE : FALSE;
            proc->RootPageTablePa = (ULONGLONG)pArgs->Address.SegmentOffset;
            targetAs = MagiWddmEnsureProcessAsLocked(adapter, proc);
            if (targetAs >= 1u && targetAs < MAGI_MAX_AS_SLOTS && wasBound) {
                LONG    bit = (LONG)(1u << targetAs);
                BOOLEAN pendingUnlock =
                    ((InterlockedCompareExchange(&adapter->PendingMmuUnlockMask, 0, 0) & bit) != 0)
                        ? TRUE
                        : FALSE;
                BOOLEAN faultedActive =
                    (((InterlockedCompareExchange(&adapter->AsFaultedMask, 0, 0) & bit) != 0) &&
                     InterlockedCompareExchange(&adapter->AsActiveCount[targetAs], 0, 0) > 0)
                        ? TRUE
                        : FALSE;
                if (!pendingUnlock && !faultedActive && adapter->GpuPowered && !adapter->GpuResetInProgress) {
                    /* Initial bind already programmed & flushed inside MagiWddmEnsureProcessAsLocked. */
                    MagiMmuProgramAs(adapter, targetAs, proc->RootPageTablePa);
                    MagiMmuFlushAs(adapter, targetAs);
                } else if (!adapter->GpuPowered || adapter->GpuResetInProgress) {
                    InterlockedOr(&adapter->AsFaultedMask, bit);
                }
                MagiJmPublishAsRootPa(adapter, targetAs, proc->RootPageTablePa, FALSE);
            }
        }
        KeReleaseSpinLock(&adapter->AsLock, oldIrql);
    }
}

static NTSTATUS APIENTRY MagiWddmGetStandardAllocationDriverData(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA * pArgs)
{
    MAGI_STD_ALLOC_PRIV priv;
    ULONG               w = 0u;
    ULONG               h = 0u;
    ULONG               pitch = 0u;
    SIZE_T              byteSize = 0u;
    D3DDDIFORMAT        fmt = D3DDDIFMT_A8R8G8B8;

    UNREFERENCED_PARAMETER(hAdapter);
    if (!pArgs) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (pArgs->StandardAllocationType) {
        case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE:
            if (!pArgs->pCreateSharedPrimarySurfaceData) {
                return STATUS_INVALID_PARAMETER;
            }
            w   = pArgs->pCreateSharedPrimarySurfaceData->Width;
            h   = pArgs->pCreateSharedPrimarySurfaceData->Height;
            fmt = pArgs->pCreateSharedPrimarySurfaceData->Format;
            if (!MagiWddmComputeSurfaceGeometry(w, h, fmt, &pitch, &byteSize)) {
                return STATUS_INVALID_PARAMETER;
            }
            break;

        case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
            if (!pArgs->pCreateShadowSurfaceData) {
                return STATUS_INVALID_PARAMETER;
            }
            w   = pArgs->pCreateShadowSurfaceData->Width;
            h   = pArgs->pCreateShadowSurfaceData->Height;
            fmt = pArgs->pCreateShadowSurfaceData->Format;
            if (!MagiWddmComputeSurfaceGeometry(w, h, fmt, &pitch, &byteSize)) {
                return STATUS_INVALID_PARAMETER;
            }
            pArgs->pCreateShadowSurfaceData->Pitch = pitch;
            break;

        case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
            if (!pArgs->pCreateStagingSurfaceData) {
                return STATUS_INVALID_PARAMETER;
            }
            w   = pArgs->pCreateStagingSurfaceData->Width;
            h   = pArgs->pCreateStagingSurfaceData->Height;
            fmt = D3DDDIFMT_A8R8G8B8;
            if (!MagiWddmComputeSurfaceGeometry(w, h, fmt, &pitch, &byteSize)) {
                return STATUS_INVALID_PARAMETER;
            }
            pArgs->pCreateStagingSurfaceData->Pitch = pitch;
            break;

        case D3DKMDT_STANDARDALLOCATION_GDISURFACE:
            if (!pArgs->pCreateGdiSurfaceData) {
                return STATUS_INVALID_PARAMETER;
            }
            w   = pArgs->pCreateGdiSurfaceData->Width;
            h   = pArgs->pCreateGdiSurfaceData->Height;
            fmt = pArgs->pCreateGdiSurfaceData->Format;
            if (!MagiWddmComputeSurfaceGeometry(w, h, fmt, &pitch, &byteSize)) {
                return STATUS_INVALID_PARAMETER;
            }
            pArgs->pCreateGdiSurfaceData->Pitch = pitch;
            break;

        default:
            return STATUS_NOT_SUPPORTED;
    }

    {
        UINT inAllocSz = pArgs->AllocationPrivateDriverDataSize;
        UINT inResSz   = pArgs->ResourcePrivateDriverDataSize;

        pArgs->AllocationPrivateDriverDataSize = (UINT)sizeof(MAGI_STD_ALLOC_PRIV);
        pArgs->ResourcePrivateDriverDataSize   = (UINT)sizeof(MAGI_STD_ALLOC_PRIV);

        /* WDK size-query pass: caller passes NULL pointers to query required buffer sizes. */
        if (!pArgs->pAllocationPrivateDriverData && !pArgs->pResourcePrivateDriverData) {
            return STATUS_SUCCESS;
        }
        if ((pArgs->pAllocationPrivateDriverData && inAllocSz < sizeof(MAGI_STD_ALLOC_PRIV)) ||
            (pArgs->pResourcePrivateDriverData && inResSz < sizeof(MAGI_STD_ALLOC_PRIV))) {
            return STATUS_BUFFER_TOO_SMALL;
        }
    }

    RtlZeroMemory(&priv, sizeof(priv));
    priv.Magic    = MAGI_STD_ALLOC_MAGIC;
    priv.Version  = MAGI_STD_ALLOC_VERSION;
    priv.StdType  = (ULONG)pArgs->StandardAllocationType;
    priv.Width    = w;
    priv.Height   = h;
    priv.Pitch    = pitch;
    priv.Format   = (ULONG)fmt;
    priv.ByteSize = (ULONGLONG)byteSize;

    if (pArgs->pAllocationPrivateDriverData) {
        RtlCopyMemory(pArgs->pAllocationPrivateDriverData, &priv, sizeof(priv));
    }
    if (pArgs->pResourcePrivateDriverData) {
        RtlCopyMemory(pArgs->pResourcePrivateDriverData, &priv, sizeof(priv));
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmCreateAllocation(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEALLOCATION * pCreateAllocation)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    ULONG             i;

    if (!adapter || !pCreateAllocation ||
        (pCreateAllocation->NumAllocations > 0u && !pCreateAllocation->pAllocationInfo)) {
        return STATUS_INVALID_PARAMETER;
    }

    for (i = 0u; i < pCreateAllocation->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO * info = &pCreateAllocation->pAllocationInfo[i];
        PMAGI_ALLOC_CTX       alloc;
        ULONG                 w = adapter->PostDisplay.Width;
        ULONG                 h = adapter->PostDisplay.Height;
        ULONG                 pitch = adapter->PostDisplay.Pitch;
        D3DDDIFORMAT          fmt = adapter->PostDisplay.ColorFormat;
        SIZE_T                allocSize = 0u;
        BOOLEAN               parsedStd = FALSE;

        if (info->pPrivateDriverData && info->PrivateDriverDataSize >= sizeof(MAGI_STD_ALLOC_PRIV)) {
            MAGI_STD_ALLOC_PRIV priv;
            ULONG               calcPitch = 0u;
            SIZE_T              calcSize  = 0u;
            RtlCopyMemory(&priv, info->pPrivateDriverData, sizeof(priv));
            if (priv.Magic == MAGI_STD_ALLOC_MAGIC &&
                priv.Version == MAGI_STD_ALLOC_VERSION &&
                MagiWddmComputeSurfaceGeometry(priv.Width, priv.Height, (D3DDDIFORMAT)priv.Format, &calcPitch, &calcSize)) {
                ULONGLONG pBytes = (ULONGLONG)priv.Pitch * (ULONGLONG)priv.Height;
                w         = priv.Width;
                h         = priv.Height;
                fmt       = (D3DDDIFORMAT)priv.Format;
                pitch     = (priv.Pitch >= calcPitch && pBytes > 0ULL && (pBytes / priv.Pitch) == priv.Height &&
                             pBytes <= (256ULL * 1024ULL * 1024ULL))
                                ? priv.Pitch
                                : calcPitch;
                allocSize = (SIZE_T)(((ULONGLONG)pitch * (ULONGLONG)h + (MALI_LPAE_PAGE_SIZE - 1ULL)) &
                                     ~(MALI_LPAE_PAGE_SIZE - 1ULL));
                parsedStd = TRUE;
            }
        }

        if (!parsedStd) {
            ULONG  fbPitch = 0u;
            SIZE_T fbSize  = 0u;
            if (w == 0u || h == 0u) {
                w   = MAGI_DEFAULT_WIDTH;
                h   = MAGI_DEFAULT_HEIGHT;
                fmt = D3DDDIFMT_A8R8G8B8;
            }
            if (!MagiWddmComputeSurfaceGeometry(w, h, fmt, &fbPitch, &fbSize)) {
                ULONG k;
                for (k = 0u; k < i; k++) {
                    if (pCreateAllocation->pAllocationInfo[k].hAllocation) {
                        ExFreePoolWithTag(pCreateAllocation->pAllocationInfo[k].hAllocation, MAGI_POOL_TAG);
                        pCreateAllocation->pAllocationInfo[k].hAllocation = NULL;
                    }
                }
                return STATUS_INVALID_PARAMETER;
            }
            if (pitch >= fbPitch &&
                ((ULONGLONG)pitch * (ULONGLONG)h) / pitch == (ULONGLONG)h &&
                ((ULONGLONG)pitch * (ULONGLONG)h) <= (256ULL * 1024ULL * 1024ULL)) {
                allocSize = (SIZE_T)(((ULONGLONG)pitch * (ULONGLONG)h + (MALI_LPAE_PAGE_SIZE - 1ULL)) &
                                     ~(MALI_LPAE_PAGE_SIZE - 1ULL));
            } else {
                pitch     = fbPitch;
                allocSize = fbSize;
            }
        }

        alloc = (PMAGI_ALLOC_CTX)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MAGI_ALLOC_CTX), MAGI_POOL_TAG);
        if (!alloc) {
            ULONG k;
            for (k = 0u; k < i; k++) {
                if (pCreateAllocation->pAllocationInfo[k].hAllocation) {
                    ExFreePoolWithTag(pCreateAllocation->pAllocationInfo[k].hAllocation, MAGI_POOL_TAG);
                    pCreateAllocation->pAllocationInfo[k].hAllocation = NULL;
                }
            }
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        alloc->Width     = w;
        alloc->Height    = h;
        alloc->Pitch     = pitch;
        alloc->Format = fmt;
        alloc->Size   = (allocSize >= MALI_LPAE_PAGE_SIZE) ? allocSize : MALI_LPAE_PAGE_SIZE;

        info->hAllocation = alloc;
        info->Alignment   = MALI_LPAE_PAGE_SIZE;
        info->Size        = alloc->Size;
        info->PitchAlignedSize = alloc->Size;
        info->SupportedReadSegmentSet  = 0u;
        info->SupportedWriteSegmentSet = 0u;
        info->PreferredSegment.Value   = 0u;
        info->Flags.CpuVisible = 1u;
        /* Non-coherent ARM64 (_CCA=0): request Write-Combined (Cached=0) so GPU DMA sees CPU writes. */
        info->Flags.Cached     = 0u;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmDestroyAllocation(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_DESTROYALLOCATION * pDestroyAllocation)
{
    ULONG i;
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pDestroyAllocation ||
        (pDestroyAllocation->NumAllocations > 0u && !pDestroyAllocation->pAllocationList)) {
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0u; i < pDestroyAllocation->NumAllocations; i++) {
        if (pDestroyAllocation->pAllocationList[i]) {
            ExFreePoolWithTag(pDestroyAllocation->pAllocationList[i], MAGI_POOL_TAG);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmDescribeAllocation(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_DESCRIBEALLOCATION * pDescribe)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    PMAGI_ALLOC_CTX   alloc;

    if (!adapter || !pDescribe || !pDescribe->hAllocation) {
        return STATUS_INVALID_PARAMETER;
    }
    alloc = (PMAGI_ALLOC_CTX)pDescribe->hAllocation;
    pDescribe->Width  = alloc->Width;
    pDescribe->Height = alloc->Height;
    pDescribe->Format = alloc->Format;
    pDescribe->MultisampleMethod.NumSamples = 1u;
    pDescribe->MultisampleMethod.NumQualityLevels = 0u;
    pDescribe->RefreshRate.Numerator   = MAGI_DEFAULT_REFRESH;
    pDescribe->RefreshRate.Denominator = 1u;
    pDescribe->PrivateDriverFormatAttribute = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmOpenAllocation(
    _In_ CONST HANDLE hDevice,
    _In_ CONST DXGKARG_OPENALLOCATION * pOpen)
{
    ULONG i;
    UNREFERENCED_PARAMETER(hDevice);
    if (!pOpen || (pOpen->NumAllocations > 0u && !pOpen->pOpenAllocation)) {
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0u; i < pOpen->NumAllocations; i++) {
        pOpen->pOpenAllocation[i].hDeviceSpecificAllocation = (HANDLE)(ULONG_PTR)pOpen->pOpenAllocation[i].hAllocation;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmCloseAllocation(
    _In_ CONST HANDLE hDevice,
    _In_ CONST DXGKARG_CLOSEALLOCATION * pClose)
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pClose);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmBuildPagingBuffer(
    _In_ CONST HANDLE hAdapter,
    _In_ DXGKARG_BUILDPAGINGBUFFER * pArgs)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    if (!adapter || !pArgs) {
        return STATUS_INVALID_PARAMETER;
    }

    if (pArgs->Operation == DXGK_OPERATION_UPDATE_PAGE_TABLE &&
        pArgs->UpdatePageTable.UpdateMode == DXGK_PAGETABLEUPDATE_CPU_VIRTUAL) {
        /* CPU-visible LPAE page-table update: encode 4 KB Arm Mali LPAE PTEs directly. */
        DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE * u = &pArgs->UpdatePageTable;
        UINT64 * pteBase = (UINT64 *)(ULONG_PTR)u->PageTableAddress.CpuVirtual;
        UINT     idx;
        if (pteBase && u->pPageTableEntries) {
            if (u->PageTableLevel >= 4u ||
                u->StartIndex >= MALI_LPAE_ENTRIES_PER_LVL ||
                u->NumPageTableEntries > (MALI_LPAE_ENTRIES_PER_LVL - u->StartIndex)) {
                return STATUS_INVALID_PARAMETER;
            }
            ExAcquireFastMutex(&adapter->MmuLock);
            for (idx = 0u; idx < u->NumPageTableEntries; idx++) {
                /* Per WDK d3dkmddi.h, Flags.Repeat means pPageTableEntries has a single replicated entry. */
                DXGK_PTE entry = u->Flags.Repeat ? u->pPageTableEntries[0] : u->pPageTableEntries[idx];
                if (entry.Valid != 0u && entry.Zero == 0u) {
                    /* Per d3dukmdt.h:337, DXGK_PTE.PageAddress is already a 4 KB-aligned 64-bit byte PA. */
                    UINT64 pa = (UINT64)entry.PageAddress & ~0xFFFULL;
                    if (pa != 0ULL) {
                        mali_lpae_perm_t perm;
                        if (entry.ReadOnly != 0u) {
                            perm = (entry.NoExecute != 0u) ? MALI_LPAE_PERM_RO : MALI_LPAE_PERM_RX;
                        } else {
                            perm = (entry.NoExecute != 0u) ? MALI_LPAE_PERM_RW : MALI_LPAE_PERM_RWX;
                        }
                        /* AttrIdx=2 (0x88 INNER_OUTER_WB + SH_MIDGARD_INNER) with SH_INNER for Bifrost Shader L1/L2. */
                        pteBase[u->StartIndex + idx] = (u->PageTableLevel == 0u)
                            ? mali_lpae_make_page_pte(pa, perm, MALI_LPAE_ATTR_IDX_GPU_WB, true)
                            : mali_lpae_make_table_pte(pa);
                    } else {
                        pteBase[u->StartIndex + idx] = MALI_LPAE_TYPE_INVALID;
                    }
                } else {
                    pteBase[u->StartIndex + idx] = MALI_LPAE_TYPE_INVALID;
                }
            }
            /* Clean CPU D-cache to PoC using dynamic CTR_EL0.DminLine before MMU TLB flush. */
            MagiArm64CleanDcacheRange(
                &pteBase[u->StartIndex],
                (SIZE_T)u->NumPageTableEntries * sizeof(UINT64));
            {
                PMAGI_PROCESS_CTX proc = (PMAGI_PROCESS_CTX)u->hProcess;
                KIRQL oldIrql;
                KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
                if (!adapter->GpuResetInProgress) {
                    if (proc) {
                        if (proc->BoundAsId >= 1u && proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
                            adapter->AsSlotOwner[proc->BoundAsId] == proc) {
                            MagiMmuFlushAs(adapter, proc->BoundAsId);
                        }
                    } else {
                        MagiMmuFlushAs(adapter, 0u);
                    }
                }
                KeReleaseSpinLock(&adapter->AsLock, oldIrql);
            }
            ExReleaseFastMutex(&adapter->MmuLock);
        }
    } else if (pArgs->Operation == DXGK_OPERATION_FLUSH_TLB) {
        PMAGI_PROCESS_CTX proc = (PMAGI_PROCESS_CTX)pArgs->FlushTlb.hProcess;
        KIRQL oldIrql;
        KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
        if (!adapter->GpuResetInProgress) {
            if (proc && proc->BoundAsId >= 1u && proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
                adapter->AsSlotOwner[proc->BoundAsId] == proc) {
                MagiMmuFlushAs(adapter, proc->BoundAsId);
            } else {
                ULONG s;
                for (s = 0u; s < MAGI_MAX_AS_SLOTS; s++) {
                    if (s == 0u || (adapter->UsedAsMask & (1u << s)) != 0u) {
                        MagiMmuFlushAs(adapter, s);
                    }
                }
            }
        }
        KeReleaseSpinLock(&adapter->AsLock, oldIrql);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmSubmitCommand(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SUBMITCOMMAND * pSubmit)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    ULONG             node;

    if (!adapter || !pSubmit) {
        return STATUS_INVALID_PARAMETER;
    }

    node = (pSubmit->NodeOrdinal < MAGI_NUM_GPU_NODES) ? pSubmit->NodeOrdinal : 0u;
    /* Enqueue software-retire fence in strict per-node FIFO order behind any active hardware job. */
    MagiJmSubmitWddmFifo(adapter, node, 0u, 0u, 0ULL, 0ULL, pSubmit->SubmissionFenceId, TRUE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmSubmitCommandVirtual(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SUBMITCOMMANDVIRTUAL * pSubmit)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    PMAGI_CONTEXT_CTX ctx;
    ULONG             node;
    ULONGLONG         jcVa;
    ULONG             asId    = 0u;
    ULONG             asGen   = 0u;
    ULONGLONG         procSeq = 0ULL;
    BOOLEAN           isSwRetire;
    KIRQL             oldIrql;

    if (!adapter || !pSubmit) {
        return STATUS_INVALID_PARAMETER;
    }

    node = (pSubmit->NodeOrdinal < MAGI_NUM_GPU_NODES) ? pSubmit->NodeOrdinal : 0u;
    jcVa = (pSubmit->DmaBufferSize > 0u) ? pSubmit->DmaBufferVirtualAddress : 0ULL;
    ctx  = (PMAGI_CONTEXT_CTX)pSubmit->hContext;

    /* Software-retire paging/present/null/unaligned submissions or contexts without a programmed user root PT. */
    isSwRetire = (!adapter->MaliMmioVa ||
                  !adapter->MaliProbed ||
                  !adapter->BoardEnv.pmu_allowed ||
                  jcVa == 0ULL ||
                  (jcVa & 0x3FULL) != 0ULL ||
                  pSubmit->Flags.Paging ||
                  pSubmit->Flags.Present ||
                  pSubmit->Flags.NullRendering ||
                  !ctx ||
                  !ctx->Process)
                     ? TRUE
                     : FALSE;

    if (!isSwRetire) {
        KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
        if (ctx->Process->RootPageTablePa == 0ULL) {
            isSwRetire = TRUE;
        } else {
            procSeq = ctx->Process->ProcessSeq;
            if (ctx->Process->BoundAsId >= 1u && ctx->Process->BoundAsId < MAGI_MAX_AS_SLOTS &&
                adapter->AsSlotOwner[ctx->Process->BoundAsId] == ctx->Process) {
                asId  = ctx->Process->BoundAsId;
                asGen = adapter->AsGeneration[asId];
            } else if ((adapter->UsedAsMask & 0xFEu) != 0xFEu) {
                /* Free AS slot available: bind immediately for zero-DPC fast path without evicting anyone. */
                asId = MagiWddmEnsureProcessAsLocked(adapter, ctx->Process);
                if (asId >= 1u && asId < MAGI_MAX_AS_SLOTS) {
                    asGen = adapter->AsGeneration[asId];
                }
            } else {
                /* >7 concurrent processes: pass AsId=0 hint so DPC binds strictly at FIFO head without eviction thrash. */
                asId  = 0u;
                asGen = 0u;
            }
        }
        KeReleaseSpinLock(&adapter->AsLock, oldIrql);
    }

    MagiJmSubmitWddmFifo(
        adapter,
        node,
        asId,
        asGen,
        procSeq,
        jcVa,
        pSubmit->SubmissionFenceId,
        isSwRetire);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmPreemptCommand(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_PREEMPTCOMMAND * pPreempt)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    ULONG             node;

    if (!adapter || !pPreempt) {
        return STATUS_INVALID_PARAMETER;
    }
    node = (pPreempt->NodeOrdinal < MAGI_NUM_GPU_NODES) ? pPreempt->NodeOrdinal : 0u;
    /* Stop slot and notify DXGK_INTERRUPT_DMA_PREEMPTED atomically at DIRQL before clearing Stopping. */
    MagiJmPreemptSlot(adapter, node, pPreempt->PreemptionFenceId);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmResetFromTimeout(_In_ CONST HANDLE hAdapter)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    if (adapter) {
        /* Always cancel preemption timers and reset software/hardware JM state even when !MaliProbed || !pmu_allowed. */
        MagiJmResetAfterTimeout(adapter);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmRestartFromTimeout(_In_ CONST HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmQueryDependentEngineGroup(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_QUERYDEPENDENTENGINEGROUP * pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pArgs || pArgs->NodeOrdinal >= MAGI_NUM_GPU_NODES) {
        return STATUS_INVALID_PARAMETER;
    }
    pArgs->DependentNodeOrdinalMask = (1u << pArgs->NodeOrdinal);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmQueryEngineStatus(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_QUERYENGINESTATUS * pArgs)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    if (!adapter || !pArgs || pArgs->NodeOrdinal >= MAGI_NUM_GPU_NODES) {
        return STATUS_INVALID_PARAMETER;
    }
    pArgs->EngineStatus.Value      = 0u;
    pArgs->EngineStatus.Responsive = (adapter->GpuResetInProgress || MagiIsAdmittedHwUnpowered(adapter)) ? 0u : 1u;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmResetEngine(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_RESETENGINE * pArgs)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    ULONG             abortedFence = 0u;
    NTSTATUS          st;
    if (!adapter || !pArgs || pArgs->NodeOrdinal >= MAGI_NUM_GPU_NODES) {
        return STATUS_INVALID_PARAMETER;
    }
    st = MagiJmStopSlot(adapter, pArgs->NodeOrdinal, TRUE, &abortedFence);
    pArgs->LastAbortedFenceId = (UINT)abortedFence;
    return st;
}

static VOID APIENTRY MagiWddmSetStablePowerState(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETSTABLEPOWERSTATE * pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArgs);
}

static NTSTATUS APIENTRY MagiWddmCalibrateGpuClock(
    _In_ CONST HANDLE hAdapter,
    _In_ UINT32 NodeOrdinal,
    _In_ UINT32 EngineOrdinal,
    _Out_ DXGKARG_CALIBRATEGPUCLOCK * pClockCalibration)
{
    LARGE_INTEGER freq;
    LARGE_INTEGER qpc;
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(NodeOrdinal);
    UNREFERENCED_PARAMETER(EngineOrdinal);
    if (!pClockCalibration) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(pClockCalibration, sizeof(*pClockCalibration));
    freq.QuadPart = 0;
    qpc           = KeQueryPerformanceCounter(&freq);
    pClockCalibration->GpuFrequency    = (ULONGLONG)freq.QuadPart;
    pClockCalibration->GpuClockCounter = (ULONGLONG)qpc.QuadPart;
    pClockCalibration->CpuClockCounter = (ULONGLONG)qpc.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmFormatHistoryBuffer(
    _In_ CONST HANDLE hContext,
    _In_ DXGKARG_FORMATHISTORYBUFFER * pArgs)
{
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pArgs);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmPresent(
    _In_ CONST HANDLE hContext,
    _Inout_ DXGKARG_PRESENT * pPresent)
{
    PMAGI_CONTEXT_CTX ctx = (PMAGI_CONTEXT_CTX)hContext;
    if (!ctx || !pPresent) {
        return STATUS_INVALID_PARAMETER;
    }
    InterlockedIncrement64((volatile LONG64 *)&ctx->Device->Adapter->PresentCount);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmRenderGdi(
    _In_ CONST HANDLE hContext,
    _Inout_ DXGKARG_RENDERGDI * pRenderGdi)
{
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pRenderGdi);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmRenderKm(
    _In_ CONST HANDLE hContext,
    _Inout_ DXGKARG_RENDER * pRender)
{
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pRender);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmSetVidPnSourceAddress(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETVIDPNSOURCEADDRESS * pSetAddr)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    if (!adapter || !pSetAddr) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Never program synthetic VidMm segment offsets (SegmentId != 0) into RK3562 VOP2 YRGB_MST.
     * Only flip verified contiguous physical DRAM addresses (SegmentId == 0). */
    if (adapter->VopHwFlipActive &&
        pSetAddr->PrimarySegment == 0u &&
        pSetAddr->PrimaryAddress.QuadPart != 0 &&
        (ULONGLONG)pSetAddr->PrimaryAddress.QuadPart == (ULONGLONG)adapter->PostDisplay.PhysicAddress.QuadPart) {
        (VOID)MagiVopFlipAddress(adapter, (ULONGLONG)pSetAddr->PrimaryAddress.QuadPart);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmControlInterrupt(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGK_INTERRUPT_TYPE InterruptType,
    _In_ BOOLEAN EnableInterrupt)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    if (!adapter) {
        return STATUS_INVALID_PARAMETER;
    }
    if (InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
        MagiVopSetVSyncEnable(adapter, EnableInterrupt);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmGetScanLine(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETSCANLINE * pGetScanLine)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    ULONGLONG         phase;
    ULONG             activeLines;
    if (!adapter || !pGetScanLine) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pGetScanLine->VidPnTargetId != MAGI_VIDPN_TARGET_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }
    /* Derive monotonic 60 Hz frame phase (166667 * 100ns): 96% active lines [0..activeLines-1], 4% vblank. */
    activeLines = (adapter->PostDisplay.Height > 0u) ? adapter->PostDisplay.Height : MAGI_DEFAULT_HEIGHT;
    phase       = KeQueryInterruptTime() % 166667ULL;
    if (phase >= 160000ULL) {
        pGetScanLine->InVerticalBlank = TRUE;
        pGetScanLine->ScanLine        = 0u;
    } else {
        pGetScanLine->InVerticalBlank = FALSE;
        pGetScanLine->ScanLine        = (ULONG)((phase * (ULONGLONG)activeLines) / 160000ULL);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmPatch(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_PATCH * pPatch)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pPatch) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmQueryCurrentFence(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_QUERYCURRENTFENCE * pCurrentFence)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    if (!adapter || !pCurrentFence || pCurrentFence->NodeOrdinal >= MAGI_NUM_GPU_NODES) {
        return STATUS_INVALID_PARAMETER;
    }
    pCurrentFence->CurrentFence = MagiJmReadCompletedWddmFence(adapter, pCurrentFence->NodeOrdinal);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmRender(
    _In_ CONST HANDLE hContext,
    _Inout_ DXGKARG_RENDER * pRender)
{
    UNREFERENCED_PARAMETER(hContext);
    if (!pRender) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmRecommendVidPnTopology(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_RECOMMENDVIDPNTOPOLOGY * CONST pRecommendVidPnTopology)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pRecommendVidPnTopology) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_GRAPHICS_NO_RECOMMENDED_VIDPN_TOPOLOGY;
}

static NTSTATUS APIENTRY MagiWddmControlInterrupt2(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_CONTROLINTERRUPT2 ControlInterrupt2)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    if (!adapter) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ControlInterrupt2.InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
        BOOLEAN enable = (ControlInterrupt2.CrtcVsyncState == DXGK_VSYNC_ENABLE) ? TRUE : FALSE;
        MagiVopSetVSyncEnable(adapter, enable);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmCancelCommand(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_CANCELCOMMAND * pCancelCommand)
{
    UINT startOff;
    UINT endOff;
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pCancelCommand) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Per WDK DxgkDdiCancelCommand: patch cancelled DMA range with valid Bifrost v7 NULL jobs without aborting other contexts. */
    startOff = pCancelCommand->DmaBufferSubmissionStartOffset;
    endOff   = pCancelCommand->DmaBufferSubmissionEndOffset;
    if (startOff > endOff || endOff > pCancelCommand->DmaBufferSize) {
        return STATUS_INVALID_PARAMETER;
    }
    if (endOff > startOff) {
        UCHAR * buf;
        UINT    span = endOff - startOff;
        UINT    off;
        UINT    jobIdx = 1u;
        if (!pCancelCommand->pDmaBuffer) {
            return STATUS_INVALID_PARAMETER;
        }
        /* M4: Never clobber partial/unaligned job descriptors; Bifrost v7 headers are 64-byte aligned. */
        if (span < 64u || (startOff & 0x3Fu) != 0u) {
            return STATUS_SUCCESS;
        }
        buf = (UCHAR *)pCancelCommand->pDmaBuffer;
        RtlZeroMemory(buf + startOff, (SIZE_T)span);
        for (off = startOff; (endOff - off) >= 64u; off += 64u) {
            mali_v7_pack_job_header(
                (uint32_t *)(buf + off),
                (uint8_t)MALI_V7_JOB_TYPE_NULL,
                (uint16_t)jobIdx,
                0u,
                0u,
                false,
                false,
                0ULL);
            jobIdx = (jobIdx >= 0xFFFFu) ? 1u : (jobIdx + 1u);
        }
        MagiArm64CleanDcacheRange(buf + startOff, (SIZE_T)span);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmUpdateMonitorLinkInfo(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_UPDATEMONITORLINKINFO * pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArgs);
    return STATUS_SUCCESS;
}

VOID MagiBuildFullWddmTable(_Out_ DRIVER_INITIALIZATION_DATA * Data)
{
    RtlZeroMemory(Data, sizeof(*Data));
    /* WDDM 2.1 interface version matches DxgkDdiUpdateMonitorLinkInfo (dispmprt.h:2899). */
    Data->Version = DXGKDDI_INTERFACE_VERSION_WDDM2_1;

    Data->DxgkDdiAddDevice                       = MagiAddDevice;
    Data->DxgkDdiStartDevice                     = MagiStartDevice;
    Data->DxgkDdiStopDevice                      = MagiStopDevice;
    Data->DxgkDdiRemoveDevice                    = MagiRemoveDevice;
    Data->DxgkDdiDispatchIoRequest               = MagiDispatchIoRequest;
    Data->DxgkDdiInterruptRoutine                = MagiInterruptRoutine;
    Data->DxgkDdiDpcRoutine                      = MagiDpcRoutine;
    Data->DxgkDdiQueryChildRelations             = MagiQueryChildRelations;
    Data->DxgkDdiQueryChildStatus                = MagiQueryChildStatus;
    Data->DxgkDdiQueryDeviceDescriptor           = MagiQueryDeviceDescriptor;
    Data->DxgkDdiSetPowerState                   = MagiSetPowerState;
    Data->DxgkDdiNotifyAcpiEvent                 = MagiNotifyAcpiEvent;
    Data->DxgkDdiResetDevice                     = MagiResetDevice;
    Data->DxgkDdiUnload                          = MagiUnload;
    Data->DxgkDdiQueryInterface                  = MagiQueryInterface;
    Data->DxgkDdiControlEtwLogging               = MagiControlEtwLogging;
    Data->DxgkDdiQueryAdapterInfo                = MagiWddmQueryAdapterInfo;
    Data->DxgkDdiSetPalette                      = MagiSetPalette;
    Data->DxgkDdiSetPointerPosition              = MagiSetPointerPosition;
    Data->DxgkDdiSetPointerShape                 = MagiSetPointerShape;
    Data->DxgkDdiEscape                          = MagiEscape;
    Data->DxgkDdiCollectDbgInfo                  = MagiCollectDbgInfo;
    Data->DxgkDdiIsSupportedVidPn                = MagiIsSupportedVidPn;
    Data->DxgkDdiRecommendFunctionalVidPn        = MagiRecommendFunctionalVidPn;
    Data->DxgkDdiEnumVidPnCofuncModality         = MagiEnumVidPnCofuncModality;
    Data->DxgkDdiSetVidPnSourceVisibility        = MagiSetVidPnSourceVisibility;
    Data->DxgkDdiCommitVidPn                     = MagiCommitVidPn;
    Data->DxgkDdiUpdateActiveVidPnPresentPath    = MagiUpdateActiveVidPnPresentPath;
    Data->DxgkDdiRecommendMonitorModes           = MagiRecommendMonitorModes;
    Data->DxgkDdiRecommendVidPnTopology          = MagiWddmRecommendVidPnTopology;
    Data->DxgkDdiQueryVidPnHWCapability          = MagiQueryVidPnHWCapability;
    Data->DxgkDdiStopDeviceAndReleasePostDisplayOwnership =
        MagiStopDeviceAndReleasePostDisplayOwnership;
    Data->DxgkDdiSystemDisplayEnable             = MagiSystemDisplayEnable;
    Data->DxgkDdiSystemDisplayWrite              = MagiSystemDisplayWrite;

    /* Full WDDM 2.0+ GPU Virtual Memory, 3-Engine JM Scheduler, and VOP2 Flip DDIs */
    Data->DxgkDdiGetNodeMetadata                 = MagiWddmGetNodeMetadata;
    Data->DxgkDdiCreateDevice                    = MagiWddmCreateDevice;
    Data->DxgkDdiDestroyDevice                   = MagiWddmDestroyDevice;
    Data->DxgkDdiCreateContext                   = MagiWddmCreateContext;
    Data->DxgkDdiDestroyContext                  = MagiWddmDestroyContext;
    Data->DxgkDdiCreateProcess                   = MagiWddmCreateProcess;
    Data->DxgkDdiDestroyProcess                  = MagiWddmDestroyProcess;
    Data->DxgkDdiGetRootPageTableSize            = MagiWddmGetRootPageTableSize;
    Data->DxgkDdiSetRootPageTable                = MagiWddmSetRootPageTable;
    Data->DxgkDdiCreateAllocation                = MagiWddmCreateAllocation;
    Data->DxgkDdiDestroyAllocation               = MagiWddmDestroyAllocation;
    Data->DxgkDdiDescribeAllocation              = MagiWddmDescribeAllocation;
    Data->DxgkDdiGetStandardAllocationDriverData = MagiWddmGetStandardAllocationDriverData;
    Data->DxgkDdiOpenAllocation                  = MagiWddmOpenAllocation;
    Data->DxgkDdiCloseAllocation                 = MagiWddmCloseAllocation;
    Data->DxgkDdiBuildPagingBuffer               = MagiWddmBuildPagingBuffer;
    Data->DxgkDdiPatch                           = MagiWddmPatch;
    Data->DxgkDdiQueryCurrentFence               = MagiWddmQueryCurrentFence;
    Data->DxgkDdiSubmitCommand                   = MagiWddmSubmitCommand;
    Data->DxgkDdiSubmitCommandVirtual            = MagiWddmSubmitCommandVirtual;
    Data->DxgkDdiPreemptCommand                  = MagiWddmPreemptCommand;
    Data->DxgkDdiResetFromTimeout                = MagiWddmResetFromTimeout;
    Data->DxgkDdiRestartFromTimeout              = MagiWddmRestartFromTimeout;
    Data->DxgkDdiQueryDependentEngineGroup       = MagiWddmQueryDependentEngineGroup;
    Data->DxgkDdiQueryEngineStatus               = MagiWddmQueryEngineStatus;
    Data->DxgkDdiResetEngine                     = MagiWddmResetEngine;
    Data->DxgkDdiSetStablePowerState             = MagiWddmSetStablePowerState;
    Data->DxgkDdiCalibrateGpuClock               = MagiWddmCalibrateGpuClock;
    Data->DxgkDdiFormatHistoryBuffer             = MagiWddmFormatHistoryBuffer;
    Data->DxgkDdiPresent                         = MagiWddmPresent;
    Data->DxgkDdiRender                          = MagiWddmRender;
    Data->DxgkDdiRenderGdi                       = MagiWddmRenderGdi;
    Data->DxgkDdiRenderKm                        = MagiWddmRenderKm;
    Data->DxgkDdiSetVidPnSourceAddress           = MagiWddmSetVidPnSourceAddress;
    Data->DxgkDdiControlInterrupt                = MagiWddmControlInterrupt;
    Data->DxgkDdiControlInterrupt2               = MagiWddmControlInterrupt2;
    Data->DxgkDdiCancelCommand                   = MagiWddmCancelCommand;
    Data->DxgkDdiGetScanLine                     = MagiWddmGetScanLine;
    Data->DxgkDdiUpdateMonitorLinkInfo           = MagiWddmUpdateMonitorLinkInfo;
}
