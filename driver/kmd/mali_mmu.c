/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Arm Mali Bifrost/Valhall 4-level AArch64 LPAE GPU MMU hardware programming (AS0..AS7).
 * Uses pure-C11 PTE encoders from mali_lpae.c and catalog offsets from mali_regs.generated.h.
 */

#include "magikmd.h"
#include "mali_lpae.h"

/* Arm Mali Bifrost AS_COMMAND values. */
#define MALI_AS_CMD_UPDATE       0x01u
#define MALI_AS_CMD_LOCK         0x02u
#define MALI_AS_CMD_FLUSH_MEM    0x05u

/* AArch64 4 KB granule translation mode in AS_TRANSCFG_LO[3:0] (0x01=UNMAPPED, 0x02=IDENTITY, 0x06=AARCH64_4K). */
#define MALI_AS_TRANSCFG_ADRMODE_UNMAPPED    0x01u
#define MALI_AS_TRANSCFG_ADRMODE_AARCH64_4K  0x06u

/* Arm Mali Bifrost AS_MEMATTR encoding for ADRMODE_AARCH64_4K:
 * bits[7:6]: 00=Device, 01=INNER_OUTER_NC, 10=INNER_OUTER_WB;
 * bits[5:4]: 00=SH_MIDGARD_INNER (intra-GPU Shader L1 <-> L2 coherence without CPU snoop);
 * bits[3:0]: 0x8=INNER_ALLOC_IMPL.
 * Attr0[7:0]=0x00 (Device), Attr1[15:8]=0x48 (NC), Attr2[23:16]=0x88 (WB), Attr3[31:24]=0x48 (NC). */
#define MALI_AS_MEMATTR_DEFAULT_LO  0x48884800u
#define MALI_AS_MEMATTR_DEFAULT_HI  0x00000088u

static __inline ULONG MmuRead32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset)
{
    if (!Ctx || !Ctx->MaliMmioVa || ((SIZE_T)Offset + 4u) > Ctx->MaliMmioBytes) {
        return 0u;
    }
    InterlockedIncrement64((volatile LONG64 *)&Ctx->MmIoReadCount);
    return READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset));
}

static __inline VOID MmuWrite32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset, _In_ ULONG Val)
{
    if (!Ctx || !Ctx->MaliMmioVa || ((SIZE_T)Offset + 4u) > Ctx->MaliMmioBytes) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset), Val);
}

static VOID MmuWaitAsIdle(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId)
{
    ULONG i;
    ULONG stReg = MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_STATUS);
    for (i = 0u; i < 5000u; i++) {
        if ((MmuRead32(Ctx, stReg) & 1u) == 0u) {
            return;
        }
        KeStallExecutionProcessor(2u);
    }
}

static VOID MagiMmuProgramAsLocked(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId, _In_ ULONGLONG RootPa)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
    MagiMmuProgramAs(Ctx, AsId, RootPa);
    KeReleaseSpinLock(&Ctx->AsLock, oldIrql);
}

static VOID MagiMmuFlushAsLocked(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
    MagiMmuFlushAs(Ctx, AsId);
    KeReleaseSpinLock(&Ctx->AsLock, oldIrql);
}

static BOOLEAN APIENTRY MagiMmuSyncUnmaskAllRoutine(_In_opt_ PVOID Context)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Context;
    if (!ctx || !ctx->MaliMmioVa || !ctx->GpuPowered || !ctx->IrqsArmed) {
        return FALSE;
    }
    MmuWrite32(ctx, MALI_REG_MMU_IRQ_CLEAR, 0xFFFFFFFFu);
    MmuWrite32(ctx, MALI_REG_MMU_IRQ_MASK, 0xFFFFFFFFu);
    return TRUE;
}

NTSTATUS MagiMmuInit(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    PHYSICAL_ADDRESS lowAddr;
    PHYSICAL_ADDRESS highAddr;
    PHYSICAL_ADDRESS boundary;

    if (!Ctx) {
        return STATUS_INVALID_PARAMETER;
    }

    lowAddr.QuadPart  = 0;
    highAddr.QuadPart = 0xFFFFFFFFULL; /* 32-bit safe for RK3562 4 GB DRAM */
    boundary.QuadPart = 0;

    /* Allocate shared kernel AS0 L0 root page table (4 KB aligned, Normal Non-Cacheable for ARM64). */
    Ctx->KernelAsRootVa = MmAllocateContiguousMemorySpecifyCache(
        MALI_LPAE_PAGE_SIZE,
        lowAddr,
        highAddr,
        boundary,
        MmWriteCombined);
    if (!Ctx->KernelAsRootVa) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Ctx->KernelAsRootVa, MALI_LPAE_PAGE_SIZE);
    Ctx->KernelAsRootPa = MmGetPhysicalAddress(Ctx->KernelAsRootVa);
    MagiArm64DsbSy();

    InterlockedExchange(&Ctx->PendingMmuUnlockMask, 0);
    InterlockedExchange(&Ctx->AsFaultedMask, 0);
    if (Ctx->MaliMmioVa && Ctx->GpuPowered) {
        MagiMmuProgramAsLocked(Ctx, 0u, (ULONGLONG)Ctx->KernelAsRootPa.QuadPart);
        if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            MagiSyncIrqMsg(Ctx, MagiMmuIrqMessage(Ctx), MagiMmuSyncUnmaskAllRoutine, Ctx);
        }
    }

    Ctx->MmuReady = TRUE;
    return STATUS_SUCCESS;
}

