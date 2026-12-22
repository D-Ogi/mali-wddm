/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Arm Mali Bifrost/Valhall 4-level AArch64 LPAE GPU MMU hardware programming (AS0..AS7).
 * Uses pure-C11 PTE encoders from mali_lpae.c and catalog offsets from mali_regs.generated.h.
 */

#include "magikmd.h"
#include "mali_lpae.h"

/* Arm Mali Bifrost AS_COMMAND values. */
#define MALI_AS_CMD_NOP          0x00u
#define MALI_AS_CMD_UPDATE       0x01u
#define MALI_AS_CMD_LOCK         0x02u
#define MALI_AS_CMD_UNLOCK       0x03u
#define MALI_AS_CMD_FLUSH_PT     0x04u
#define MALI_AS_CMD_FLUSH_MEM    0x05u

/* AArch64 4 KB granule translation mode in AS_TRANSCFG_LO[3:0]. */
#define MALI_AS_TRANSCFG_ADRMODE_AARCH64_4K  0x06u
#define MALI_AS_TRANSCFG_ADRMODE_UNMAPPED    0x02u

/* Standard Mali MAIR table (Attr0=Device, Attr1=NC, Attr2=WB-RA-WA, Attr3=WT). */
#define MALI_AS_MEMATTR_DEFAULT_LO  0x44488800u
#define MALI_AS_MEMATTR_DEFAULT_HI  0x00000088u

static __inline ULONG MmuRead32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset)
{
    if (!Ctx || !Ctx->MaliMmioVa || (SIZE_T)(Offset + 4u) > Ctx->MaliMmioBytes) {
        return 0u;
    }
    Ctx->MmIoReadCount++;
    return READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset));
}

static __inline VOID MmuWrite32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset, _In_ ULONG Val)
{
    if (!Ctx || !Ctx->MaliMmioVa || (SIZE_T)(Offset + 4u) > Ctx->MaliMmioBytes) {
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

    /* Allocate shared kernel AS0 L0 root page table (4 KB aligned). */
    Ctx->KernelAsRootVa = MmAllocateContiguousMemorySpecifyCache(
        MALI_LPAE_PAGE_SIZE,
        lowAddr,
        highAddr,
        boundary,
        MmCached);
    if (!Ctx->KernelAsRootVa) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Ctx->KernelAsRootVa, MALI_LPAE_PAGE_SIZE);
    Ctx->KernelAsRootPa = MmGetPhysicalAddress(Ctx->KernelAsRootVa);

    if (Ctx->MaliMmioVa && Ctx->GpuPowered) {
        MmuWrite32(Ctx, MALI_REG_MMU_IRQ_CLEAR, 0xFFFFFFFFu);
        MmuWrite32(Ctx, MALI_REG_MMU_IRQ_MASK, 0xFFFFFFFFu);
        MagiMmuProgramAs(Ctx, 0u, (ULONGLONG)Ctx->KernelAsRootPa.QuadPart);
    }

    Ctx->MmuReady = TRUE;
    return STATUS_SUCCESS;
}

VOID MagiMmuCleanup(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    if (!Ctx) {
        return;
    }
    if (Ctx->MaliMmioVa && Ctx->GpuPowered) {
        MmuWrite32(Ctx, MALI_REG_MMU_IRQ_MASK, 0u);
        MmuWrite32(Ctx, MALI_REG_MMU_IRQ_CLEAR, 0xFFFFFFFFu);
    }
    if (Ctx->KernelAsL3Va) {
        MmFreeContiguousMemory(Ctx->KernelAsL3Va);
        Ctx->KernelAsL3Va = NULL;
    }
    if (Ctx->KernelAsL2Va) {
        MmFreeContiguousMemory(Ctx->KernelAsL2Va);
        Ctx->KernelAsL2Va = NULL;
    }
    if (Ctx->KernelAsL1Va) {
        MmFreeContiguousMemory(Ctx->KernelAsL1Va);
        Ctx->KernelAsL1Va = NULL;
    }
    if (Ctx->KernelAsRootVa) {
        MmFreeContiguousMemory(Ctx->KernelAsRootVa);
        Ctx->KernelAsRootVa = NULL;
    }
    Ctx->KernelAsRootPa.QuadPart = 0;
    Ctx->MmuReady = FALSE;
}

