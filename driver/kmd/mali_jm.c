/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Arm Mali Bifrost 3-Engine Job Manager (JS0 Fragment, JS1 Vertex/Tiler, JS2 Compute)
 * hardware submission, ISR/DPC completion, soft-stop preemption, and TDR reset.
 */

#include "magikmd.h"
#include "../mali-import/mali_bifrost_jc.h"

#define MALI_JS_CMD_NOP          0x00u
#define MALI_JS_CMD_START        0x01u
#define MALI_JS_CMD_SOFT_STOP    0x02u
#define MALI_JS_CMD_HARD_STOP    0x03u

#define MALI_JS_CFG_START_FLUSH_CLEAN_INVALIDATE  (3u << 8)
#define MALI_JS_CFG_END_FLUSH_CLEAN_INVALIDATE    (3u << 12)
#define MALI_JS_CFG_THREAD_PRI_DEFAULT            (8u << 16)

static __inline ULONG JmRead32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset)
{
    if (!Ctx || !Ctx->MaliMmioVa || (SIZE_T)(Offset + 4u) > Ctx->MaliMmioBytes) {
        return 0u;
    }
    Ctx->MmIoReadCount++;
    return READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset));
}

static __inline VOID JmWrite32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset, _In_ ULONG Val)
{
    if (!Ctx || !Ctx->MaliMmioVa || (SIZE_T)(Offset + 4u) > Ctx->MaliMmioBytes) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset), Val);
}

VOID MagiJmInit(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG s;
    if (!Ctx) {
        return;
    }

    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        Ctx->JmSlots[s].LastSubmittedFence = 0u;
        Ctx->JmSlots[s].LastCompletedFence = 0u;
        Ctx->JmSlots[s].InFlight           = FALSE;
        Ctx->JmSlots[s].FaultCount         = 0u;
    }

    if (Ctx->MaliMmioVa && Ctx->GpuPowered) {
        JmWrite32(Ctx, MALI_REG_JOB_IRQ_CLEAR, 0xFFFFFFFFu);
        /* Unmask DONE [2:0] and FAILED [18:16] for JS0..JS2. */
        JmWrite32(Ctx, MALI_REG_JOB_IRQ_MASK, 0x00070007u);
    }
}

NTSTATUS MagiJmSubmitJobChain(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG AsId,
    _In_ ULONGLONG JcGpuVa,
    _In_ ULONGLONG AffinityMask,
    _In_ ULONG FenceId)
{
    ULONG cfg;

    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES || AsId >= MAGI_MAX_AS_SLOTS) {
        return STATUS_INVALID_PARAMETER;
    }

    Ctx->JmSlots[Slot].LastSubmittedFence = FenceId;
    Ctx->JmSubmitCount++;

    /* Software-retire immediately if hardware GPU MMIO is absent (e.g. QEMU). */
    if (!Ctx->MaliMmioVa || !Ctx->GpuPowered || JcGpuVa == 0ULL) {
        Ctx->JmSlots[Slot].LastCompletedFence = FenceId;
        Ctx->JmSlots[Slot].InFlight           = FALSE;
        return STATUS_SUCCESS;
    }

    if (AffinityMask == 0ULL) {
        AffinityMask = Ctx->Caps.shader_present ? Ctx->Caps.shader_present : 1ULL;
    }

    cfg = (AsId & 0xFu) |
          MALI_JS_CFG_START_FLUSH_CLEAN_INVALIDATE |
          MALI_JS_CFG_END_FLUSH_CLEAN_INVALIDATE |
          MALI_JS_CFG_THREAD_PRI_DEFAULT;

    Ctx->JmSlots[Slot].InFlight = TRUE;
    JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_HEAD_NEXT_LO), (ULONG)(JcGpuVa & 0xFFFFFFFFu));
    JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_HEAD_NEXT_HI), (ULONG)(JcGpuVa >> 32));
    JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_AFFINITY_NEXT_LO), (ULONG)(AffinityMask & 0xFFFFFFFFu));
    JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_AFFINITY_NEXT_HI), (ULONG)(AffinityMask >> 32));
    JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_CONFIG_NEXT), cfg);
    JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_COMMAND_NEXT), MALI_JS_CMD_START);

    return STATUS_SUCCESS;
}

VOID MagiJmStopSlot(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot, _In_ BOOLEAN HardStop)
{
    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered || Slot >= MAGI_NUM_GPU_NODES) {
        return;
    }
    JmWrite32(
        Ctx,
        MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_COMMAND),
        HardStop ? MALI_JS_CMD_HARD_STOP : MALI_JS_CMD_SOFT_STOP);
    Ctx->JmSlots[Slot].InFlight = FALSE;
}