VOID MagiMmuRestoreAllAs(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    BOOLEAN lockSafe;
    KIRQL   oldIrql = PASSIVE_LEVEL;
    ULONG   s;

    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered) {
        return;
    }

    /* DxgkDdiResetDevice may invoke us at IRQL > DISPATCH_LEVEL; never acquire a spinlock or unmask IRQs there. */
    lockSafe = (KeGetCurrentIrql() <= DISPATCH_LEVEL) ? TRUE : FALSE;
    if (lockSafe) {
        KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
    }
    MmuWrite32(Ctx, MALI_REG_MMU_IRQ_CLEAR, 0xFFFFFFFFu);
    if (Ctx->KernelAsRootPa.QuadPart != 0) {
        MagiMmuProgramAs(Ctx, 0u, (ULONGLONG)Ctx->KernelAsRootPa.QuadPart);
    }
    for (s = 1u; s < MAGI_MAX_AS_SLOTS; s++) {
        if ((Ctx->UsedAsMask & (1u << s)) != 0u && Ctx->AsSlotRootPa[s] != 0ULL) {
            MagiMmuProgramAs(Ctx, s, Ctx->AsSlotRootPa[s]);
        }
    }
    InterlockedExchange(&Ctx->PendingMmuUnlockMask, 0);
    InterlockedExchange(&Ctx->AsFaultedMask, 0);
    if (lockSafe) {
        KeReleaseSpinLock(&Ctx->AsLock, oldIrql);
        MagiSyncIrqMsg(Ctx, MagiMmuIrqMessage(Ctx), MagiMmuSyncUnmaskAllRoutine, Ctx);
    }
}

static ULONGLONG * MmuFindTableVaByPa(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG TablePa)
{
    ULONG i;
    for (i = 0u; i < Ctx->PtPoolCount; i++) {
        if ((ULONGLONG)Ctx->PtPoolPa[i].QuadPart == TablePa) {
            return (ULONGLONG *)Ctx->PtPoolVa[i];
        }
    }
    return NULL;
}

static ULONGLONG * MmuGetOrAllocSubtable(_Inout_ PMAGI_ADAPTER_CTX Ctx, _Inout_ ULONGLONG * ParentEntry)
{
    ULONGLONG existing;
    PVOID va;
    PHYSICAL_ADDRESS pa;
    PHYSICAL_ADDRESS lowAddr;
    PHYSICAL_ADDRESS highAddr;
    PHYSICAL_ADDRESS boundary;

    existing = *ParentEntry;
    if (mali_lpae_pte_is_valid(existing)) {
        return MmuFindTableVaByPa(Ctx, mali_lpae_pte_pa(existing));
    }

    if (Ctx->PtPoolCount >= MAGI_MAX_LPAE_PT_PAGES) {
        return NULL;
    }

    lowAddr.QuadPart  = 0;
    highAddr.QuadPart = 0xFFFFFFFFULL;
    boundary.QuadPart = 0;

    va = MmAllocateContiguousMemorySpecifyCache(
        MALI_LPAE_PAGE_SIZE,
        lowAddr,
        highAddr,
        boundary,
        MmWriteCombined);
    if (!va) {
        return NULL;
    }
    RtlZeroMemory(va, MALI_LPAE_PAGE_SIZE);
    /* Ensure zeroed subtable lines reach PoC DRAM BEFORE publishing *ParentEntry to Mali PTW. */
    MagiArm64DsbSy();
    pa = MmGetPhysicalAddress(va);

    Ctx->PtPoolVa[Ctx->PtPoolCount] = va;
    Ctx->PtPoolPa[Ctx->PtPoolCount] = pa;
    Ctx->PtPoolCount++;

    *ParentEntry = mali_lpae_make_table_pte((uint64_t)pa.QuadPart);
    return (ULONGLONG *)va;
}

static NTSTATUS MmuMapPageNoFlush(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONGLONG GpuVa,
    _In_ ULONGLONG PhysPa,
    _In_ mali_lpae_perm_t Perm)
{
    ULONGLONG *l0;
    ULONGLONG *l1;
    ULONGLONG *l2;
    ULONGLONG *l3;

    if (!Ctx || !Ctx->KernelAsRootVa || (GpuVa & 0xFFFULL) != 0ULL || (PhysPa & 0xFFFULL) != 0ULL) {
        return STATUS_INVALID_PARAMETER;
    }

    l0 = (ULONGLONG *)Ctx->KernelAsRootVa;
    l1 = MmuGetOrAllocSubtable(Ctx, &l0[mali_lpae_level_index(GpuVa, 0u)]);
    if (!l1) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    l2 = MmuGetOrAllocSubtable(Ctx, &l1[mali_lpae_level_index(GpuVa, 1u)]);
    if (!l2) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    l3 = MmuGetOrAllocSubtable(Ctx, &l2[mali_lpae_level_index(GpuVa, 2u)]);
    if (!l3) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* AttrIdx=2 (0x88 INNER_OUTER_WB + SH_MIDGARD_INNER) with SH_INNER for Bifrost Shader L1/L2;
     * Bifrost shader stores fault (0xEF MEMORY_ATTRIBUTES_NONCACHEABLE_3) on NC pages (0x48).
     * CPU <-> GPU coherence remains explicit via JS L2 flush + EL1 dc cvac/civac. */
    {
        ULONGLONG pte = mali_lpae_make_page_pte(PhysPa, Perm, MALI_LPAE_ATTR_IDX_GPU_WB, true);
        if (pte == 0ULL) {
            return STATUS_INVALID_PARAMETER;
        }
        l3[mali_lpae_level_index(GpuVa, 3u)] = pte;
    }
    return STATUS_SUCCESS;
}

static VOID MmuUnmapPageNoFlush(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG GpuVa)
{
    ULONGLONG *l0;
    ULONGLONG *l1;
    ULONGLONG *l2;
    ULONGLONG *l3;
    ULONGLONG  e;

    if (!Ctx || !Ctx->KernelAsRootVa) {
        return;
    }

    l0 = (ULONGLONG *)Ctx->KernelAsRootVa;
    e  = l0[mali_lpae_level_index(GpuVa, 0u)];
    if (!mali_lpae_pte_is_valid(e)) return;
    l1 = MmuFindTableVaByPa(Ctx, mali_lpae_pte_pa(e));
    if (!l1) return;

    e = l1[mali_lpae_level_index(GpuVa, 1u)];
    if (!mali_lpae_pte_is_valid(e)) return;
    l2 = MmuFindTableVaByPa(Ctx, mali_lpae_pte_pa(e));
    if (!l2) return;

    e = l2[mali_lpae_level_index(GpuVa, 2u)];
    if (!mali_lpae_pte_is_valid(e)) return;
    l3 = MmuFindTableVaByPa(Ctx, mali_lpae_pte_pa(e));
    if (!l3) return;

    l3[mali_lpae_level_index(GpuVa, 3u)] = MALI_LPAE_TYPE_INVALID;
}