NTSTATUS MagiMmuMapSinglePage(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONGLONG GpuVa,
    _In_ ULONGLONG PhysPa)
{
    PHYSICAL_ADDRESS lowAddr;
    PHYSICAL_ADDRESS highAddr;
    PHYSICAL_ADDRESS boundary;
    ULONGLONG       *l0;
    ULONGLONG       *l1;
    ULONGLONG       *l2;
    ULONGLONG       *l3;
    ULONG            i0, i1, i2, i3;

    if (!Ctx || !Ctx->KernelAsRootVa || (GpuVa & 0xFFFULL) != 0ULL || (PhysPa & 0xFFFULL) != 0ULL) {
        return STATUS_INVALID_PARAMETER;
    }

    lowAddr.QuadPart  = 0;
    highAddr.QuadPart = 0xFFFFFFFFULL;
    boundary.QuadPart = 0;

    if (!Ctx->KernelAsL1Va) {
        Ctx->KernelAsL1Va = MmAllocateContiguousMemorySpecifyCache(MALI_LPAE_PAGE_SIZE, lowAddr, highAddr, boundary, MmNonCached);
        if (!Ctx->KernelAsL1Va) return STATUS_INSUFFICIENT_RESOURCES;
        RtlZeroMemory(Ctx->KernelAsL1Va, MALI_LPAE_PAGE_SIZE);
    }
    if (!Ctx->KernelAsL2Va) {
        Ctx->KernelAsL2Va = MmAllocateContiguousMemorySpecifyCache(MALI_LPAE_PAGE_SIZE, lowAddr, highAddr, boundary, MmNonCached);
        if (!Ctx->KernelAsL2Va) return STATUS_INSUFFICIENT_RESOURCES;
        RtlZeroMemory(Ctx->KernelAsL2Va, MALI_LPAE_PAGE_SIZE);
    }
    if (!Ctx->KernelAsL3Va) {
        Ctx->KernelAsL3Va = MmAllocateContiguousMemorySpecifyCache(MALI_LPAE_PAGE_SIZE, lowAddr, highAddr, boundary, MmNonCached);
        if (!Ctx->KernelAsL3Va) return STATUS_INSUFFICIENT_RESOURCES;
        RtlZeroMemory(Ctx->KernelAsL3Va, MALI_LPAE_PAGE_SIZE);
    }

    i0 = mali_lpae_level_index(GpuVa, 0u);
    i1 = mali_lpae_level_index(GpuVa, 1u);
    i2 = mali_lpae_level_index(GpuVa, 2u);
    i3 = mali_lpae_level_index(GpuVa, 3u);

    l0 = (ULONGLONG *)Ctx->KernelAsRootVa;
    l1 = (ULONGLONG *)Ctx->KernelAsL1Va;
    l2 = (ULONGLONG *)Ctx->KernelAsL2Va;
    l3 = (ULONGLONG *)Ctx->KernelAsL3Va;

    l0[i0] = mali_lpae_make_table_pte((uint64_t)MmGetPhysicalAddress(Ctx->KernelAsL1Va).QuadPart);
    l1[i1] = mali_lpae_make_table_pte((uint64_t)MmGetPhysicalAddress(Ctx->KernelAsL2Va).QuadPart);
    l2[i2] = mali_lpae_make_table_pte((uint64_t)MmGetPhysicalAddress(Ctx->KernelAsL3Va).QuadPart);
    /* Attr index 1 = Normal Non-Cacheable so GPU writes are immediately visible to CPU without D-cache flush. */
    l3[i3] = mali_lpae_make_page_pte(PhysPa, MALI_LPAE_PERM_RWX, 1u, FALSE);

    KeMemoryBarrier();
    MagiMmuFlushAs(Ctx, 0u);
    return STATUS_SUCCESS;
}

VOID MagiMmuProgramAs(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG AsId,
    _In_ ULONGLONG RootPageTablePa)
{
    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered || AsId >= MAGI_MAX_AS_SLOTS) {
        return;
    }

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

VOID MagiMmuFlushAs(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId)
{
    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered || AsId >= MAGI_MAX_AS_SLOTS) {
        return;
    }
    MmuWaitAsIdle(Ctx, AsId);
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_LOCKADDR_LO), 0x37u); /* Full 48-bit VA range */
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_LOCKADDR_HI), 0u);
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_COMMAND), MALI_AS_CMD_LOCK);
    MmuWaitAsIdle(Ctx, AsId);
    MmuWrite32(Ctx, MALI_REG_AS_SLOT(AsId, MALI_REG_AS0_COMMAND), MALI_AS_CMD_FLUSH_MEM);
    MmuWaitAsIdle(Ctx, AsId);
}

BOOLEAN MagiMmuHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG status;
    ULONG as;

    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered) {
        return FALSE;
    }

    status = MmuRead32(Ctx, MALI_REG_MMU_IRQ_STATUS);
    if (status == 0u) {
        return FALSE;
    }

    MmuWrite32(Ctx, MALI_REG_MMU_IRQ_CLEAR, status);
    Ctx->MmuFaultCount++;

    for (as = 0u; as < MAGI_MAX_AS_SLOTS; as++) {
        if ((status & ((1u << as) | (1u << (as + 16u)))) != 0u) {
            Ctx->LastMmuFaultStatus = MmuRead32(Ctx, MALI_REG_AS_SLOT(as, MALI_REG_AS0_FAULTSTATUS));
            Ctx->LastMmuFaultVa     = (ULONGLONG)MmuRead32(Ctx, MALI_REG_AS_SLOT(as, MALI_REG_AS0_FAULTADDRESS_LO)) |
                                      ((ULONGLONG)MmuRead32(Ctx, MALI_REG_AS_SLOT(as, MALI_REG_AS0_FAULTADDRESS_HI)) << 32);
            /* Unblock MMU faulted address space so GPU never deadlocks. */
            MmuWrite32(Ctx, MALI_REG_AS_SLOT(as, MALI_REG_AS0_COMMAND), MALI_AS_CMD_UNLOCK);
        }
    }
    return TRUE;
}
