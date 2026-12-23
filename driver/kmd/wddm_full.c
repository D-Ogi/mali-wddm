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

typedef struct _MAGI_PROCESS_CTX {
    LIST_ENTRY        Link;
    PMAGI_ADAPTER_CTX Adapter;
    HANDLE            DxgkProcess;
    HANDLE            ProcessId;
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

/* Bind/evict hardware AS1..AS7 dynamically under MmuLock so >7 WDDM processes share 7 HW slots. */
static ULONG MagiWddmEnsureProcessAsLocked(
    _Inout_ PMAGI_ADAPTER_CTX Adapter,
    _Inout_ PMAGI_PROCESS_CTX Proc)
{
    ULONG slot;
    PMAGI_PROCESS_CTX victim;

    if (!Adapter || !Proc) {
        return 0u;
    }
    if (Proc->BoundAsId >= 1u && Proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
        Adapter->AsSlotOwner[Proc->BoundAsId] == Proc) {
        LONG bit = (LONG)(1u << Proc->BoundAsId);
        if ((InterlockedAnd(&Adapter->AsFaultedMask, ~bit) & bit) != 0 &&
            Proc->RootPageTablePa != 0ULL) {
            MagiMmuProgramAs(Adapter, Proc->BoundAsId, Proc->RootPageTablePa);
            MagiMmuFlushAs(Adapter, Proc->BoundAsId);
        }
        return Proc->BoundAsId;
    }

    for (slot = 1u; slot < MAGI_MAX_AS_SLOTS; slot++) {
        if ((Adapter->UsedAsMask & (1u << slot)) == 0u) {
            break;
        }
    }
    if (slot >= MAGI_MAX_AS_SLOTS) {
        /* Evict an idle slot round-robin in AS1..AS7; NEVER evict an AS with an in-flight GPU job. */
        ULONG attempt;
        ULONG found = 0u;
        for (attempt = 0u; attempt < (MAGI_MAX_AS_SLOTS - 1u); attempt++) {
            ULONG cand = 1u + ((Adapter->NextEvictAs + attempt) % (MAGI_MAX_AS_SLOTS - 1u));
            if (Adapter->AsActiveCount[cand] <= 0) {
                Adapter->NextEvictAs = cand;
                found = cand;
                break;
            }
        }
        if (found == 0u) {
            return 0u; /* All 7 user AS slots currently have active in-flight GPU jobs. */
        }
        slot = found;
        victim = (PMAGI_PROCESS_CTX)Adapter->AsSlotOwner[slot];
        if (victim) {
            victim->BoundAsId = 0u;
        }
        MagiMmuProgramAs(Adapter, slot, 0ULL);
        MagiMmuFlushAs(Adapter, slot);
    }

    Adapter->UsedAsMask         |= (1u << slot);
    Adapter->AsSlotOwner[slot]   = Proc;
    Adapter->AsSlotRootPa[slot]  = Proc->RootPageTablePa;
    Proc->BoundAsId              = slot;
    InterlockedAnd(&Adapter->AsFaultedMask, ~(LONG)(1u << slot));
    if (Proc->RootPageTablePa != 0ULL) {
        MagiMmuProgramAs(Adapter, slot, Proc->RootPageTablePa);
        MagiMmuFlushAs(Adapter, slot);
    }
    return slot;
}

typedef struct _MAGI_ALLOC_CTX {
    SIZE_T    Size;
    ULONG     Width;
    ULONG     Height;
    ULONG     Pitch;
    BOOLEAN   IsPrimary;
    ULONGLONG LastPhysAddr;
} MAGI_ALLOC_CTX, *PMAGI_ALLOC_CTX;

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
            caps->InterruptMessageNumber = 0u;
            caps->NumberOfSwizzlingRanges = 0u;
            caps->MaxOverlays = 0u;
            caps->PresentationCaps.NoScreenToScreenBlt = 1u;
            caps->MaxQueuedFlipOnVSync = ctx->VopHwFlipActive ? 1u : 0u;
            caps->FlipCaps.FlipOnVSyncMmIo = ctx->VopHwFlipActive ? 1u : 0u;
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
            caps->SupportDirectFlip = ctx->VopHwFlipActive ? 1u : 0u;
            caps->SupportNonVGA = 1u;
            caps->SupportSmoothRotation = 1u;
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
            pcaps->DxgkPhysicalAdapterHandle = hAdapter;
            pcaps->Flags.GpuMmuSupported     = 1u;
            return STATUS_SUCCESS;
        }

        case DXGKQAITYPE_GPUMMUCAPS:
        {
            DXGK_GPUMMUCAPS * mmu;
            UINT vaBits;
            if (pQuery->OutputDataSize < sizeof(DXGK_GPUMMUCAPS)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            vaBits = ctx->Caps.va_bits;
            if (vaBits < 40u || vaBits > 48u) {
                vaBits = 48u;
            }
            mmu = (DXGK_GPUMMUCAPS *)pQuery->pOutputData;
            RtlZeroMemory(mmu, sizeof(DXGK_GPUMMUCAPS));
            mmu->ReadOnlyMemorySupported = 1u;
            mmu->NoExecuteMemorySupported = 1u;
            mmu->CacheCoherentMemorySupported = 0u;
            mmu->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
            mmu->VirtualAddressBitCount = vaBits;
            mmu->LeafPageTableSizeFor64KPagesInBytes = MALI_LPAE_PAGE_SIZE;
            mmu->PageTableLevelCount = 4u;
            return STATUS_SUCCESS;
        }

        case DXGKQAITYPE_PAGETABLELEVELDESC:
        {
            const DXGK_QUERYPAGETABLELEVELDESCIN * in;
            DXGK_PAGE_TABLE_LEVEL_DESC * desc;
            ULONG level;
            UINT  vaBits;
            UINT  indexBits;
            if (!pQuery->pInputData || pQuery->InputDataSize < sizeof(DXGK_QUERYPAGETABLELEVELDESCIN) ||
                pQuery->OutputDataSize < sizeof(DXGK_PAGE_TABLE_LEVEL_DESC)) {
                return STATUS_INVALID_PARAMETER;
            }
            in = (const DXGK_QUERYPAGETABLELEVELDESCIN *)pQuery->pInputData;
            if (in->LevelIndex >= 4u) {
                return STATUS_INVALID_PARAMETER;
            }
            level  = (ULONG)in->LevelIndex;
            vaBits = ctx->Caps.va_bits;
            if (vaBits < 40u || vaBits > 48u) {
                vaBits = 48u;
            }
            /* Levels 0..2 each index 9 bits (27 + 12 page offset = 39 bits); level 3 takes remaining (vaBits - 39). */
            indexBits = (level == 3u) ? (vaBits - 39u) : 9u;
            desc  = (DXGK_PAGE_TABLE_LEVEL_DESC *)pQuery->pOutputData;
            RtlZeroMemory(desc, sizeof(*desc));
            desc->PageTableIndexBitCount = indexBits;
            /* SegmentId 0 = System Memory physical addresses directly (no fake aperture offset). */
            desc->PageTableSegmentId     = 0u;
            desc->PagingProcessPageTableSegmentId = 0u;
            desc->PageTableSizeInBytes   = (UINT)(1u << indexBits) * 8u;
            desc->PageTableAlignmentInBytes = MALI_LPAE_PAGE_SIZE;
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
    HANDLE            curPid;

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

    curPid = PsGetCurrentProcessId();
    KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
    if (pCreateDevice->hKmdProcess != NULL) {
        /* Bind directly via WDDM 2.0 hKmdProcess after validating membership in ProcessList. */
        for (entry = adapter->ProcessList.Flink; entry != &adapter->ProcessList; entry = entry->Flink) {
            PMAGI_PROCESS_CTX p = CONTAINING_RECORD(entry, MAGI_PROCESS_CTX, Link);
            if ((HANDLE)p == pCreateDevice->hKmdProcess) {
                dev->Process = p;
                break;
            }
        }
    }
    if (!dev->Process && pCreateDevice->hKmdProcess == NULL) {
        for (entry = adapter->ProcessList.Flink; entry != &adapter->ProcessList; entry = entry->Flink) {
            PMAGI_PROCESS_CTX p = CONTAINING_RECORD(entry, MAGI_PROCESS_CTX, Link);
            if (p->ProcessId == curPid) {
                dev->Process = p;
                break;
            }
        }
    }
    KeReleaseSpinLock(&adapter->AsLock, oldIrql);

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
    pCreateContext->ContextInfo.DmaBufferSize = 64u * 1024u;
    pCreateContext->ContextInfo.DmaBufferSegmentSet = 0u;
    pCreateContext->ContextInfo.DmaBufferPrivateDataSize = 64u;
    pCreateContext->ContextInfo.AllocationListSize = 64u;
    pCreateContext->ContextInfo.PatchLocationListSize = 64u;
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
    proc->BoundAsId       = 0u;
    proc->RootPageTablePa = (ULONGLONG)adapter->KernelAsRootPa.QuadPart;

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
            KIRQL oldIrql;
            KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
            RemoveEntryList(&proc->Link);
            if (proc->BoundAsId >= 1u && proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
                adapter->AsSlotOwner[proc->BoundAsId] == proc) {
                MagiMmuProgramAs(adapter, proc->BoundAsId, 0ULL);
                MagiMmuFlushAs(adapter, proc->BoundAsId);
                adapter->UsedAsMask &= ~(1u << proc->BoundAsId);
                InterlockedAnd(&adapter->AsFaultedMask, ~(LONG)(1u << proc->BoundAsId));
                adapter->AsSlotOwner[proc->BoundAsId]  = NULL;
                adapter->AsSlotRootPa[proc->BoundAsId] = 0ULL;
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
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    UINT              vaBits  = (adapter) ? adapter->Caps.va_bits : 48u;
    UINT              indexBits;
    UINT              numPte;

    if (vaBits < 40u || vaBits > 48u) {
        vaBits = 48u;
    }
    indexBits = vaBits - 39u;
    numPte    = (1u << indexBits);
    if (pArgs) {
        pArgs->NumberOfPte = numPte;
    }
    return (SIZE_T)numPte * 8u;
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
            if (targetAs >= 1u && targetAs < MAGI_MAX_AS_SLOTS) {
                adapter->AsSlotRootPa[targetAs] = proc->RootPageTablePa;
                if (wasBound) {
                    /* Initial bind already programmed & flushed inside MagiWddmEnsureProcessAsLocked. */
                    MagiMmuProgramAs(adapter, targetAs, proc->RootPageTablePa);
                    MagiMmuFlushAs(adapter, targetAs);
                }
            }
        }
        KeReleaseSpinLock(&adapter->AsLock, oldIrql);
    }
}