VOID MagiMmuCleanup(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG i;
    ULONG s;
    if (!Ctx) {
        return;
    }
    /* Caller has already quiesced all JM slots (MagiJmStopAllSlotsNoReset) and drained DPCs.
     * Never invoke GPU reset or queue DPCs during post-quiesce teardown. */
    ExAcquireFastMutex(&Ctx->MmuLock);
    /* Unprogram and flush all AS slots BEFORE freeing page tables or unlocking MDLs (also after failed GPU reset). */
    if (Ctx->MaliMmioVa && (Ctx->PmuDomainPowered || Ctx->GpuPowered)) {
        MmuWrite32(Ctx, MALI_REG_MMU_IRQ_MASK, 0u);
        MmuWrite32(Ctx, MALI_REG_MMU_IRQ_CLEAR, 0xFFFFFFFFu);
        for (s = 0u; s < MAGI_MAX_AS_SLOTS; s++) {
            MagiMmuProgramAsLocked(Ctx, s, 0ULL);
            MagiMmuFlushAsLocked(Ctx, s);
        }
    }
    for (i = 0u; i < MAGI_MAX_USER_BOS; i++) {
        if (Ctx->UserBos[i].InUse) {
            if (Ctx->UserBos[i].Mdl) {
                if (!Ctx->UserBos[i].IsReadOnly && Ctx->UserBos[i].SysVa && Ctx->UserBos[i].PageCount > 0u) {
                    SIZE_T bytes = ((SIZE_T)Ctx->UserBos[i].PageCount) << MALI_LPAE_PAGE_SHIFT;
                    MagiArm64CleanInvDcacheRange(Ctx->UserBos[i].SysVa, bytes);
                    KeFlushIoBuffers(Ctx->UserBos[i].Mdl, TRUE, TRUE);
                }
                MmUnlockPages(Ctx->UserBos[i].Mdl);
                IoFreeMdl(Ctx->UserBos[i].Mdl);
                Ctx->UserBos[i].Mdl = NULL;
            }
            Ctx->UserBos[i].InUse          = FALSE;
            Ctx->UserBos[i].IsReadOnly     = FALSE;
            Ctx->UserBos[i].IsGpuOnly      = FALSE;
            Ctx->UserBos[i].Handle         = 0u;
            Ctx->UserBos[i].OwnerProcessId = NULL;
            Ctx->UserBos[i].SysVa          = NULL;
            Ctx->UserBos[i].GpuVa          = 0ULL;
            Ctx->UserBos[i].PageCount      = 0u;
        }
    }
    for (i = 0u; i < Ctx->PtPoolCount; i++) {
        if (Ctx->PtPoolVa[i]) {
            MmFreeContiguousMemory(Ctx->PtPoolVa[i]);
            Ctx->PtPoolVa[i] = NULL;
            Ctx->PtPoolPa[i].QuadPart = 0;
        }
    }
    Ctx->PtPoolCount = 0u;
    if (Ctx->KernelAsRootVa) {
        MmFreeContiguousMemory(Ctx->KernelAsRootVa);
        Ctx->KernelAsRootVa = NULL;
    }
    Ctx->KernelAsRootPa.QuadPart = 0;
    Ctx->ActiveEscapeOwnerPid    = NULL;
    Ctx->MmuReady = FALSE;
    ExReleaseFastMutex(&Ctx->MmuLock);
}

NTSTATUS MagiMmuMapSinglePage(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONGLONG GpuVa,
    _In_ ULONGLONG PhysPa)
{
    NTSTATUS status;
    if (!Ctx) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Ctx->MmuLock);
    status = MmuMapPageNoFlush(Ctx, GpuVa, PhysPa, MALI_LPAE_PERM_RWX);
    if (NT_SUCCESS(status)) {
        MagiArm64DsbSy();
        MagiMmuFlushAsLocked(Ctx, 0u);
    }
    ExReleaseFastMutex(&Ctx->MmuLock);
    return status;
}

VOID MagiMmuUnmapSinglePage(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONGLONG GpuVa)
{
    if (!Ctx) {
        return;
    }
    ExAcquireFastMutex(&Ctx->MmuLock);
    MmuUnmapPageNoFlush(Ctx, GpuVa);
    MagiArm64DsbSy();
    MagiMmuFlushAsLocked(Ctx, 0u);
    ExReleaseFastMutex(&Ctx->MmuLock);
}

VOID MagiMmuFlushUserBosForGpu(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG i;
    if (!Ctx) {
        return;
    }
    ExAcquireFastMutex(&Ctx->MmuLock);
    for (i = 0u; i < MAGI_MAX_USER_BOS; i++) {
        if (Ctx->UserBos[i].InUse && Ctx->UserBos[i].Mdl && !Ctx->UserBos[i].IsGpuOnly) {
            SIZE_T bytes = ((SIZE_T)Ctx->UserBos[i].PageCount) << MALI_LPAE_PAGE_SHIFT;
            /* Clean CPU D-cache to PoC so non-coherent Mali (_CCA=0) observes CPU writes. */
            if (Ctx->UserBos[i].SysVa) {
                MagiArm64CleanDcacheRange(Ctx->UserBos[i].SysVa, bytes);
            }
            KeFlushIoBuffers(Ctx->UserBos[i].Mdl, FALSE, TRUE);
        }
    }
    ExReleaseFastMutex(&Ctx->MmuLock);
}