NTSTATUS MagiRunGpuHardwareSelftest(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _Out_ magi_gpu_selftest_reply_t * Reply)
{
    PHYSICAL_ADDRESS          lowAddr;
    PHYSICAL_ADDRESS          highAddr;
    PHYSICAL_ADDRESS          boundary;
    UCHAR                    *boVa;
    PHYSICAL_ADDRESS          boPa;
    const ULONGLONG           gpuVa    = 0x00010000ULL;
    const ULONGLONG           expMagic = 0x4D41474952353632ULL; /* "MAGIR562" */
    mali_v7_write_value_job_t *j0;
    mali_v7_write_value_job_t *j1;
    volatile ULONGLONG        *outMagic;
    volatile ULONGLONG        *outCycles;
    NTSTATUS                  status;
    ULONG                     fence;
    ULONG                     i;

    if (!Ctx || !Reply) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(Reply, sizeof(*Reply));
    Reply->expected_magic  = expMagic;
    Reply->mmu_fault_count = (uint32_t)Ctx->MmuFaultCount;

    if (!Ctx->MaliMmioVa || !Ctx->GpuPowered || !Ctx->MmuReady) {
        return STATUS_DEVICE_NOT_READY;
    }

    lowAddr.QuadPart  = 0;
    highAddr.QuadPart = 0xFFFFFFFFULL;
    boundary.QuadPart = 0;

    boVa = (UCHAR *)MmAllocateContiguousMemorySpecifyCache(4096u, lowAddr, highAddr, boundary, MmNonCached);
    if (!boVa) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(boVa, 4096u);
    boPa = MmGetPhysicalAddress(boVa);

    status = MagiMmuMapSinglePage(Ctx, gpuVa, (ULONGLONG)boPa.QuadPart);
    if (!NT_SUCCESS(status)) {
        MmFreeContiguousMemory(boVa);
        return status;
    }

    /* Pack two chained Bifrost v7 Write Value Jobs: IMM_64 magic + live GPU Cycle Counter. */
    j0 = (mali_v7_write_value_job_t *)(boVa + 0x000u);
    j1 = (mali_v7_write_value_job_t *)(boVa + 0x040u);
    mali_v7_pack_write_value_job(j0, 1u, 0u, gpuVa + 0x100ULL, MALI_V7_WRITE_VAL_IMM_64, expMagic, gpuVa + 0x040ULL);
    mali_v7_pack_write_value_job(j1, 2u, 1u, gpuVa + 0x108ULL, MALI_V7_WRITE_VAL_CYCLE_COUNTER, 0ULL, 0ULL);
    KeMemoryBarrier();

    fence = ++Ctx->NextEscapeFence;
    status = MagiJmSubmitJobChain(Ctx, 1u, 0u, gpuVa, 0ULL, fence);
    if (NT_SUCCESS(status)) {
        for (i = 0u; i < 5000u; i++) {
            ULONG raw = JmRead32(Ctx, MALI_REG_JOB_IRQ_RAWSTAT);
            if (!Ctx->JmSlots[1].InFlight || (raw & ((1u << 1) | (1u << 17))) != 0u) {
                if ((raw & ((1u << 1) | (1u << 17))) != 0u) {
                    JmWrite32(Ctx, MALI_REG_JOB_IRQ_CLEAR, raw & ((1u << 1) | (1u << 17)));
                }
                break;
            }
            KeStallExecutionProcessor(10u);
            Reply->elapsed_us += 10u;
        }
    }

    KeMemoryBarrier();
    outMagic  = (volatile ULONGLONG *)(boVa + 0x100u);
    outCycles = (volatile ULONGLONG *)(boVa + 0x108u);

    Reply->observed_magic    = *outMagic;
    Reply->gpu_cycle_counter = *outCycles;
    Reply->js_status         = JmRead32(Ctx, MALI_REG_JS_SLOT(1u, MALI_REG_JS0_STATUS));
    Reply->mmu_fault_count   = (uint32_t)Ctx->MmuFaultCount;
    Reply->passed            = (Reply->observed_magic == expMagic) ? 1u : 0u;

    MmFreeContiguousMemory(boVa);
    return STATUS_SUCCESS;
}

BOOLEAN MagiJmHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG status;
    ULONG s;

    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered) {
        return FALSE;
    }

    status = JmRead32(Ctx, MALI_REG_JOB_IRQ_STATUS);
    if (status == 0u) {
        return FALSE;
    }

    JmWrite32(Ctx, MALI_REG_JOB_IRQ_CLEAR, status);

    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        BOOLEAN done   = ((status & (1u << s)) != 0u) ? TRUE : FALSE;
        BOOLEAN failed = ((status & (1u << (s + 16u))) != 0u) ? TRUE : FALSE;
        if (done || failed) {
            if (failed) {
                Ctx->JmSlots[s].FaultCount++;
                Ctx->JmSlots[s].LastStatus = JmRead32(Ctx, MALI_REG_JS_SLOT(s, MALI_REG_JS0_STATUS));
            }
            Ctx->JmSlots[s].LastCompletedFence = Ctx->JmSlots[s].LastSubmittedFence;
            Ctx->JmSlots[s].InFlight           = FALSE;

            if (Ctx->FullWddmActive && Ctx->Dxgk.DxgkCbNotifyInterrupt) {
                DXGKARGCB_NOTIFY_INTERRUPT_DATA note;
                RtlZeroMemory(&note, sizeof(note));
                note.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
                note.DmaCompleted.SubmissionFenceId = Ctx->JmSlots[s].LastCompletedFence;
                note.DmaCompleted.NodeOrdinal       = s;
                note.DmaCompleted.EngineOrdinal     = 0u;
                Ctx->Dxgk.DxgkCbNotifyInterrupt(Ctx->Dxgk.DeviceHandle, &note);
                Ctx->PendingDpc = TRUE;
            }
        }
    }

    return TRUE;
}