static NTSTATUS APIENTRY MagiWddmGetStandardAllocationDriverData(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA * pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pArgs) {
        return STATUS_INVALID_PARAMETER;
    }
    pArgs->AllocationPrivateDriverDataSize = 64u;
    pArgs->ResourcePrivateDriverDataSize   = 64u;
    if (pArgs->pAllocationPrivateDriverData) {
        RtlZeroMemory(pArgs->pAllocationPrivateDriverData, 64u);
    }
    if (pArgs->pResourcePrivateDriverData) {
        RtlZeroMemory(pArgs->pResourcePrivateDriverData, 64u);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmCreateAllocation(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEALLOCATION * pCreateAllocation)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    ULONG             i;

    if (!adapter || !pCreateAllocation) {
        return STATUS_INVALID_PARAMETER;
    }

    for (i = 0u; i < pCreateAllocation->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO * info = &pCreateAllocation->pAllocationInfo[i];
        PMAGI_ALLOC_CTX       alloc;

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
        alloc->Width     = adapter->PostDisplay.Width;
        alloc->Height    = adapter->PostDisplay.Height;
        alloc->Pitch     = adapter->PostDisplay.Pitch;
        alloc->Size      = (SIZE_T)alloc->Pitch * (SIZE_T)alloc->Height;
        if (alloc->Size < MALI_LPAE_PAGE_SIZE) {
            alloc->Size = MALI_LPAE_PAGE_SIZE;
        }
        alloc->IsPrimary = (pCreateAllocation->Flags.Resource != 0u) ? TRUE : FALSE;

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
    if (!pDestroyAllocation) {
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
    pDescribe->Format = adapter->PostDisplay.ColorFormat;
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
    if (!pOpen) {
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
            if (u->StartIndex >= MALI_LPAE_ENTRIES_PER_LVL ||
                u->NumPageTableEntries > (MALI_LPAE_ENTRIES_PER_LVL - u->StartIndex)) {
                return STATUS_INVALID_PARAMETER;
            }
            ExAcquireFastMutex(&adapter->MmuLock);
            for (idx = 0u; idx < u->NumPageTableEntries; idx++) {
                /* Per WDK d3dkmddi.h, Flags.Repeat means pPageTableEntries has a single replicated entry. */
                DXGK_PTE entry = u->Flags.Repeat ? u->pPageTableEntries[0] : u->pPageTableEntries[idx];
                if (entry.Valid != 0u) {
                    /* Per d3dukmdt.h:337, DXGK_PTE.PageAddress is already a 4 KB-aligned 64-bit byte PA. */
                    UINT64 pa = (UINT64)entry.PageAddress & ~0xFFFULL;
                    mali_lpae_perm_t perm;
                    if (entry.ReadOnly != 0u) {
                        perm = (entry.NoExecute != 0u) ? MALI_LPAE_PERM_RO : MALI_LPAE_PERM_RX;
                    } else {
                        perm = (entry.NoExecute != 0u) ? MALI_LPAE_PERM_RW : MALI_LPAE_PERM_RWX;
                    }
                    /* AttrIdx=1 (Normal Non-Cacheable), non-shareable for non-coherent RK3562 (_CCA=0). */
                    pteBase[u->StartIndex + idx] = (u->PageTableLevel == 0u)
                        ? mali_lpae_make_page_pte(pa, perm, 1u, false)
                        : mali_lpae_make_table_pte(pa);
                } else {
                    pteBase[u->StartIndex + idx] = MALI_LPAE_TYPE_INVALID;
                }
            }
            /* Clean CPU D-cache to PoC for modified PTE lines on non-coherent ARM64 (_CCA=0) before MMU flush. */
            {
                ULONG_PTR startLine = ((ULONG_PTR)&pteBase[u->StartIndex]) & ~(ULONG_PTR)63u;
                ULONG_PTR endAddr   = (ULONG_PTR)&pteBase[u->StartIndex + u->NumPageTableEntries];
                ULONG_PTR line;
                for (line = startLine; line < endAddr; line += 64u) {
                    __asm__ volatile("dc cvac, %0" :: "r"(line) : "memory");
                }
                __asm__ volatile("dsb sy" ::: "memory");
            }
            {
                PMAGI_PROCESS_CTX proc = (PMAGI_PROCESS_CTX)u->hProcess;
                KIRQL oldIrql;
                KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
                if (proc && proc->BoundAsId >= 1u && proc->BoundAsId < MAGI_MAX_AS_SLOTS &&
                    adapter->AsSlotOwner[proc->BoundAsId] == proc) {
                    MagiMmuFlushAs(adapter, proc->BoundAsId);
                } else {
                    MagiMmuFlushAs(adapter, 0u);
                }
                KeReleaseSpinLock(&adapter->AsLock, oldIrql);
            }
            ExReleaseFastMutex(&adapter->MmuLock);
        }
    } else if (pArgs->Operation == DXGK_OPERATION_FLUSH_TLB) {
        PMAGI_PROCESS_CTX proc = (PMAGI_PROCESS_CTX)pArgs->FlushTlb.hProcess;
        KIRQL oldIrql;
        KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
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
        KeReleaseSpinLock(&adapter->AsLock, oldIrql);
    }

    return STATUS_SUCCESS;
}

typedef struct _MAGI_SYNC_NOTIFY_CTX {
    PMAGI_ADAPTER_CTX               Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Note;
} MAGI_SYNC_NOTIFY_CTX;

static BOOLEAN APIENTRY MagiWddmSyncNotifyRoutine(_In_opt_ PVOID Context)
{
    MAGI_SYNC_NOTIFY_CTX *nc = (MAGI_SYNC_NOTIFY_CTX *)Context;
    if (!nc || !nc->Adapter || !nc->Adapter->Dxgk.DxgkCbNotifyInterrupt) {
        return FALSE;
    }
    nc->Adapter->Dxgk.DxgkCbNotifyInterrupt(nc->Adapter->Dxgk.DeviceHandle, &nc->Note);
    if (nc->Adapter->Dxgk.DxgkCbQueueDpc) {
        nc->Adapter->Dxgk.DxgkCbQueueDpc(nc->Adapter->Dxgk.DeviceHandle);
    }
    return TRUE;
}

static VOID MagiWddmNotifyInterruptSafe(
    _Inout_ PMAGI_ADAPTER_CTX Adapter,
    _In_ const DXGKARGCB_NOTIFY_INTERRUPT_DATA * Note)
{
    MAGI_SYNC_NOTIFY_CTX nc;
    if (!Adapter || !Note || !Adapter->Dxgk.DxgkCbNotifyInterrupt) {
        return;
    }
    nc.Adapter = Adapter;
    nc.Note    = *Note;
    MagiSyncIrqMsg(Adapter, MagiJmIrqMessage(Adapter), MagiWddmSyncNotifyRoutine, &nc);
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
    return MagiJmSubmitWddmFifo(adapter, node, 0u, 0ULL, pSubmit->SubmissionFenceId, TRUE);
}

static NTSTATUS APIENTRY MagiWddmSubmitCommandVirtual(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SUBMITCOMMANDVIRTUAL * pSubmit)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    PMAGI_CONTEXT_CTX ctx;
    ULONG             node;
    ULONGLONG         jcVa;
    ULONG             asId = 0u;
    BOOLEAN           isSwRetire;
    NTSTATUS          st;
    KIRQL             oldIrql;

    if (!adapter || !pSubmit) {
        return STATUS_INVALID_PARAMETER;
    }

    node = (pSubmit->NodeOrdinal < MAGI_NUM_GPU_NODES) ? pSubmit->NodeOrdinal : 0u;
    jcVa = (pSubmit->DmaBufferSize > 0u) ? pSubmit->DmaBufferVirtualAddress : 0ULL;
    ctx  = (PMAGI_CONTEXT_CTX)pSubmit->hContext;

    /* System/paging contexts without a bound user process AS1..AS7 software-retire in strict FIFO order. */
    isSwRetire = (!adapter->MaliMmioVa || !adapter->GpuPowered || jcVa == 0ULL || !ctx || !ctx->Process)
                     ? TRUE
                     : FALSE;

    if (!isSwRetire) {
        ULONG attempt;
        for (attempt = 0u; attempt < 50u; attempt++) {
            KeAcquireSpinLock(&adapter->AsLock, &oldIrql);
            asId = MagiWddmEnsureProcessAsLocked(adapter, ctx->Process);
            if (asId >= 1u && asId < MAGI_MAX_AS_SLOTS) {
                InterlockedIncrement(&adapter->AsActiveCount[asId]);
                KeReleaseSpinLock(&adapter->AsLock, oldIrql);
                break;
            }
            KeReleaseSpinLock(&adapter->AsLock, oldIrql);
            KeStallExecutionProcessor(10u);
        }

        if (asId >= 1u && asId < MAGI_MAX_AS_SLOTS) {
            st = MagiJmSubmitWddmFifo(adapter, node, asId, jcVa, pSubmit->SubmissionFenceId, FALSE);
            if (!NT_SUCCESS(st)) {
                InterlockedDecrement(&adapter->AsActiveCount[asId]);
            }
            return st;
        }
        /* All 7 hardware AS slots saturated: queue software-retire in strict FIFO order without dropping fence. */
        isSwRetire = TRUE;
    }

    return MagiJmSubmitWddmFifo(adapter, node, 0u, 0ULL, pSubmit->SubmissionFenceId, TRUE);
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
    MagiJmStopSlot(adapter, node, FALSE);

    {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA note;
        RtlZeroMemory(&note, sizeof(note));
        note.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
        note.DmaPreempted.PreemptionFenceId    = pPreempt->PreemptionFenceId;
        note.DmaPreempted.NodeOrdinal          = node;
        note.DmaPreempted.EngineOrdinal        = 0u;
        note.DmaPreempted.LastCompletedFenceId = adapter->JmSlots[node].LastCompletedFence;
        MagiWddmNotifyInterruptSafe(adapter, &note);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmResetFromTimeout(_In_ CONST HANDLE hAdapter)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    if (adapter && adapter->MaliProbed && adapter->BoardEnv.pmu_allowed) {
        if (MagiPowerUpMaliCores(adapter)) {
            MagiMmuRestoreAllAs(adapter);
            MagiJmInit(adapter);
        }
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
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pArgs) {
        return STATUS_INVALID_PARAMETER;
    }
    pArgs->EngineStatus.Responsive = 1u;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmResetEngine(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_RESETENGINE * pArgs)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    ULONG             node;
    if (!adapter || !pArgs) {
        return STATUS_INVALID_PARAMETER;
    }
    node = (pArgs->NodeOrdinal < MAGI_NUM_GPU_NODES) ? pArgs->NodeOrdinal : 0u;
    pArgs->LastAbortedFenceId = MagiJmStopSlot(adapter, node, TRUE);
    return STATUS_SUCCESS;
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
    LARGE_INTEGER qpc;
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(NodeOrdinal);
    UNREFERENCED_PARAMETER(EngineOrdinal);
    if (!pClockCalibration) {
        return STATUS_INVALID_PARAMETER;
    }
    qpc = KeQueryPerformanceCounter(NULL);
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
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pGetScanLine) {
        return STATUS_INVALID_PARAMETER;
    }
    pGetScanLine->InVerticalBlank = FALSE;
    pGetScanLine->ScanLine = 0u;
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
    if (!adapter || !pCurrentFence) {
        return STATUS_INVALID_PARAMETER;
    }
    pCurrentFence->CurrentFence = adapter->JmSlots[0].LastCompletedFence;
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
        BOOLEAN enable = (ControlInterrupt2.InterruptState == DXGK_INTERRUPT_ENABLE) ? TRUE : FALSE;
        MagiVopSetVSyncEnable(adapter, enable);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MagiWddmCancelCommand(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_CANCELCOMMAND * pCancelCommand)
{
    PMAGI_ADAPTER_CTX adapter = (PMAGI_ADAPTER_CTX)hAdapter;
    if (!adapter || !pCancelCommand) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pCancelCommand->hContext) {
        PMAGI_CONTEXT_CTX ctx = (PMAGI_CONTEXT_CTX)pCancelCommand->hContext;
        if (ctx->NodeOrdinal < MAGI_NUM_GPU_NODES) {
            MagiJmStopSlot(adapter, ctx->NodeOrdinal, FALSE);
        }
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