VOID MagiMmuInvalidateUserBosForCpu(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG i;
    if (!Ctx) {
        return;
    }
    ExAcquireFastMutex(&Ctx->MmuLock);
    for (i = 0u; i < MAGI_MAX_USER_BOS; i++) {
        if (Ctx->UserBos[i].InUse && Ctx->UserBos[i].Mdl &&
            !Ctx->UserBos[i].IsReadOnly && !Ctx->UserBos[i].IsGpuOnly) {
            SIZE_T bytes = ((SIZE_T)Ctx->UserBos[i].PageCount) << MALI_LPAE_PAGE_SHIFT;
            /* Clean+invalidate CPU D-cache so CPU reads fresh DRAM written by non-coherent Mali. */
            if (Ctx->UserBos[i].SysVa) {
                MagiArm64CleanInvDcacheRange(Ctx->UserBos[i].SysVa, bytes);
            }
            KeFlushIoBuffers(Ctx->UserBos[i].Mdl, TRUE, TRUE);
        }
    }
    ExReleaseFastMutex(&Ctx->MmuLock);
}

#define MAGI_CLEANUP_BATCH 64u

VOID MagiMmuCleanupProcessBos(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ HANDLE ProcessId)
{
    ULONG   i;
    ULONG   p;
    PMDL    mdlsToFree[MAGI_CLEANUP_BATCH];
    BOOLEAN roToFree[MAGI_CLEANUP_BATCH];
    BOOLEAN isOwner  = FALSE;
    BOOLEAN stopped  = TRUE;

    if (!Ctx || !ProcessId) {
        return;
    }
    /* Maintain strict global lock order: g_MagiRegistryLock -> JmLock -> ScmiLock -> MmuLock -> AsLock -> ISR. */
    ExAcquireFastMutex(&Ctx->JmLock);

    /* Check AS0 ownership under MmuLock, then release MmuLock BEFORE stopping AS0 jobs (prevents deadlock). */
    ExAcquireFastMutex(&Ctx->MmuLock);
    isOwner = (Ctx->ActiveEscapeOwnerPid == ProcessId) ? TRUE : FALSE;
    ExReleaseFastMutex(&Ctx->MmuLock);

    if (isOwner && Ctx->Started) {
        stopped = MagiJmStopAs0Jobs(Ctx);
        if (!stopped) {
            MagiKmdRamoopsLog(Ctx, "MAGIKMD: StopAs0 fail on process exit\n");
            /* Sever AS0 address translation to UNMAPPED before unlocking process pages (prevents DMA UAF + 0xCB). */
            MagiMmuProgramAsLocked(Ctx, 0u, 0ULL);
            MagiMmuFlushAsLocked(Ctx, 0u);
            InterlockedOr(&Ctx->AsFaultedMask, 1);
        }
    }

    /* Process exiting BOs in bounded 64-entry stack batches so MAGI_MAX_USER_BOS=256 stays stack-safe. */
    for (;;) {
        ULONG   mdlCount = 0u;
        BOOLEAN moreLeft = FALSE;

        ExAcquireFastMutex(&Ctx->MmuLock);
        for (i = 0u; i < MAGI_MAX_USER_BOS; i++) {
            if (Ctx->UserBos[i].InUse && Ctx->UserBos[i].OwnerProcessId == ProcessId) {
                if (mdlCount >= MAGI_CLEANUP_BATCH) {
                    moreLeft = TRUE;
                    break;
                }
                for (p = 0u; p < Ctx->UserBos[i].PageCount; p++) {
                    MmuUnmapPageNoFlush(
                        Ctx,
                        Ctx->UserBos[i].GpuVa + ((ULONGLONG)p << MALI_LPAE_PAGE_SHIFT));
                }
                if (Ctx->UserBos[i].Mdl) {
                    mdlsToFree[mdlCount] = Ctx->UserBos[i].Mdl;
                    roToFree[mdlCount]   = Ctx->UserBos[i].IsReadOnly;
                    mdlCount++;
                    Ctx->UserBos[i].Mdl  = NULL;
                }
                Ctx->UserBos[i].InUse          = FALSE;
                Ctx->UserBos[i].IsReadOnly     = FALSE;
                Ctx->UserBos[i].IsGpuOnly      = FALSE;
                Ctx->UserBos[i].Handle         = 0u;
                Ctx->UserBos[i].OwnerProcessId = NULL;
                Ctx->UserBos[i].SysVa          = NULL;
                Ctx->UserBos[i].GpuVa          = 0ULL;
                Ctx->UserBos[i].PageCount      = 0u;
            }
        }
        /* Flush Mali MMU TLB/L2 BEFORE returning physical pages to the OS (prevents GPU MMU UAF). */
        if (mdlCount > 0u) {
            MagiArm64DsbSy();
            MagiMmuFlushAsLocked(Ctx, 0u);
        }
        if (!moreLeft && Ctx->ActiveEscapeOwnerPid == ProcessId) {
            Ctx->ActiveEscapeOwnerPid = NULL;
        }
        ExReleaseFastMutex(&Ctx->MmuLock);

        /* Invalidate CPU D-cache for writable BOs and unlock/free MDLs strictly after GPU TLB flush. */
        for (i = 0u; i < mdlCount; i++) {
            if (!roToFree[i]) {
                SIZE_T bytes = (SIZE_T)MmGetMdlByteCount(mdlsToFree[i]);
                PVOID  sysVa = MmGetSystemAddressForMdlSafe(mdlsToFree[i], NormalPagePriority | MdlMappingNoExecute);
                if (sysVa && bytes > 0u) {
                    MagiArm64CleanInvDcacheRange(sysVa, bytes);
                    KeFlushIoBuffers(mdlsToFree[i], TRUE, TRUE);
                }
            }
            MmUnlockPages(mdlsToFree[i]);
            IoFreeMdl(mdlsToFree[i]);
        }

        if (!moreLeft) {
            break;
        }
    }

    ExReleaseFastMutex(&Ctx->JmLock);
}

BOOLEAN MagiMmuValidateOwnerGpuVa(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONGLONG GpuVa,
    _In_ HANDLE ProcessId)
{
    ULONG   i;
    BOOLEAN found = FALSE;
    if (!Ctx || GpuVa == 0ULL || !ProcessId) {
        return FALSE;
    }
    ExAcquireFastMutex(&Ctx->MmuLock);
    for (i = 0u; i < MAGI_MAX_USER_BOS; i++) {
        if (Ctx->UserBos[i].InUse && Ctx->UserBos[i].OwnerProcessId == ProcessId) {
            ULONGLONG start = Ctx->UserBos[i].GpuVa;
            ULONGLONG end   = start + ((ULONGLONG)Ctx->UserBos[i].PageCount << MALI_LPAE_PAGE_SHIFT);
            /* Overflow-safe range check (immune to GpuVa + 64 wraparound). */
            if (GpuVa >= start && GpuVa < end && (end - GpuVa) >= 64ULL) {
                found = TRUE;
                break;
            }
        }
    }
    ExReleaseFastMutex(&Ctx->MmuLock);
    return found;
}

/* First-fit GPU VA allocator inside 0x00200000..0x0FE00000 (252 MiB, <= 126 L3 pages) so freed VAs & L3 tables recycle. */
static ULONGLONG MmuAllocUserGpuVaLocked(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG SizeBytes)
{
    const ULONGLONG arenaBase = 0x00200000ULL;
    const ULONGLONG arenaEnd  = 0x0FE00000ULL;
    ULONGLONG cand = arenaBase;
    ULONGLONG span = SizeBytes + MALI_LPAE_PAGE_SIZE; /* 4 KB guard page */
    ULONG iter;

    for (iter = 0u; iter <= MAGI_MAX_USER_BOS; iter++) {
        BOOLEAN overlap = FALSE;
        ULONG i;
        if (cand + span > arenaEnd) {
            return 0ULL;
        }
        for (i = 0u; i < MAGI_MAX_USER_BOS; i++) {
            if (Ctx->UserBos[i].InUse) {
                ULONGLONG bStart = Ctx->UserBos[i].GpuVa;
                ULONGLONG bEnd   = bStart + ((ULONGLONG)Ctx->UserBos[i].PageCount << MALI_LPAE_PAGE_SHIFT) + MALI_LPAE_PAGE_SIZE;
                if (cand < bEnd && (cand + span) > bStart) {
                    cand    = bEnd;
                    overlap = TRUE;
                    break;
                }
            }
        }
        if (!overlap) {
            return cand;
        }
    }
    return 0ULL;
}

NTSTATUS MagiMmuMapUserBuffer(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONGLONG UserVa,
    _In_ ULONGLONG SizeBytes,
    _In_ ULONG Flags,
    _Out_ PULONG OutHandle,
    _Out_ PULONGLONG OutGpuVa)
{
    ULONG            slot;
    ULONG            pageCount;
    ULONG            p;
    PMDL             mdl   = NULL;
    PVOID            sysVa = NULL;
    PPFN_NUMBER      pfns;
    ULONGLONG        baseGpuVa;
    mali_lpae_perm_t perm;
    NTSTATUS         status;

    /* Fail closed if process-exit cleanup callback is unavailable (prevents 0xCB locked-page BSOD). */
    if (!Ctx || !g_MagiProcessNotifyOn || !OutHandle || !OutGpuVa) {
        return STATUS_DEVICE_NOT_READY;
    }
    if ((Flags & ~(MAGI_BO_MAP_FLAG_READONLY | MAGI_BO_MAP_FLAG_EXEC | MAGI_BO_MAP_FLAG_GPU_ONLY)) != 0u ||
        UserVa == 0ULL || (UserVa & 0xFFFULL) != 0ULL ||
        SizeBytes == 0ULL || (SizeBytes & 0xFFFULL) != 0ULL ||
        SizeBytes > (32ULL * 1024ULL * 1024ULL)) {
        return STATUS_INVALID_PARAMETER;
    }

    mdl = IoAllocateMdl((PVOID)(ULONG_PTR)UserVa, (ULONG)SizeBytes, FALSE, FALSE, NULL);
    if (!mdl) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    __try {
        MmProbeAndLockPages(
            mdl,
            UserMode,
            (Flags & MAGI_BO_MAP_FLAG_READONLY) ? IoReadAccess : IoModifyAccess);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        IoFreeMdl(mdl);
        return GetExceptionCode();
    }

    /* Map system VA once for explicit EL1 dc cvac/civac cache maintenance on non-coherent Mali (_CCA=0).
     * Fail closed if system PTE mapping fails so DMA cache maintenance is never silently skipped. */
    sysVa = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
    if (!sysVa) {
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    MagiArm64CleanDcacheRange(sysVa, (SIZE_T)SizeBytes);
    KeFlushIoBuffers(mdl, FALSE, TRUE);

    if ((Flags & MAGI_BO_MAP_FLAG_READONLY) != 0u) {
        perm = (Flags & MAGI_BO_MAP_FLAG_EXEC) ? MALI_LPAE_PERM_RX : MALI_LPAE_PERM_RO;
    } else {
        perm = (Flags & MAGI_BO_MAP_FLAG_EXEC) ? MALI_LPAE_PERM_RWX : MALI_LPAE_PERM_RW;
    }

    ExAcquireFastMutex(&Ctx->MmuLock);
    if (!Ctx->MmuReady) {
        ExReleaseFastMutex(&Ctx->MmuLock);
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return STATUS_DEVICE_NOT_READY;
    }
    /* Strict AS0 single-process isolation: prevent two user processes from co-residing in shared AS0.
     * Commit ActiveEscapeOwnerPid only after mapping succeeds so a failed first BO_MAP does not lock out others. */
    {
        HANDLE curPid = PsGetCurrentProcessId();
        if (Ctx->ActiveEscapeOwnerPid != NULL && Ctx->ActiveEscapeOwnerPid != curPid) {
            ExReleaseFastMutex(&Ctx->MmuLock);
            MmUnlockPages(mdl);
            IoFreeMdl(mdl);
            return STATUS_ACCESS_DENIED;
        }
    }

    for (slot = 0u; slot < MAGI_MAX_USER_BOS; slot++) {
        if (!Ctx->UserBos[slot].InUse) {
            break;
        }
    }
    if (slot >= MAGI_MAX_USER_BOS) {
        ExReleaseFastMutex(&Ctx->MmuLock);
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pageCount = (ULONG)(SizeBytes >> MALI_LPAE_PAGE_SHIFT);
    baseGpuVa = MmuAllocUserGpuVaLocked(Ctx, SizeBytes);
    if (baseGpuVa == 0ULL) {
        ExReleaseFastMutex(&Ctx->MmuLock);
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    pfns = MmGetMdlPfnArray(mdl);

    for (p = 0u; p < pageCount; p++) {
        ULONGLONG pa = ((ULONGLONG)pfns[p]) << MALI_LPAE_PAGE_SHIFT;
        status = MmuMapPageNoFlush(Ctx, baseGpuVa + ((ULONGLONG)p << MALI_LPAE_PAGE_SHIFT), pa, perm);
        if (!NT_SUCCESS(status)) {
            ULONG u;
            for (u = 0u; u < p; u++) {
                MmuUnmapPageNoFlush(Ctx, baseGpuVa + ((ULONGLONG)u << MALI_LPAE_PAGE_SHIFT));
            }
            MagiArm64DsbSy();
            if (!Ctx->GpuResetInProgress) {
                MagiMmuFlushAsLocked(Ctx, 0u);
            }
            ExReleaseFastMutex(&Ctx->MmuLock);
            MmUnlockPages(mdl);
            IoFreeMdl(mdl);
            return status;
        }
    }

    MagiArm64DsbSy();
    if (!Ctx->GpuResetInProgress) {
        MagiMmuFlushAsLocked(Ctx, 0u);
    }

    Ctx->UserBos[slot].InUse          = TRUE;
    Ctx->UserBos[slot].IsReadOnly     = ((Flags & MAGI_BO_MAP_FLAG_READONLY) != 0u) ? TRUE : FALSE;
    Ctx->UserBos[slot].IsGpuOnly      = ((Flags & MAGI_BO_MAP_FLAG_GPU_ONLY) != 0u) ? TRUE : FALSE;
    Ctx->UserBos[slot].Handle         = ++Ctx->NextUserBoHandle;
    if (Ctx->UserBos[slot].Handle == 0u) {
        Ctx->UserBos[slot].Handle     = ++Ctx->NextUserBoHandle;
    }
    Ctx->UserBos[slot].OwnerProcessId = PsGetCurrentProcessId();
    Ctx->ActiveEscapeOwnerPid         = Ctx->UserBos[slot].OwnerProcessId;
    Ctx->UserBos[slot].Mdl            = mdl;
    Ctx->UserBos[slot].SysVa          = sysVa;
    Ctx->UserBos[slot].GpuVa          = baseGpuVa;
    Ctx->UserBos[slot].PageCount      = pageCount;

    *OutHandle = Ctx->UserBos[slot].Handle;
    *OutGpuVa  = baseGpuVa;
    ExReleaseFastMutex(&Ctx->MmuLock);
    return STATUS_SUCCESS;
}

NTSTATUS MagiMmuUnmapUserBuffer(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Handle)
{
    ULONG   i;
    ULONG   p;
    HANDLE  curPid = PsGetCurrentProcessId();
    BOOLEAN found  = FALSE;
    PMDL    mdlToFree  = NULL;
    PVOID   sysVaFree  = NULL;
    SIZE_T  bytesFree  = 0u;
    BOOLEAN roFree     = TRUE;

    if (!Ctx || Handle == 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Caller holds JmLock. Check handle ownership under MmuLock, then stop AS0 OUTSIDE MmuLock (no deadlock). */
    ExAcquireFastMutex(&Ctx->MmuLock);
    for (i = 0u; i < MAGI_MAX_USER_BOS; i++) {
        if (Ctx->UserBos[i].InUse && Ctx->UserBos[i].Handle == Handle &&
            Ctx->UserBos[i].OwnerProcessId == curPid) {
            found = TRUE;
            break;
        }
    }
    ExReleaseFastMutex(&Ctx->MmuLock);
    if (!found) {
        return STATUS_NOT_FOUND;
    }

    if (!MagiJmStopAs0Jobs(Ctx)) {
        MagiKmdRamoopsLog(Ctx, "MAGIKMD: StopAs0 fail on unmap\n");
        return STATUS_DEVICE_BUSY;
    }

    ExAcquireFastMutex(&Ctx->MmuLock);
    for (i = 0u; i < MAGI_MAX_USER_BOS; i++) {
        if (Ctx->UserBos[i].InUse && Ctx->UserBos[i].Handle == Handle &&
            Ctx->UserBos[i].OwnerProcessId == curPid) {
            for (p = 0u; p < Ctx->UserBos[i].PageCount; p++) {
                MmuUnmapPageNoFlush(
                    Ctx,
                    Ctx->UserBos[i].GpuVa + ((ULONGLONG)p << MALI_LPAE_PAGE_SHIFT));
            }
            MagiArm64DsbSy();
            MagiMmuFlushAsLocked(Ctx, 0u);
            mdlToFree                      = Ctx->UserBos[i].Mdl;
            sysVaFree                      = Ctx->UserBos[i].SysVa;
            bytesFree                      = (SIZE_T)Ctx->UserBos[i].PageCount << MALI_LPAE_PAGE_SHIFT;
            roFree                         = Ctx->UserBos[i].IsReadOnly;
            Ctx->UserBos[i].Mdl            = NULL;
            Ctx->UserBos[i].InUse          = FALSE;
            Ctx->UserBos[i].IsReadOnly     = FALSE;
            Ctx->UserBos[i].IsGpuOnly      = FALSE;
            Ctx->UserBos[i].Handle         = 0u;
            Ctx->UserBos[i].OwnerProcessId = NULL;
            Ctx->UserBos[i].SysVa          = NULL;
            Ctx->UserBos[i].GpuVa          = 0ULL;
            Ctx->UserBos[i].PageCount      = 0u;
            {
                BOOLEAN anyLeft = FALSE;
                ULONG k;
                for (k = 0u; k < MAGI_MAX_USER_BOS; k++) {
                    if (Ctx->UserBos[k].InUse) {
                        anyLeft = TRUE;
                        break;
                    }
                }
                if (!anyLeft) {
                    Ctx->ActiveEscapeOwnerPid = NULL;
                }
            }
            ExReleaseFastMutex(&Ctx->MmuLock);
            if (mdlToFree) {
                /* Non-coherent ARM64 (_CCA=0): invalidate CPU D-cache for writable BOs before unlocking
                 * so user-mode reads never observe stale pre-GPU lines even if WAIT_FENCE timed out. */
                if (!roFree && sysVaFree && bytesFree > 0u) {
                    MagiArm64CleanInvDcacheRange(sysVaFree, bytesFree);
                    KeFlushIoBuffers(mdlToFree, TRUE, TRUE);
                }
                MmUnlockPages(mdlToFree);
                IoFreeMdl(mdlToFree);
            }
            return STATUS_SUCCESS;
        }
    }
    ExReleaseFastMutex(&Ctx->MmuLock);

    return STATUS_NOT_FOUND;
}

VOID MagiMmuProgramAs(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG AsId,
    _In_ ULONGLONG RootPageTablePa)
{
    BOOLEAN hwReady;
    if (!Ctx || !Ctx->MaliMmioVa || Ctx->GpuHwResetActive || AsId >= MAGI_MAX_AS_SLOTS) {
        return;
    }
    /* C1: Allow severing an AS to UNMAPPED (RootPageTablePa == 0) whenever PMU domain is powered, even after failed reset. */
    hwReady = (RootPageTablePa == 0ULL) ? (Ctx->PmuDomainPowered || Ctx->GpuPowered) : Ctx->GpuPowered;
    if (!hwReady) {
        return;
    }

    MagiArm64DsbSy();
    MmuWaitAsIdle(Ctx, AsId);

    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_TRANSTAB_LO), (ULONG)(RootPageTablePa & 0xFFFFFFFFu));
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_TRANSTAB_HI), (ULONG)(RootPageTablePa >> 32));
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_MEMATTR_LO), MALI_AS_MEMATTR_DEFAULT_LO);
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_MEMATTR_HI), MALI_AS_MEMATTR_DEFAULT_HI);
    MmuWrite32(
        Ctx,
        MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_TRANSCFG_LO),
        RootPageTablePa ? MALI_AS_TRANSCFG_ADRMODE_AARCH64_4K : MALI_AS_TRANSCFG_ADRMODE_UNMAPPED);
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_TRANSCFG_HI), 0u);
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_COMMAND), MALI_AS_CMD_UPDATE);
    MmuWaitAsIdle(Ctx, AsId);
}

static VOID MagiMmuFlushAsInternal(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId, _In_ BOOLEAN AllowDuringReset)
{
    if (!Ctx || !Ctx->MaliMmioVa || Ctx->GpuHwResetActive ||
        (!AllowDuringReset && Ctx->GpuResetInProgress) ||
        !(Ctx->PmuDomainPowered || Ctx->GpuPowered) || AsId >= MAGI_MAX_AS_SLOTS) {
        return;
    }
    MagiArm64DsbSy();
    MmuWaitAsIdle(Ctx, AsId);
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_LOCKADDR_LO), 0x2Fu); /* Full 48-bit VA range (2^(47+1)) */
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_LOCKADDR_HI), 0u);
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_COMMAND), MALI_AS_CMD_LOCK);
    MmuWaitAsIdle(Ctx, AsId);
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_COMMAND), MALI_AS_CMD_FLUSH_MEM);
    MmuWaitAsIdle(Ctx, AsId);
}

VOID MagiMmuFlushAs(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId)
{
    MagiMmuFlushAsInternal(Ctx, AsId, FALSE);
}

VOID MagiMmuFlushAsForce(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId)
{
    MagiMmuFlushAsInternal(Ctx, AsId, TRUE);
}

typedef struct _MAGI_MMU_SYNC_CTX {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Bits;
} MAGI_MMU_SYNC_CTX;

static BOOLEAN APIENTRY MagiMmuSyncDrainRawRoutine(_In_opt_ PVOID Context)
{
    MAGI_MMU_SYNC_CTX *s = (MAGI_MMU_SYNC_CTX *)Context;
    PMAGI_ADAPTER_CTX  ctx;
    ULONG              raw;
    ULONG              as;

    if (!s || !s->Ctx || !s->Ctx->MaliMmioVa || !s->Ctx->GpuPowered) {
        return FALSE;
    }
    ctx = s->Ctx;
    raw = MmuRead32(ctx, MALI_REG_MMU_IRQ_RAWSTAT);
    if (raw == 0u) {
        return TRUE;
    }
    /* Read latched ASn fault status/address BEFORE clearing MMU_IRQ_CLEAR so hardware cannot overwrite them. */
    for (as = 0u; as < MAGI_MAX_AS_SLOTS; as++) {
        if ((raw & ((1u << as) | (1u << (as + 16u)))) != 0u) {
            ctx->LastMmuFaultStatus = MmuRead32(ctx, MALI_REG_AS_SLOT(as, MALI_REG_AS0_FAULTSTATUS));
            ctx->LastMmuFaultVa     = (ULONGLONG)MmuRead32(ctx, MALI_REG_AS_SLOT(as, MALI_REG_AS0_FAULTADDRESS_LO)) |
                                      ((ULONGLONG)MmuRead32(ctx, MALI_REG_AS_SLOT(as, MALI_REG_AS0_FAULTADDRESS_HI)) << 32);
            s->Bits |= (1u << as);
        }
    }
    /* H2: Publish faulted AS bits to PendingMmuUnlockMask atomically at DIRQL BEFORE clearing MMU_IRQ_CLEAR. */
    if (s->Bits != 0u) {
        InterlockedOr(&ctx->PendingMmuUnlockMask, (LONG)s->Bits);
    }
    MmuWrite32(ctx, MALI_REG_MMU_IRQ_CLEAR, raw);
    InterlockedIncrement64((volatile LONG64 *)&ctx->MmuFaultCount);
    return TRUE;
}

static BOOLEAN APIENTRY MagiMmuSyncReunmaskRoutine(_In_opt_ PVOID Context)
{
    MAGI_MMU_SYNC_CTX *s = (MAGI_MMU_SYNC_CTX *)Context;
    PMAGI_ADAPTER_CTX  ctx;
    ULONG              curMask;

    if (!s || !s->Ctx || !s->Ctx->MaliMmioVa || !s->Ctx->GpuPowered || s->Ctx->GpuResetInProgress) {
        return FALSE;
    }
    ctx = s->Ctx;
    if (ctx->IrqsArmed && !ctx->GpuResetInProgress && s->Bits != 0u) {
        curMask = MmuRead32(ctx, MALI_REG_MMU_IRQ_MASK);
        MmuWrite32(ctx, MALI_REG_MMU_IRQ_MASK, curMask | s->Bits);
    }
    return TRUE;
}

VOID MagiMmuProcessPendingFaultsDpc(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG asMask;
    ULONG unmaskBits = 0u;
    ULONG as;
    KIRQL oldIrql;

    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }

    /* In KMDOD / polled mode, synchronize any RAWSTAT/CLEAR drain with the MMU ISR via MagiSyncIrqMsg. */
    if (!Ctx->FullWddmActive) {
        MAGI_MMU_SYNC_CTX drain;
        drain.Ctx  = Ctx;
        drain.Bits = 0u;
        MagiSyncIrqMsg(Ctx, MagiMmuIrqMessage(Ctx), MagiMmuSyncDrainRawRoutine, &drain);
    }

    /* H1: Acquire AsLock and publish AsFaultedMask BEFORE clearing PendingMmuUnlockMask (zero visibility gap). */
    KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
    asMask = (ULONG)InterlockedCompareExchange(&Ctx->PendingMmuUnlockMask, 0, 0);
    if (asMask != 0u) {
        InterlockedOr(&Ctx->AsFaultedMask, (LONG)asMask);
        InterlockedAnd(&Ctx->PendingMmuUnlockMask, ~(LONG)asMask);
        for (as = 0u; as < MAGI_MAX_AS_SLOTS; as++) {
            if ((asMask & (1u << as)) != 0u) {
                MagiMmuProgramAs(Ctx, as, 0ULL);
                unmaskBits |= (1u << as) | (1u << (as + 16u));
            }
        }
    }
    KeReleaseSpinLock(&Ctx->AsLock, oldIrql);

    /* Re-unmask ONLY the recovered AS bits synchronized at DIRQL with MagiMmuHandleIrq / MagiSyncMaskIrqsRoutine. */
    if (unmaskBits != 0u) {
        MAGI_MMU_SYNC_CTX re;
        re.Ctx  = Ctx;
        re.Bits = unmaskBits;
        MagiSyncIrqMsg(Ctx, MagiMmuIrqMessage(Ctx), MagiMmuSyncReunmaskRoutine, &re);
    }
}

BOOLEAN MagiMmuHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG status;
    ULONG as;
    ULONG asMask = 0u;
    ULONG maskBits = 0u;

    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered) {
        return FALSE;
    }

    status = MmuRead32(Ctx, MALI_REG_MMU_IRQ_STATUS);
    if (status == 0u) {
        return FALSE;
    }

    /* Mask faulted AS bits at DIRQL and defer ASn_COMMAND UNLOCK to DPC under AsLock (zero DIRQL/DISPATCH race). */
    for (as = 0u; as < MAGI_MAX_AS_SLOTS; as++) {
        ULONG bits = (1u << as) | (1u << (as + 16u));
        if ((status & bits) != 0u) {
            Ctx->LastMmuFaultStatus = MmuRead32(Ctx, MALI_REG_AS_SLOT(as, MALI_REG_AS0_FAULTSTATUS));
            Ctx->LastMmuFaultVa     = (ULONGLONG)MmuRead32(Ctx, MALI_REG_AS_SLOT(as, MALI_REG_AS0_FAULTADDRESS_LO)) |
                                      ((ULONGLONG)MmuRead32(Ctx, MALI_REG_AS_SLOT(as, MALI_REG_AS0_FAULTADDRESS_HI)) << 32);
            asMask   |= (1u << as);
            maskBits |= bits;
        }
    }
    if (maskBits != 0u) {
        ULONG curMask = MmuRead32(Ctx, MALI_REG_MMU_IRQ_MASK);
        MmuWrite32(Ctx, MALI_REG_MMU_IRQ_MASK, curMask & ~maskBits);
    }
    /* L1: Publish PendingMmuUnlockMask and PendingDpc BEFORE clearing MMU_IRQ_CLEAR. */
    if (asMask != 0u) {
        InterlockedOr(&Ctx->PendingMmuUnlockMask, (LONG)asMask);
        InterlockedExchange(&Ctx->PendingDpc, 1);
    }
    MmuWrite32(Ctx, MALI_REG_MMU_IRQ_CLEAR, status);
    InterlockedIncrement64((volatile LONG64 *)&Ctx->MmuFaultCount);
    return TRUE;
}
