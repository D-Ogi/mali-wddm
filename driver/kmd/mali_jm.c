/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Arm Mali Bifrost 3-Engine Job Manager (JS0 Fragment, JS1 Vertex/Tiler, JS2 Compute)
 * hardware submission, ISR/DPC completion, soft-stop preemption, and TDR reset.
 */

#include "magikmd.h"
#include "../mali-import/mali_bifrost_jc.h"

#define MALI_JS_CMD_START        0x01u
#define MALI_JS_CMD_SOFT_STOP    0x02u
#define MALI_JS_CMD_HARD_STOP    0x03u

#define MALI_JS_CFG_START_FLUSH_CLEAN_INVALIDATE  (3u << 8)
#define MALI_JS_CFG_END_FLUSH_CLEAN_INVALIDATE    (3u << 12)
#define MALI_JS_CFG_THREAD_PRI_DEFAULT            (8u << 16)

static __inline ULONG JmRead32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset)
{
    if (!Ctx || !Ctx->MaliMmioVa || ((SIZE_T)Offset + 4u) > Ctx->MaliMmioBytes) {
        return 0u;
    }
    InterlockedIncrement64((volatile LONG64 *)&Ctx->MmIoReadCount);
    return READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset));
}

static __inline VOID JmWrite32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset, _In_ ULONG Val)
{
    if (!Ctx || !Ctx->MaliMmioVa || ((SIZE_T)Offset + 4u) > Ctx->MaliMmioBytes) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset), Val);
}

NTSTATUS MagiJmAllocPendingRings(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG s;
    if (!Ctx) {
        return STATUS_INVALID_PARAMETER;
    }
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        MAGI_JM_PENDING_ITEM *buf = (MAGI_JM_PENDING_ITEM *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            (SIZE_T)MAGI_JM_PENDING_INIT_CAP * sizeof(MAGI_JM_PENDING_ITEM),
            MAGI_POOL_TAG);
        if (!buf) {
            MagiJmFreePendingRings(Ctx);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Ctx->JmSlots[s].Pending      = buf;
        Ctx->JmSlots[s].PendingCap   = MAGI_JM_PENDING_INIT_CAP;
        Ctx->JmSlots[s].PendingHead  = 0u;
        Ctx->JmSlots[s].PendingTail  = 0u;
        Ctx->JmSlots[s].PendingCount = 0u;
    }
    return STATUS_SUCCESS;
}

VOID MagiJmFreePendingRings(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG s;
    if (!Ctx) {
        return;
    }
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        if (Ctx->JmSlots[s].Pending) {
            ExFreePoolWithTag(Ctx->JmSlots[s].Pending, MAGI_POOL_TAG);
            Ctx->JmSlots[s].Pending = NULL;
        }
        Ctx->JmSlots[s].PendingCap   = 0u;
        Ctx->JmSlots[s].PendingHead  = 0u;
        Ctx->JmSlots[s].PendingTail  = 0u;
        Ctx->JmSlots[s].PendingCount = 0u;
    }
}

static VOID MagiJmRecordEscapeFailureAtDirql(
    _Inout_ MAGI_JM_SLOT_STATE * St,
    _In_ ULONG Fence,
    _In_ ULONG FaultStatus)
{
    if (!St || Fence == 0u) {
        return;
    }
    St->FailedEscapeFences[St->FailedEscapeHead] = Fence;
    St->FailedEscapeStatus[St->FailedEscapeHead] = (FaultStatus != 0u) ? FaultStatus : 0x04u;
    St->FailedEscapeHead = (St->FailedEscapeHead + 1u) % MAGI_JM_FAILED_ESCAPE_CAP;
}

static BOOLEAN MagiJmLookupEscapeFailureAtDirql(
    _In_ const MAGI_JM_SLOT_STATE * St,
    _In_ ULONG TargetFence,
    _Out_ PULONG OutFaultStatus)
{
    ULONG i;
    if (!St || TargetFence == 0u || !OutFaultStatus) {
        return FALSE;
    }
    for (i = 0u; i < MAGI_JM_FAILED_ESCAPE_CAP; i++) {
        if (St->FailedEscapeFences[i] == TargetFence) {
            *OutFaultStatus = St->FailedEscapeStatus[i];
            return TRUE;
        }
    }
    return FALSE;
}

static ULONG MagiJmClearPendingAtDirql(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _Out_opt_ PBOOLEAN OutHadPending)
{
    MAGI_JM_SLOT_STATE *st = &Ctx->JmSlots[Slot];
    BOOLEAN             had = FALSE;
    ULONG               lastFence = 0u;

    while (st->Pending && st->PendingCap > 0u && st->PendingCount > 0u) {
        MAGI_JM_PENDING_ITEM item = st->Pending[st->PendingHead];
        st->PendingHead = (st->PendingHead + 1u) % st->PendingCap;
        st->PendingCount--;
        lastFence = item.FenceId;
        had = TRUE;
    }
    st->PendingHead  = 0u;
    st->PendingTail  = 0u;
    st->PendingCount = 0u;
    if (OutHadPending) {
        *OutHadPending = had;
    }
    return lastFence;
}

static VOID MagiJmNotifyWddmFenceAtDirql(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG FenceId,
    _In_ BOOLEAN QueueDpcNow)
{
    if (Ctx->FullWddmActive && Ctx->Dxgk.DxgkCbNotifyInterrupt) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA note;
        RtlZeroMemory(&note, sizeof(note));
        note.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        note.DmaCompleted.SubmissionFenceId = FenceId;
        note.DmaCompleted.NodeOrdinal       = Slot;
        note.DmaCompleted.EngineOrdinal     = 0u;
        Ctx->Dxgk.DxgkCbNotifyInterrupt(Ctx->Dxgk.DeviceHandle, &note);
        if (QueueDpcNow && Ctx->Dxgk.DxgkCbQueueDpc) {
            (VOID)Ctx->Dxgk.DxgkCbQueueDpc(Ctx->Dxgk.DeviceHandle);
        }
    }
}

static VOID MagiJmDrainPendingAtDirql(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ BOOLEAN QueueDpcNow)
{
    MAGI_JM_SLOT_STATE *st = &Ctx->JmSlots[Slot];

    while (!Ctx->GpuResetInProgress && !st->InFlight && !st->Stopping && !st->OverflowLatched &&
           st->Pending && st->PendingCap > 0u && st->PendingCount > 0u) {
        MAGI_JM_PENDING_ITEM item = st->Pending[st->PendingHead];
        if (!item.IsSwRetire && MagiIsAdmittedHwUnpowered(Ctx)) {
            /* C2/M1: Keep real HW WDDM command buffers queued while admitted GPU is unpowered/mid-reset. */
            break;
        }
        if (!item.IsSwRetire && Ctx->MaliMmioVa && Ctx->GpuPowered && item.JcGpuVa != 0ULL) {
            ULONG   cfg;
            BOOLEAN asValid = (item.AsId >= 1u && item.AsId < MAGI_MAX_AS_SLOTS &&
                               Ctx->AsGeneration[item.AsId] == item.AsGeneration &&
                               Ctx->AsSlotRootPa[item.AsId] != 0ULL)
                                  ? TRUE
                                  : FALSE;
            if (!asValid) {
                /* C1/H1: Unbound (AsId==0) or evicted while queued; defer to DPC under AsLock (skip during reset/unpowered). */
                st->Pending[st->PendingHead].AsId         = 0u;
                st->Pending[st->PendingHead].AsGeneration = 0u;
                if (!Ctx->GpuResetInProgress && !MagiIsAdmittedHwUnpowered(Ctx)) {
                    InterlockedExchange(&Ctx->PendingDeferredAsBind, 1);
                    InterlockedExchange(&Ctx->PendingDpc, 1);
                    if (QueueDpcNow && Ctx->Dxgk.DxgkCbQueueDpc) {
                        (VOID)Ctx->Dxgk.DxgkCbQueueDpc(Ctx->Dxgk.DeviceHandle);
                    }
                }
                break;
            }
            {
                LONG faultBits = InterlockedCompareExchange(&Ctx->AsFaultedMask, 0, 0) |
                                 InterlockedCompareExchange(&Ctx->PendingMmuUnlockMask, 0, 0);
                if ((faultBits & (LONG)(1u << item.AsId)) != 0) {
                    /* C1/H1: Defer launch until DPC unlocks/reprograms faulted AS; only queue DPC when idle and powered. */
                    if (!Ctx->GpuResetInProgress && !MagiIsAdmittedHwUnpowered(Ctx) &&
                        InterlockedCompareExchange(&Ctx->AsActiveCount[item.AsId], 0, 0) == 0) {
                        InterlockedExchange(&Ctx->PendingDeferredAsBind, 1);
                        InterlockedExchange(&Ctx->PendingDpc, 1);
                        if (QueueDpcNow && Ctx->Dxgk.DxgkCbQueueDpc) {
                            (VOID)Ctx->Dxgk.DxgkCbQueueDpc(Ctx->Dxgk.DeviceHandle);
                        }
                    }
                    break;
                }
            }
            if (JmRead32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_COMMAND_NEXT)) != 0u) {
                break;
            }
            st->PendingHead = (st->PendingHead + 1u) % st->PendingCap;
            st->PendingCount--;

            /* C1: AsActiveCount counts ONLY currently InFlight HW jobs (at most 3 across 7 AS slots). */
            InterlockedIncrement(&Ctx->AsActiveCount[item.AsId]);

            cfg = (item.AsId & 0xFu) |
                  MALI_JS_CFG_START_FLUSH_CLEAN_INVALIDATE |
                  MALI_JS_CFG_END_FLUSH_CLEAN_INVALIDATE |
                  MALI_JS_CFG_THREAD_PRI_DEFAULT;
            st->LastSubmittedWddmFence = item.FenceId;
            st->BoundAsId              = item.AsId;
            st->BoundProcessSeq        = item.ProcessSeq;
            st->InFlight               = TRUE;
            st->IsWddmSubmission       = TRUE;
            InterlockedIncrement64((volatile LONG64 *)&Ctx->JmSubmitCount);
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_HEAD_NEXT_LO), (ULONG)(item.JcGpuVa & 0xFFFFFFFFu));
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_HEAD_NEXT_HI), (ULONG)(item.JcGpuVa >> 32));
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_AFFINITY_NEXT_LO), (ULONG)(item.AffinityMask & 0xFFFFFFFFu));
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_AFFINITY_NEXT_HI), (ULONG)(item.AffinityMask >> 32));
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_CONFIG_NEXT), cfg);
            MagiArm64DsbSy();
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_COMMAND_NEXT), MALI_JS_CMD_START);
            break;
        }

        /* Software-retire FIFO entry strictly in order once all preceding jobs on Slot have finished. */
        st->PendingHead = (st->PendingHead + 1u) % st->PendingCap;
        st->PendingCount--;
        st->LastSubmittedWddmFence = item.FenceId;
        st->LastCompletedFence     = item.FenceId;
        InterlockedIncrement64((volatile LONG64 *)&Ctx->JmSubmitCount);
        MagiJmNotifyWddmFenceAtDirql(Ctx, Slot, item.FenceId, QueueDpcNow);
    }
}

typedef struct _MAGI_JM_SYNC_INIT {
    PMAGI_ADAPTER_CTX Ctx;
    BOOLEAN           UnmaskIrqs;
} MAGI_JM_SYNC_INIT;

static VOID MagiJmCompletePreemptAtDirql(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ BOOLEAN QueueDpcNow)
{
    MAGI_JM_SLOT_STATE *st = &Ctx->JmSlots[Slot];
    ULONG               preemptFence = st->PreemptFenceId;

    if (st->InFlight) {
        if (st->IsWddmSubmission) {
            if (st->BoundAsId >= 1u && st->BoundAsId < MAGI_MAX_AS_SLOTS) {
                InterlockedDecrement(&Ctx->AsActiveCount[st->BoundAsId]);
            }
        } else {
            ULONG escFence = st->LastSubmittedEscapeFence;
            st->FaultCount++;
            st->LastStatus               = 0x03u; /* STOPPED */
            st->LastCompletedEscapeFence = escFence;
            MagiJmRecordEscapeFailureAtDirql(st, escFence, 0x03u);
            InterlockedExchange(&Ctx->PendingDpc, 1);
        }
    }
    st->InFlight         = FALSE;
    st->IsWddmSubmission = FALSE;
    st->BoundAsId        = 0u;
    st->BoundProcessSeq  = 0ULL;
    st->PreemptRequested = FALSE;
    st->PreemptEscalated = FALSE;
    st->PreemptFenceId   = 0u;
    st->PreemptGeneration++;
    st->StopToken++;
    if (Ctx->FullWddmActive && Ctx->Dxgk.DxgkCbNotifyInterrupt) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA note;
        RtlZeroMemory(&note, sizeof(note));
        note.InterruptType                     = DXGK_INTERRUPT_DMA_PREEMPTED;
        note.DmaPreempted.PreemptionFenceId    = preemptFence;
        note.DmaPreempted.NodeOrdinal          = Slot;
        note.DmaPreempted.EngineOrdinal        = 0u;
        note.DmaPreempted.LastCompletedFenceId = st->LastCompletedFence;
        Ctx->Dxgk.DxgkCbNotifyInterrupt(Ctx->Dxgk.DeviceHandle, &note);
        if (QueueDpcNow && Ctx->Dxgk.DxgkCbQueueDpc) {
            (VOID)Ctx->Dxgk.DxgkCbQueueDpc(Ctx->Dxgk.DeviceHandle);
        }
    }
    if (!Ctx->GpuResetInProgress) {
        st->OverflowLatched = FALSE;
        st->Stopping        = FALSE;
        MagiJmDrainPendingAtDirql(Ctx, Slot, QueueDpcNow);
    }
}

static BOOLEAN APIENTRY MagiJmSyncInitRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_INIT *init = (MAGI_JM_SYNC_INIT *)Context;
    PMAGI_ADAPTER_CTX  ctx;
    ULONG              s;

    if (!init || !init->Ctx) {
        return FALSE;
    }
    ctx = init->Ctx;

    if (ctx->MaliMmioVa && ctx->GpuPowered) {
        JmWrite32(ctx, MALI_REG_JOB_IRQ_MASK, 0u);
        JmWrite32(ctx, MALI_REG_JOB_IRQ_CLEAR, 0xFFFFFFFFu);
    }

    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        if (ctx->JmSlots[s].InFlight &&
            ctx->JmSlots[s].IsWddmSubmission &&
            ctx->JmSlots[s].BoundAsId >= 1u &&
            ctx->JmSlots[s].BoundAsId < MAGI_MAX_AS_SLOTS) {
            InterlockedDecrement(&ctx->AsActiveCount[ctx->JmSlots[s].BoundAsId]);
        }
        (VOID)MagiJmClearPendingAtDirql(ctx, s, NULL);
        ctx->JmSlots[s].LastSubmittedWddmFence   = 0u;
        ctx->JmSlots[s].LastSubmittedEscapeFence = 0u;
        ctx->JmSlots[s].LastCompletedFence       = 0u;
        ctx->JmSlots[s].LastCompletedEscapeFence = 0u;
        RtlZeroMemory(ctx->JmSlots[s].FailedEscapeFences, sizeof(ctx->JmSlots[s].FailedEscapeFences));
        RtlZeroMemory(ctx->JmSlots[s].FailedEscapeStatus, sizeof(ctx->JmSlots[s].FailedEscapeStatus));
        ctx->JmSlots[s].FailedEscapeHead         = 0u;
        ctx->JmSlots[s].LastStatus               = 0u;
        ctx->JmSlots[s].InFlight                 = FALSE;
        ctx->JmSlots[s].IsWddmSubmission         = FALSE;
        ctx->JmSlots[s].Stopping                 = FALSE;
        ctx->JmSlots[s].OverflowLatched          = FALSE;
        ctx->JmSlots[s].PreemptRequested         = FALSE;
        ctx->JmSlots[s].PreemptEscalated         = FALSE;
        ctx->JmSlots[s].PreemptFenceId           = 0u;
        ctx->JmSlots[s].PreemptGeneration++;
        ctx->JmSlots[s].StopToken++;
        ctx->JmSlots[s].BoundAsId                = 0u;
        ctx->JmSlots[s].BoundProcessSeq          = 0ULL;
        ctx->JmSlots[s].FaultCount               = 0u;
    }

    if (init->UnmaskIrqs && ctx->IrqsArmed && ctx->MaliMmioVa && ctx->GpuPowered) {
        /* Unmask DONE [2:0] and FAILED [18:16] for JS0..JS2. */
        JmWrite32(ctx, MALI_REG_JOB_IRQ_MASK, 0x00070007u);
    }
    ctx->GpuResetInProgress = FALSE;
    return TRUE;
}

/* Re-arm JM hardware after a non-TDR GPU reset WITHOUT wiping WDDM LastCompletedFence or Pending[] queues. */
static BOOLEAN APIENTRY MagiJmSyncReinitHwOnlyRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_INIT *init = (MAGI_JM_SYNC_INIT *)Context;
    PMAGI_ADAPTER_CTX  ctx;
    ULONG              s;
    BOOLEAN            anyEscapeAborted = FALSE;

    if (!init || !init->Ctx) {
        return FALSE;
    }
    ctx = init->Ctx;

    if (ctx->MaliMmioVa && ctx->GpuPowered) {
        JmWrite32(ctx, MALI_REG_JOB_IRQ_MASK, 0u);
        JmWrite32(ctx, MALI_REG_JOB_IRQ_CLEAR, 0xFFFFFFFFu);
    }

    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        MAGI_JM_SLOT_STATE *st = &ctx->JmSlots[s];
        /* Handle active preemption FIRST so killed jobs emit DMA_PREEMPTED without falsely advancing DMA_COMPLETED.
         * GpuResetInProgress remains TRUE here so MagiJmCompletePreemptAtDirql defers drain until JOB_IRQ_MASK is armed. */
        if (st->PreemptRequested) {
            if (st->InFlight && !st->IsWddmSubmission) {
                anyEscapeAborted = TRUE;
            }
            MagiJmCompletePreemptAtDirql(ctx, s, TRUE);
            st->OverflowLatched = FALSE;
            continue;
        }
        st->PreemptGeneration++;
        st->StopToken++;
        if (st->InFlight) {
            if (st->IsWddmSubmission) {
                if (st->BoundAsId >= 1u && st->BoundAsId < MAGI_MAX_AS_SLOTS) {
                    InterlockedDecrement(&ctx->AsActiveCount[st->BoundAsId]);
                }
                st->LastCompletedFence = st->LastSubmittedWddmFence;
                MagiJmNotifyWddmFenceAtDirql(ctx, s, st->LastCompletedFence, TRUE);
            } else {
                ULONG escFence = st->LastSubmittedEscapeFence;
                st->FaultCount++;
                st->LastStatus               = 0x04u; /* TERMINATED */
                st->LastCompletedEscapeFence = escFence;
                MagiJmRecordEscapeFailureAtDirql(st, escFence, 0x04u);
                anyEscapeAborted             = TRUE;
            }
        }
        st->InFlight         = FALSE;
        st->IsWddmSubmission = FALSE;
        st->BoundAsId        = 0u;
        st->BoundProcessSeq  = 0ULL;
    }

    if (anyEscapeAborted) {
        InterlockedExchange(&ctx->PendingDpc, 1);
        if (ctx->Dxgk.DxgkCbQueueDpc) {
            (VOID)ctx->Dxgk.DxgkCbQueueDpc(ctx->Dxgk.DeviceHandle);
        }
    }

    if (init->UnmaskIrqs && ctx->IrqsArmed && ctx->MaliMmioVa && ctx->GpuPowered) {
        JmWrite32(ctx, MALI_REG_JOB_IRQ_MASK, 0x00070007u);
    }

    /* C1: Clear GpuResetInProgress and release Stopping ONLY AFTER MagiMmuRestoreAllAs and JOB_IRQ_MASK are armed. */
    ctx->GpuResetInProgress = FALSE;
    KeMemoryBarrier();
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        ctx->JmSlots[s].Stopping = FALSE;
        MagiJmDrainPendingAtDirql(ctx, s, TRUE);
    }
    return TRUE;
}

/* Dedicated WDDM TDR abort routine (DxgkDdiResetFromTimeout / DxgkDdiResetDevice):
 * Discards ALL pre-TDR Pending[] and InFlight packets, emits ZERO WDDM DMA_COMPLETED/DMA_PREEMPTED,
 * never launches pre-TDR DMA, and wakes Escape waiters with failure status. */
static BOOLEAN APIENTRY MagiJmSyncTdrAbortAllRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_INIT *init = (MAGI_JM_SYNC_INIT *)Context;
    PMAGI_ADAPTER_CTX  ctx;
    ULONG              s;
    BOOLEAN            anyEscapeAborted = FALSE;

    if (!init || !init->Ctx) {
        return FALSE;
    }
    ctx = init->Ctx;

    if (ctx->MaliMmioVa && ctx->GpuPowered) {
        JmWrite32(ctx, MALI_REG_JOB_IRQ_MASK, 0u);
        JmWrite32(ctx, MALI_REG_JOB_IRQ_CLEAR, 0xFFFFFFFFu);
    }

    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        MAGI_JM_SLOT_STATE *st = &ctx->JmSlots[s];
        if (st->InFlight) {
            if (st->IsWddmSubmission) {
                if (st->BoundAsId >= 1u && st->BoundAsId < MAGI_MAX_AS_SLOTS) {
                    InterlockedDecrement(&ctx->AsActiveCount[st->BoundAsId]);
                }
            } else {
                ULONG escFence = st->LastSubmittedEscapeFence;
                st->FaultCount++;
                st->LastStatus               = 0x04u;
                st->LastCompletedEscapeFence = escFence;
                MagiJmRecordEscapeFailureAtDirql(st, escFence, 0x04u);
                anyEscapeAborted             = TRUE;
            }
        }
        (VOID)MagiJmClearPendingAtDirql(ctx, s, NULL);
        st->InFlight         = FALSE;
        st->IsWddmSubmission = FALSE;
        st->BoundAsId        = 0u;
        st->BoundProcessSeq  = 0ULL;
        st->PreemptRequested = FALSE;
        st->PreemptEscalated = FALSE;
        st->PreemptFenceId   = 0u;
        st->PreemptGeneration++;
        st->StopToken++;
        st->OverflowLatched  = FALSE;
        st->Stopping         = MagiIsAdmittedHwUnpowered(ctx);
    }

    if (anyEscapeAborted) {
        InterlockedExchange(&ctx->PendingDpc, 1);
    }

    if (init->UnmaskIrqs && ctx->IrqsArmed && ctx->MaliMmioVa && ctx->GpuPowered) {
        JmWrite32(ctx, MALI_REG_JOB_IRQ_MASK, 0x00070007u);
    }
    ctx->GpuResetInProgress = FALSE;
    return TRUE;
}

static VOID MagiJmReinitHardwareOnly(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    MAGI_JM_SYNC_INIT init;
    ULONG             s;
    if (!Ctx) {
        return;
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        MagiJmCancelPreemptTimers(Ctx);
    }
    init.Ctx        = Ctx;
    init.UnmaskIrqs = (KeGetCurrentIrql() <= DISPATCH_LEVEL) ? TRUE : FALSE;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncReinitHwOnlyRoutine, &init);
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
            KeSetEvent(&Ctx->JmFenceEvent[s], IO_NO_INCREMENT, FALSE);
        }
    }
}

static BOOLEAN APIENTRY MagiJmSyncPrepareResetPhase1Routine(_In_opt_ PVOID Context)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Context;
    ULONG             s;
    if (!ctx) {
        return FALSE;
    }
    ctx->GpuResetInProgress = TRUE;
    ctx->GpuPowered         = FALSE;
    KeMemoryBarrier();
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        ctx->JmSlots[s].Stopping = TRUE;
        ctx->JmSlots[s].StopToken++;
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncPrepareResetMaskIrqsRoutine(_In_opt_ PVOID Context)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Context;
    if (!ctx) {
        return FALSE;
    }
    if (ctx->MaliMmioVa && ctx->MaliMmioBytes >= 0x2050u && ctx->PmuDomainPowered) {
        JmWrite32(ctx, MALI_REG_GPU_IRQ_MASK, 0u);
        JmWrite32(ctx, MALI_REG_MMU_IRQ_MASK, 0u);
        JmWrite32(ctx, MALI_REG_JOB_IRQ_MASK, 0u);
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncBarrierRoutine(_In_opt_ PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    return TRUE;
}

static VOID MagiJmPrepareReset(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG jmMsg;
    ULONG mmuMsg;
    if (!Ctx) {
        return;
    }
    jmMsg  = MagiJmIrqMessage(Ctx);
    mmuMsg = MagiMmuIrqMessage(Ctx);

    /* M1 Phase 1: Publish GpuResetInProgress=TRUE / GpuPowered=FALSE and stop slots on jmMsg,
     * then drain GPU/MMU MSI vectors so no concurrent reunmask can race Phase 2 masking. */
    MagiSyncIrqMsg(Ctx, jmMsg, MagiJmSyncPrepareResetPhase1Routine, Ctx);
    if (Ctx->IsMessageSignaled && Ctx->InterruptCount >= 2u && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        if (jmMsg != 0u) {
            MagiSyncIrqMsg(Ctx, 0u, MagiJmSyncBarrierRoutine, NULL);
        }
        if (mmuMsg != jmMsg && mmuMsg != 0u) {
            MagiSyncIrqMsg(Ctx, mmuMsg, MagiJmSyncBarrierRoutine, NULL);
        }
    }

    /* M1 Phase 2: Mask hardware GPU/MMU/JOB IRQs once all vectors observe GpuResetInProgress==TRUE,
     * then drain any ISR that fired immediately prior to masking. */
    MagiSyncIrqMsg(Ctx, jmMsg, MagiJmSyncPrepareResetMaskIrqsRoutine, Ctx);
    if (Ctx->IsMessageSignaled && Ctx->InterruptCount >= 2u && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        if (jmMsg != 0u) {
            MagiSyncIrqMsg(Ctx, 0u, MagiJmSyncBarrierRoutine, NULL);
        }
        if (mmuMsg != jmMsg && mmuMsg != 0u) {
            MagiSyncIrqMsg(Ctx, mmuMsg, MagiJmSyncBarrierRoutine, NULL);
        }
    }
}

static BOOLEAN APIENTRY MagiJmSyncAbortFailedResetRoutine(_In_opt_ PVOID Context)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Context;
    ULONG             s;
    BOOLEAN           anyEscapeAborted = FALSE;
    if (!ctx) {
        return FALSE;
    }
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        MAGI_JM_SLOT_STATE *st = &ctx->JmSlots[s];
        st->PreemptGeneration++;
        st->StopToken++;
        if (st->InFlight) {
            if (st->IsWddmSubmission) {
                /* C1: Do NOT fabricate DMA_COMPLETED or release AsActiveCount on a wedged WDDM slot after
                 * failed GPU reset; keep Stopping/InFlight/AsActiveCount locked for VidSch TDR (ResetFromTimeout). */
                st->Stopping = TRUE;
                continue;
            } else {
                ULONG escFence = st->LastSubmittedEscapeFence;
                st->FaultCount++;
                st->LastStatus               = 0x04u;
                st->LastCompletedEscapeFence = escFence;
                MagiJmRecordEscapeFailureAtDirql(st, escFence, 0x04u);
                st->InFlight                 = FALSE;
                st->IsWddmSubmission         = FALSE;
                st->BoundAsId                = 0u;
                st->BoundProcessSeq          = 0ULL;
                anyEscapeAborted             = TRUE;
            }
        }
        /* Keep Stopping=TRUE while GPU remains unpowered after failed reset so no further WDDM DMA launches. */
    }
    if (anyEscapeAborted) {
        InterlockedExchange(&ctx->PendingDpc, 1);
        if (ctx->Dxgk.DxgkCbQueueDpc) {
            (VOID)ctx->Dxgk.DxgkCbQueueDpc(ctx->Dxgk.DeviceHandle);
        }
    }
    ctx->GpuResetInProgress = FALSE;
    return TRUE;
}

static VOID MagiJmSeverAllAsOnFailedReset(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    BOOLEAN lockSafe = (KeGetCurrentIrql() <= DISPATCH_LEVEL) ? TRUE : FALSE;
    KIRQL   oldIrql  = PASSIVE_LEVEL;
    ULONG   as;

    if (!Ctx) {
        return;
    }
    if (lockSafe) {
        KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
    }
    for (as = 0u; as < MAGI_MAX_AS_SLOTS; as++) {
        MagiMmuProgramAs(Ctx, as, 0ULL);
        MagiMmuFlushAsForce(Ctx, as);
    }
    InterlockedOr(&Ctx->AsFaultedMask, 0xFF);
    if (lockSafe) {
        KeReleaseSpinLock(&Ctx->AsLock, oldIrql);
    }
}

static BOOLEAN MagiJmEscalateGpuReset(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG   s;
    BOOLEAN poweredOk = FALSE;
    if (!Ctx) {
        return FALSE;
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        MagiJmCancelPreemptTimers(Ctx);
    }
    MagiJmPrepareReset(Ctx);
    if (Ctx->BoardEnv.pmu_allowed) {
        Ctx->GpuHwResetActive = TRUE;
        KeMemoryBarrier();
        poweredOk = MagiPowerUpMaliCores(Ctx);
        Ctx->GpuHwResetActive = FALSE;
        KeMemoryBarrier();
    }
    if (!poweredOk) {
        /* C1/C2: Sever and flush all AS0..AS7 to UNMAPPED so wedged hardware cannot DMA into freed pages,
         * then fail Escape waiters without fabricating WDDM DMA_COMPLETED. */
        MagiJmSeverAllAsOnFailedReset(Ctx);
        MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncAbortFailedResetRoutine, Ctx);
        if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
                KeSetEvent(&Ctx->JmFenceEvent[s], IO_NO_INCREMENT, FALSE);
            }
        }
        return FALSE;
    }
    MagiMmuRestoreAllAs(Ctx);
    MagiJmReinitHardwareOnly(Ctx);
    MagiPowerUnmaskGpuIrq(Ctx);
    return TRUE;
}

VOID MagiJmResetAfterTimeout(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    MAGI_JM_SYNC_INIT init;
    BOOLEAN           locked;
    ULONG             s;

    if (!Ctx) {
        return;
    }
    locked = (KeGetCurrentIrql() <= APC_LEVEL) ? TRUE : FALSE;
    if (locked) {
        ExAcquireFastMutex(&Ctx->JmLock);
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        MagiJmCancelPreemptTimers(Ctx);
    }
    if (Ctx->MaliProbed && Ctx->BoardEnv.pmu_allowed) {
        BOOLEAN poweredOk;
        MagiJmPrepareReset(Ctx);
        Ctx->GpuHwResetActive = TRUE;
        KeMemoryBarrier();
        poweredOk = MagiPowerUpMaliCores(Ctx);
        Ctx->GpuHwResetActive = FALSE;
        KeMemoryBarrier();
        if (poweredOk) {
            MagiMmuRestoreAllAs(Ctx);
        } else {
            MagiJmSeverAllAsOnFailedReset(Ctx);
        }
    }
    init.Ctx        = Ctx;
    init.UnmaskIrqs = (KeGetCurrentIrql() <= DISPATCH_LEVEL) ? TRUE : FALSE;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncTdrAbortAllRoutine, &init);
    if (Ctx->GpuPowered) {
        MagiPowerUnmaskGpuIrq(Ctx);
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
            KeSetEvent(&Ctx->JmFenceEvent[s], IO_NO_INCREMENT, FALSE);
        }
    }
    if (locked) {
        ExReleaseFastMutex(&Ctx->JmLock);
    }
}

VOID MagiJmResetForDeviceReset(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    MAGI_JM_SYNC_INIT init;
    BOOLEAN           locked;
    ULONG             s;

    if (!Ctx) {
        return;
    }
    locked = (KeGetCurrentIrql() <= APC_LEVEL) ? TRUE : FALSE;
    if (locked) {
        ExAcquireFastMutex(&Ctx->JmLock);
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        MagiJmCancelPreemptTimers(Ctx);
    }
    if (Ctx->MaliProbed && Ctx->BoardEnv.pmu_allowed) {
        BOOLEAN poweredOk;
        MagiJmPrepareReset(Ctx);
        Ctx->GpuHwResetActive = TRUE;
        KeMemoryBarrier();
        poweredOk = MagiPowerUpMaliCores(Ctx);
        Ctx->GpuHwResetActive = FALSE;
        KeMemoryBarrier();
        if (poweredOk) {
            MagiMmuRestoreAllAs(Ctx);
        } else {
            MagiJmSeverAllAsOnFailedReset(Ctx);
        }
    }
    /* M2: Use MagiJmSyncTdrAbortAllRoutine on both powered and unpowered paths so Escape waiters
     * immediately receive STATUS_DEVICE_HARDWARE_ERROR instead of stalling after LastCompletedEscapeFence=0. */
    init.Ctx        = Ctx;
    init.UnmaskIrqs = (KeGetCurrentIrql() <= DISPATCH_LEVEL) ? TRUE : FALSE;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncTdrAbortAllRoutine, &init);
    if (Ctx->GpuPowered) {
        MagiPowerUnmaskGpuIrq(Ctx);
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
            KeSetEvent(&Ctx->JmFenceEvent[s], IO_NO_INCREMENT, FALSE);
        }
    }
    if (locked) {
        ExReleaseFastMutex(&Ctx->JmLock);
    }
}

typedef struct _MAGI_JM_SYNC_INFLIGHT_AS {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Mask;
} MAGI_JM_SYNC_INFLIGHT_AS;

static BOOLEAN APIENTRY MagiJmSyncInFlightAsMaskRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_INFLIGHT_AS *q = (MAGI_JM_SYNC_INFLIGHT_AS *)Context;
    ULONG                     s;
    if (!q || !q->Ctx) {
        return FALSE;
    }
    q->Mask = 0u;
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        MAGI_JM_SLOT_STATE *st = &q->Ctx->JmSlots[s];
        if (st->InFlight) {
            if (st->IsWddmSubmission &&
                st->BoundAsId >= 1u && st->BoundAsId < MAGI_MAX_AS_SLOTS) {
                q->Mask |= (1u << st->BoundAsId);
            } else if (!st->IsWddmSubmission && st->BoundAsId == 0u) {
                q->Mask |= 1u;
            }
        }
    }
    return TRUE;
}

ULONG MagiJmGetInFlightAsMask(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    MAGI_JM_SYNC_INFLIGHT_AS q;
    if (!Ctx) {
        return 0u;
    }
    q.Ctx  = Ctx;
    q.Mask = 0u;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncInFlightAsMaskRoutine, &q);
    return q.Mask;
}

VOID MagiJmInit(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    MAGI_JM_SYNC_INIT init;
    if (!Ctx) {
        return;
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        MagiJmCancelPreemptTimers(Ctx);
    }
    init.Ctx        = Ctx;
    init.UnmaskIrqs = (KeGetCurrentIrql() <= DISPATCH_LEVEL) ? TRUE : FALSE;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncInitRoutine, &init);
}

/* Unified DIRQL slot retirement used by both MagiJmHandleIrq and MagiJmSyncPollRoutine. */
static BOOLEAN MagiJmRetireSlotAtDirql(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ BOOLEAN Failed,
    _In_ BOOLEAN QueueDpcNow)
{
    BOOLEAN notifyWddm;
    ULONG   boundAs;

    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES || !Ctx->JmSlots[Slot].InFlight) {
        return FALSE;
    }

    if (Failed) {
        ULONG jsSt = JmRead32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_STATUS));
        Ctx->JmSlots[Slot].FaultCount++;
        Ctx->JmSlots[Slot].LastStatus = jsSt;
        if (!Ctx->JmSlots[Slot].IsWddmSubmission) {
            MagiJmRecordEscapeFailureAtDirql(
                &Ctx->JmSlots[Slot],
                Ctx->JmSlots[Slot].LastSubmittedEscapeFence,
                jsSt);
        }
    }

    notifyWddm = Ctx->JmSlots[Slot].IsWddmSubmission;
    boundAs    = Ctx->JmSlots[Slot].BoundAsId;

    if (notifyWddm) {
        Ctx->JmSlots[Slot].LastCompletedFence = Ctx->JmSlots[Slot].LastSubmittedWddmFence;
    } else {
        Ctx->JmSlots[Slot].LastCompletedEscapeFence = Ctx->JmSlots[Slot].LastSubmittedEscapeFence;
    }
    Ctx->JmSlots[Slot].InFlight           = FALSE;
    Ctx->JmSlots[Slot].IsWddmSubmission   = FALSE;
    Ctx->JmSlots[Slot].BoundAsId          = 0u;
    Ctx->JmSlots[Slot].BoundProcessSeq    = 0ULL;

    if (notifyWddm && boundAs >= 1u && boundAs < MAGI_MAX_AS_SLOTS) {
        InterlockedDecrement(&Ctx->AsActiveCount[boundAs]);
    }
    InterlockedExchange(&Ctx->PendingDpc, 1);

    /* Notify VidSch ONLY for WDDM submissions; for Escape/Selftest still queue DPC when QueueDpcNow so waiters wake promptly. */
    if (notifyWddm) {
        MagiJmNotifyWddmFenceAtDirql(Ctx, Slot, Ctx->JmSlots[Slot].LastCompletedFence, QueueDpcNow);
    } else if (QueueDpcNow && Ctx->Dxgk.DxgkCbQueueDpc) {
        (VOID)Ctx->Dxgk.DxgkCbQueueDpc(Ctx->Dxgk.DeviceHandle);
    }

    /* Immediately start or retire the next queued WDDM FIFO entry on this slot in strict order. */
    MagiJmDrainPendingAtDirql(Ctx, Slot, QueueDpcNow);
    return TRUE;
}

typedef struct _MAGI_JM_SYNC_POLL {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Slot;
    ULONG             TargetFence;
    ULONG             CompletedFence;
    ULONG             CompletedEscapeFence;
    ULONG             EscapeFaultStatus;
    BOOLEAN           TargetFailed;
    BOOLEAN           InFlight;
} MAGI_JM_SYNC_POLL;

static BOOLEAN APIENTRY MagiJmSyncPollRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_POLL *p = (MAGI_JM_SYNC_POLL *)Context;
    PMAGI_ADAPTER_CTX  ctx;
    ULONG              slot;
    ULONG              slotBits;

    if (!p || !p->Ctx || p->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    ctx      = p->Ctx;
    slot     = p->Slot;
    slotBits = (1u << slot) | (1u << (slot + 16u));

    if (ctx->MaliMmioVa && ctx->GpuPowered && ctx->JmSlots[slot].InFlight) {
        ULONG raw = JmRead32(ctx, MALI_REG_JOB_IRQ_RAWSTAT);
        if ((raw & slotBits) != 0u) {
            BOOLEAN done   = ((raw & (1u << slot)) != 0u) ? TRUE : FALSE;
            BOOLEAN failed = ((raw & (1u << (slot + 16u))) != 0u) ? TRUE : FALSE;
            JmWrite32(ctx, MALI_REG_JOB_IRQ_CLEAR, raw & slotBits);
            if (ctx->JmSlots[slot].Stopping) {
                /* While stopping, NEVER advance fences on FAILED/STOPPED; only true DONE may complete. */
                if (done && !failed) {
                    (VOID)MagiJmRetireSlotAtDirql(ctx, slot, FALSE, TRUE);
                }
                if (ctx->JmSlots[slot].PreemptRequested) {
                    MagiJmCompletePreemptAtDirql(ctx, slot, TRUE);
                }
            } else {
                (VOID)MagiJmRetireSlotAtDirql(ctx, slot, failed, TRUE);
            }
        }
    }
    p->CompletedFence       = ctx->JmSlots[slot].LastCompletedFence;
    p->CompletedEscapeFence = ctx->JmSlots[slot].LastCompletedEscapeFence;
    p->TargetFailed         = FALSE;
    p->EscapeFaultStatus    = 0u;
    if (p->TargetFence != 0u) {
        p->TargetFailed = MagiJmLookupEscapeFailureAtDirql(
            &ctx->JmSlots[slot],
            p->TargetFence,
            &p->EscapeFaultStatus);
    }
    p->InFlight             = ctx->JmSlots[slot].InFlight;
    return TRUE;
}

static VOID MagiJmSyncPollSlotEx(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG TargetFence,
    _Out_ PULONG CompletedEscapeFence,
    _Out_ PBOOLEAN InFlight,
    _Out_opt_ PBOOLEAN OutTargetFailed,
    _Out_opt_ PULONG OutEscapeFaultStatus)
{
    MAGI_JM_SYNC_POLL poll;
    RtlZeroMemory(&poll, sizeof(poll));
    poll.Ctx         = Ctx;
    poll.Slot        = Slot;
    poll.TargetFence = TargetFence;

    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncPollRoutine, &poll);
    *CompletedEscapeFence = poll.CompletedEscapeFence;
    *InFlight             = poll.InFlight;
    if (OutTargetFailed) {
        *OutTargetFailed = poll.TargetFailed;
    }
    if (OutEscapeFaultStatus) {
        *OutEscapeFaultStatus = poll.EscapeFaultStatus;
    }
}

static VOID MagiJmSyncPollSlot(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _Out_ PULONG CompletedEscapeFence,
    _Out_ PBOOLEAN InFlight)
{
    MagiJmSyncPollSlotEx(Ctx, Slot, 0u, CompletedEscapeFence, InFlight, NULL, NULL);
}

typedef struct _MAGI_JM_SYNC_SUBMIT {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Slot;
    ULONG             AsId;
    ULONG             Cfg;
    ULONGLONG         JcGpuVa;
    ULONGLONG         AffinityMask;
    ULONG             FenceId;
    BOOLEAN           IsWddmSubmission;
    BOOLEAN           Busy;
} MAGI_JM_SYNC_SUBMIT;

static BOOLEAN APIENTRY MagiJmSyncSubmitRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_SUBMIT *s = (MAGI_JM_SYNC_SUBMIT *)Context;
    PMAGI_ADAPTER_CTX    ctx;
    ULONG                slot;

    if (!s || !s->Ctx || s->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    ctx  = s->Ctx;
    slot = s->Slot;
    if (!ctx->MaliMmioVa || !ctx->GpuPowered ||
        ctx->GpuResetInProgress ||
        ctx->JmSlots[slot].Stopping ||
        ctx->JmSlots[slot].InFlight ||
        (s->AsId < MAGI_MAX_AS_SLOTS &&
         ((InterlockedCompareExchange(&ctx->AsFaultedMask, 0, 0) |
           InterlockedCompareExchange(&ctx->PendingMmuUnlockMask, 0, 0)) &
          (LONG)(1u << s->AsId)) != 0) ||
        JmRead32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_COMMAND_NEXT)) != 0u) {
        s->Busy = TRUE;
        return FALSE;
    }

    if (s->IsWddmSubmission) {
        ctx->JmSlots[slot].LastSubmittedWddmFence = s->FenceId;
        if (s->AsId >= 1u && s->AsId < MAGI_MAX_AS_SLOTS) {
            InterlockedIncrement(&ctx->AsActiveCount[s->AsId]);
        }
    } else {
        ULONG fi;
        ctx->JmSlots[slot].LastSubmittedEscapeFence = s->FenceId;
        for (fi = 0u; fi < MAGI_JM_FAILED_ESCAPE_CAP; fi++) {
            if (ctx->JmSlots[slot].FailedEscapeFences[fi] == s->FenceId) {
                ctx->JmSlots[slot].FailedEscapeFences[fi] = 0u;
                ctx->JmSlots[slot].FailedEscapeStatus[fi] = 0u;
            }
        }
    }
    ctx->JmSlots[slot].BoundAsId          = s->AsId;
    ctx->JmSlots[slot].BoundProcessSeq    = 0ULL;
    ctx->JmSlots[slot].InFlight           = TRUE;
    ctx->JmSlots[slot].IsWddmSubmission   = s->IsWddmSubmission;
    InterlockedIncrement64((volatile LONG64 *)&ctx->JmSubmitCount);
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_HEAD_NEXT_LO), (ULONG)(s->JcGpuVa & 0xFFFFFFFFu));
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_HEAD_NEXT_HI), (ULONG)(s->JcGpuVa >> 32));
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_AFFINITY_NEXT_LO), (ULONG)(s->AffinityMask & 0xFFFFFFFFu));
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_AFFINITY_NEXT_HI), (ULONG)(s->AffinityMask >> 32));
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_CONFIG_NEXT), s->Cfg);
    MagiArm64DsbSy();
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_COMMAND_NEXT), MALI_JS_CMD_START);
    s->Busy = FALSE;
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncSwRetireRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_SUBMIT *s = (MAGI_JM_SYNC_SUBMIT *)Context;
    if (!s || !s->Ctx || s->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    if (s->IsWddmSubmission) {
        /* WDDM software-retired fences live in a separate namespace from Escape jobs:
         * only wait if an actual WDDM hardware job is currently in flight on this slot. */
        if (s->Ctx->JmSlots[s->Slot].InFlight && s->Ctx->JmSlots[s->Slot].IsWddmSubmission) {
            s->Busy = TRUE;
            return FALSE;
        }
        s->Ctx->JmSlots[s->Slot].LastSubmittedWddmFence = s->FenceId;
        s->Ctx->JmSlots[s->Slot].LastCompletedFence     = s->FenceId;
        s->Busy = FALSE;
        return TRUE;
    }
    if (s->Ctx->JmSlots[s->Slot].InFlight || s->Ctx->JmSlots[s->Slot].Stopping) {
        s->Busy = TRUE;
        return FALSE;
    }
    s->Ctx->JmSlots[s->Slot].LastSubmittedEscapeFence = s->FenceId;
    s->Ctx->JmSlots[s->Slot].LastCompletedEscapeFence = s->FenceId;
    s->Ctx->JmSlots[s->Slot].InFlight                 = FALSE;
    s->Ctx->JmSlots[s->Slot].IsWddmSubmission         = FALSE;
    s->Busy = FALSE;
    return TRUE;
}

NTSTATUS MagiJmSubmitJobChain(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG AsId,
    _In_ ULONGLONG JcGpuVa,
    _In_ ULONGLONG AffinityMask,
    _In_ ULONG FenceId,
    _In_ BOOLEAN IsWddmSubmission)
{
    return MagiJmSubmitJobChainEx(Ctx, Slot, AsId, JcGpuVa, AffinityMask, FenceId, IsWddmSubmission, FALSE);
}

NTSTATUS MagiJmSubmitJobChainEx(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG AsId,
    _In_ ULONGLONG JcGpuVa,
    _In_ ULONGLONG AffinityMask,
    _In_ ULONG FenceId,
    _In_ BOOLEAN IsWddmSubmission,
    _In_ BOOLEAN SkipCpuFlush)
{
    ULONG               cfg;
    MAGI_JM_SYNC_SUBMIT sub;
    ULONG               waitMs;

    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES || AsId >= MAGI_MAX_AS_SLOTS) {
        return STATUS_INVALID_PARAMETER;
    }

    /* H1/M1: Never software-retire real GPU job chains while an admitted real GPU is unpowered/mid-reset. */
    if (JcGpuVa != 0ULL && (Ctx->GpuResetInProgress || MagiIsAdmittedHwUnpowered(Ctx))) {
        return STATUS_DEVICE_NOT_READY;
    }

    /* Software-retire immediately if hardware GPU MMIO is absent (e.g. QEMU) or null-chain probe. */
    if (!Ctx->MaliMmioVa || !Ctx->GpuPowered || JcGpuVa == 0ULL) {
        RtlZeroMemory(&sub, sizeof(sub));
        sub.Ctx              = Ctx;
        sub.Slot             = Slot;
        sub.FenceId          = FenceId;
        sub.IsWddmSubmission = IsWddmSubmission;
        sub.Busy             = TRUE;
        for (waitMs = 0u; waitMs < 50u; waitMs++) {
            MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncSwRetireRoutine, &sub);
            if (!sub.Busy) {
                InterlockedIncrement64((volatile LONG64 *)&Ctx->JmSubmitCount);
                return STATUS_SUCCESS;
            }
            if (KeGetCurrentIrql() < DISPATCH_LEVEL) {
                LARGE_INTEGER delay;
                delay.QuadPart = -10000LL;
                KeDelayExecutionThread(KernelMode, FALSE, &delay);
            } else {
                KeStallExecutionProcessor(10u);
            }
        }
        return STATUS_DEVICE_BUSY;
    }

    /* Drain any deferred MMU faults BEFORE checking AsFaultedMask so AS0 recovery is never missed. */
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        MagiMmuProcessPendingFaultsDpc(Ctx);
    }

    /* Atomically check PendingMmuUnlockMask/AsFaultedMask and restore AS0 under AsLock when no AS0 job is in flight. */
    if (AsId == 0u && Ctx->KernelAsRootPa.QuadPart != 0) {
        KIRQL   oldIrql;
        BOOLEAN as0Busy = FALSE;
        KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
        if ((InterlockedCompareExchange(&Ctx->PendingMmuUnlockMask, 0, 0) & 1) != 0) {
            as0Busy = TRUE;
        } else if ((InterlockedCompareExchange(&Ctx->AsFaultedMask, 0, 0) & 1) != 0) {
            if (!Ctx->GpuPowered || (MagiJmGetInFlightAsMask(Ctx) & 1u) != 0u) {
                as0Busy = TRUE;
            } else {
                MagiMmuProgramAs(Ctx, 0u, (ULONGLONG)Ctx->KernelAsRootPa.QuadPart);
                MagiMmuFlushAs(Ctx, 0u);
                InterlockedAnd(&Ctx->AsFaultedMask, ~(LONG)1);
            }
        }
        KeReleaseSpinLock(&Ctx->AsLock, oldIrql);
        if (as0Busy) {
            return STATUS_DEVICE_BUSY;
        }
    }

    /* Non-coherent ARM64 (_CCA=0): clean CPU D-cache for pinned user BOs before GPU reads them. */
    if (!SkipCpuFlush && KeGetCurrentIrql() < DISPATCH_LEVEL) {
        MagiMmuFlushUserBosForGpu(Ctx);
    }

    if (AffinityMask == 0ULL) {
        AffinityMask = Ctx->Caps.shader_present ? Ctx->Caps.shader_present : 1ULL;
    } else if (Ctx->Caps.shader_present != 0ULL) {
        AffinityMask &= Ctx->Caps.shader_present;
        if (AffinityMask == 0ULL) {
            return STATUS_INVALID_PARAMETER;
        }
    }

    cfg = (AsId & 0xFu) |
          MALI_JS_CFG_START_FLUSH_CLEAN_INVALIDATE |
          MALI_JS_CFG_END_FLUSH_CLEAN_INVALIDATE |
          MALI_JS_CFG_THREAD_PRI_DEFAULT;

    sub.Ctx              = Ctx;
    sub.Slot             = Slot;
    sub.AsId             = AsId;
    sub.Cfg              = cfg;
    sub.JcGpuVa          = JcGpuVa;
    sub.AffinityMask     = AffinityMask;
    sub.FenceId          = FenceId;
    sub.IsWddmSubmission = IsWddmSubmission;
    sub.Busy             = TRUE;

    for (waitMs = 0u; waitMs < 200u; waitMs++) {
        MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncSubmitRoutine, &sub);
        if (!sub.Busy) {
            return STATUS_SUCCESS;
        }
        if (KeGetCurrentIrql() < DISPATCH_LEVEL) {
            LARGE_INTEGER step;
            step.QuadPart = -10000LL;
            (VOID)KeWaitForSingleObject(&Ctx->JmFenceEvent[Slot], Executive, KernelMode, FALSE, &step);
        } else {
            KeStallExecutionProcessor(50u);
        }
    }

    return STATUS_DEVICE_BUSY;
}

typedef struct _MAGI_JM_SYNC_WDDM_FIFO {
    PMAGI_ADAPTER_CTX      Ctx;
    ULONG                  Slot;
    MAGI_JM_PENDING_ITEM   Item;
    MAGI_JM_PENDING_ITEM * NewPending;
    ULONG                  NewPendingCap;
    MAGI_JM_PENDING_ITEM * OldPending;
} MAGI_JM_SYNC_WDDM_FIFO;

static BOOLEAN APIENTRY MagiJmSyncWddmEnqueueRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_WDDM_FIFO *req = (MAGI_JM_SYNC_WDDM_FIFO *)Context;
    PMAGI_ADAPTER_CTX       ctx;
    MAGI_JM_SLOT_STATE     *st;

    if (!req || !req->Ctx || req->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    ctx = req->Ctx;
    st  = &ctx->JmSlots[req->Slot];

    /* M1: Once an unrecoverable real-HW ring overflow is latched, refuse newer F+1 entries so VidSch triggers TDR. */
    if (st->OverflowLatched) {
        return TRUE;
    }

    /* Grow dynamic NonPagedPool Pending ring atomically at DIRQL when pre-allocated by caller. */
    if (req->NewPending && req->NewPendingCap > st->PendingCap) {
        ULONG i;
        for (i = 0u; i < st->PendingCount; i++) {
            ULONG idx = (st->PendingHead + i) % st->PendingCap;
            req->NewPending[i] = st->Pending[idx];
        }
        req->OldPending = st->Pending;
        st->Pending     = req->NewPending;
        st->PendingCap  = req->NewPendingCap;
        st->PendingHead = 0u;
        st->PendingTail = st->PendingCount % st->PendingCap;
        req->NewPending = NULL;
    }

    /* C1: Hint validation only; if AS was evicted or torn down before DIRQL, clear hint so DPC re-binds or retires. */
    if (!req->Item.IsSwRetire && req->Item.AsId >= 1u && req->Item.AsId < MAGI_MAX_AS_SLOTS) {
        if (ctx->AsGeneration[req->Item.AsId] != req->Item.AsGeneration ||
            ctx->AsSlotRootPa[req->Item.AsId] == 0ULL) {
            req->Item.AsId         = 0u;
            req->Item.AsGeneration = 0u;
        }
    }

    /* C1/M1 contract: accept WDDM entries even while Stopping==TRUE; never silently drop real HW buffers. */
    if (!st->Pending || st->PendingCap == 0u) {
        if (!req->Item.IsSwRetire) {
            st->OverflowLatched = TRUE;
        }
        return TRUE;
    }

    if (st->PendingCount >= st->PendingCap) {
        if (req->Item.IsSwRetire) {
            /* Lossless coalesce: software-retire entry has no GPU commands; extend tail fence strictly in order. */
            ULONG tailIdx = (st->PendingTail + st->PendingCap - 1u) % st->PendingCap;
            st->Pending[tailIdx].FenceId = req->Item.FenceId;
        } else {
            /* Never silently drop a real HW command buffer into DMA_COMPLETED; try folding an adjacent IsSwRetire first. */
            ULONG i;
            BOOLEAN freedSlot = FALSE;
            for (i = 0u; (i + 1u) < st->PendingCount; i++) {
                ULONG idx0 = (st->PendingHead + i) % st->PendingCap;
                ULONG idx1 = (st->PendingHead + i + 1u) % st->PendingCap;
                if (st->Pending[idx1].IsSwRetire) {
                    ULONG j;
                    st->Pending[idx0].FenceId = st->Pending[idx1].FenceId;
                    for (j = i + 1u; (j + 1u) < st->PendingCount; j++) {
                        ULONG dst = (st->PendingHead + j) % st->PendingCap;
                        ULONG src = (st->PendingHead + j + 1u) % st->PendingCap;
                        st->Pending[dst] = st->Pending[src];
                    }
                    st->PendingCount--;
                    st->PendingTail = (st->PendingHead + st->PendingCount) % st->PendingCap;
                    freedSlot = TRUE;
                    break;
                }
            }
            if (freedSlot) {
                st->Pending[st->PendingTail] = req->Item;
                st->PendingTail = (st->PendingTail + 1u) % st->PendingCap;
                st->PendingCount++;
            } else {
                /* M1: Latch overflow so no subsequent fence F+1 can complete and mask dropped real HW fence F. */
                st->OverflowLatched = TRUE;
                return TRUE;
            }
        }
    } else {
        st->Pending[st->PendingTail] = req->Item;
        st->PendingTail = (st->PendingTail + 1u) % st->PendingCap;
        st->PendingCount++;
    }

    /* If the slot is currently idle and not stopping, immediately launch or software-retire in strict FIFO order. */
    MagiJmDrainPendingAtDirql(ctx, req->Slot, TRUE);
    return TRUE;
}

VOID MagiJmSubmitWddmFifo(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG AsId,
    _In_ ULONG AsGeneration,
    _In_ ULONGLONG ProcessSeq,
    _In_ ULONGLONG JcGpuVa,
    _In_ ULONG FenceId,
    _In_ BOOLEAN IsSwRetire)
{
    MAGI_JM_SYNC_WDDM_FIFO req;
    ULONG                  curCap;
    ULONG                  curCount;

    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES || AsId >= MAGI_MAX_AS_SLOTS) {
        return;
    }

    RtlZeroMemory(&req, sizeof(req));
    req.Ctx               = Ctx;
    req.Slot              = Slot;
    req.Item.JcGpuVa      = IsSwRetire ? 0ULL : JcGpuVa;
    req.Item.AffinityMask = Ctx->Caps.shader_present ? Ctx->Caps.shader_present : 1ULL;
    req.Item.ProcessSeq   = IsSwRetire ? 0ULL : ProcessSeq;
    req.Item.AsId         = IsSwRetire ? 0u : AsId;
    req.Item.AsGeneration = IsSwRetire ? 0u : AsGeneration;
    req.Item.FenceId      = FenceId;
    req.Item.IsSwRetire   = IsSwRetire;

    /* Pre-allocate 2x grown NonPagedPool ring at <= DISPATCH_LEVEL before entering DIRQL when nearing capacity. */
    curCap   = Ctx->JmSlots[Slot].PendingCap;
    curCount = Ctx->JmSlots[Slot].PendingCount;
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL &&
        curCap > 0u &&
        curCap < MAGI_JM_PENDING_MAX_CAP &&
        (curCount + 16u) >= curCap) {
        ULONG newCap = curCap * 2u;
        if (newCap > MAGI_JM_PENDING_MAX_CAP) {
            newCap = MAGI_JM_PENDING_MAX_CAP;
        }
        req.NewPending = (MAGI_JM_PENDING_ITEM *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            (SIZE_T)newCap * sizeof(MAGI_JM_PENDING_ITEM),
            MAGI_POOL_TAG);
        if (req.NewPending) {
            req.NewPendingCap = newCap;
        }
    }

    /* Single non-stalling DIRQL enqueue (SubmitCommand/SubmitCommandVirtual must always return STATUS_SUCCESS). */
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncWddmEnqueueRoutine, &req);

    if (req.OldPending) {
        ExFreePoolWithTag(req.OldPending, MAGI_POOL_TAG);
    }
    if (req.NewPending) {
        ExFreePoolWithTag(req.NewPending, MAGI_POOL_TAG);
    }
}

typedef struct _MAGI_JM_SYNC_DEFERRED {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Slot;
    ULONGLONG         ProcessSeq;
    ULONG             FenceId;
    ULONG             AsId;
    ULONG             AsGeneration;
    BOOLEAN           Found;
    BOOLEAN           ConvertToSwRetire;
} MAGI_JM_SYNC_DEFERRED;

static BOOLEAN APIENTRY MagiJmSyncPeekDeferredRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_DEFERRED *d = (MAGI_JM_SYNC_DEFERRED *)Context;
    PMAGI_ADAPTER_CTX      ctx;
    MAGI_JM_SLOT_STATE    *st;
    if (!d || !d->Ctx || d->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    ctx = d->Ctx;
    st  = &ctx->JmSlots[d->Slot];
    if (!st->InFlight && !st->Stopping && !st->OverflowLatched &&
        st->Pending && st->PendingCap > 0u && st->PendingCount > 0u) {
        MAGI_JM_PENDING_ITEM *head = &st->Pending[st->PendingHead];
        if (!head->IsSwRetire && head->ProcessSeq != 0ULL) {
            BOOLEAN needBind = (head->AsId == 0u ||
                                head->AsId >= MAGI_MAX_AS_SLOTS ||
                                ctx->AsGeneration[head->AsId] != head->AsGeneration ||
                                ctx->AsSlotRootPa[head->AsId] == 0ULL)
                                   ? TRUE
                                   : FALSE;
            if (needBind) {
                d->ProcessSeq = head->ProcessSeq;
                d->FenceId    = head->FenceId;
                d->Found      = TRUE;
            }
        }
    }
    return TRUE;
}

BOOLEAN MagiJmPeekDeferredJob(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _Out_ PULONGLONG OutProcessSeq,
    _Out_ PULONG OutFenceId)
{
    MAGI_JM_SYNC_DEFERRED d;
    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES || !OutProcessSeq || !OutFenceId) {
        return FALSE;
    }
    RtlZeroMemory(&d, sizeof(d));
    d.Ctx  = Ctx;
    d.Slot = Slot;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncPeekDeferredRoutine, &d);
    *OutProcessSeq = d.ProcessSeq;
    *OutFenceId    = d.FenceId;
    return d.Found;
}

static BOOLEAN APIENTRY MagiJmSyncAttachDeferredRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_DEFERRED *d = (MAGI_JM_SYNC_DEFERRED *)Context;
    PMAGI_ADAPTER_CTX      ctx;
    MAGI_JM_SLOT_STATE    *st;

    if (!d || !d->Ctx || d->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    ctx = d->Ctx;
    st  = &ctx->JmSlots[d->Slot];

    if (st->Pending && st->PendingCap > 0u && st->PendingCount > 0u) {
        MAGI_JM_PENDING_ITEM *head = &st->Pending[st->PendingHead];
        if (!head->IsSwRetire &&
            head->ProcessSeq == d->ProcessSeq && head->FenceId == d->FenceId) {
            if (d->ConvertToSwRetire) {
                head->IsSwRetire   = TRUE;
                head->JcGpuVa      = 0ULL;
                head->AsId         = 0u;
                head->AsGeneration = 0u;
                head->ProcessSeq   = 0ULL;
            } else if (d->AsId >= 1u && d->AsId < MAGI_MAX_AS_SLOTS &&
                       ctx->AsGeneration[d->AsId] == d->AsGeneration &&
                       ctx->AsSlotRootPa[d->AsId] != 0ULL) {
                head->AsId         = d->AsId;
                head->AsGeneration = d->AsGeneration;
            } else {
                /* AS was evicted again before attach: keep job live and arm DPC retry (never silently drop!). */
                head->AsId         = 0u;
                head->AsGeneration = 0u;
                InterlockedExchange(&ctx->PendingDeferredAsBind, 1);
            }
        }
    }
    MagiJmDrainPendingAtDirql(ctx, d->Slot, TRUE);
    return TRUE;
}

typedef struct _MAGI_JM_SYNC_AS_OP {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             AsId;
    ULONGLONG         RootPa;
    BOOLEAN           BumpGeneration;
    BOOLEAN           Claimed;
} MAGI_JM_SYNC_AS_OP;

static BOOLEAN APIENTRY MagiJmSyncTryClaimIdleAsRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_AS_OP *op = (MAGI_JM_SYNC_AS_OP *)Context;
    PMAGI_ADAPTER_CTX   ctx;
    ULONG               as;
    if (!op || !op->Ctx || op->AsId < 1u || op->AsId >= MAGI_MAX_AS_SLOTS) {
        return FALSE;
    }
    ctx = op->Ctx;
    as  = op->AsId;
    if (InterlockedCompareExchange(&ctx->AsActiveCount[as], 0, 0) != 0) {
        op->Claimed = FALSE;
        return TRUE;
    }
    if ((InterlockedCompareExchange(&ctx->PendingMmuUnlockMask, 0, 0) & (LONG)(1u << as)) != 0) {
        op->Claimed = FALSE;
        return TRUE;
    }
    /* C1: Atomically sever AS at DIRQL so MagiJmDrainPendingAtDirql cannot launch any job on it until published. */
    ctx->AsGeneration[as]++;
    ctx->AsSlotRootPa[as] = 0ULL;
    op->Claimed           = TRUE;
    return TRUE;
}

BOOLEAN MagiJmTryClaimIdleAs(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG AsId)
{
    MAGI_JM_SYNC_AS_OP op;
    if (!Ctx || AsId < 1u || AsId >= MAGI_MAX_AS_SLOTS) {
        return FALSE;
    }
    RtlZeroMemory(&op, sizeof(op));
    op.Ctx  = Ctx;
    op.AsId = AsId;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncTryClaimIdleAsRoutine, &op);
    return op.Claimed;
}

static BOOLEAN APIENTRY MagiJmSyncPublishAsRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_AS_OP *op = (MAGI_JM_SYNC_AS_OP *)Context;
    PMAGI_ADAPTER_CTX   ctx;
    ULONG               as;
    if (!op || !op->Ctx || op->AsId < 1u || op->AsId >= MAGI_MAX_AS_SLOTS) {
        return FALSE;
    }
    ctx = op->Ctx;
    as  = op->AsId;
    ctx->AsSlotRootPa[as] = op->RootPa;
    if (op->BumpGeneration) {
        ctx->AsGeneration[as]++;
    }
    return TRUE;
}

VOID MagiJmPublishAsRootPa(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG AsId,
    _In_ ULONGLONG RootPa,
    _In_ BOOLEAN BumpGeneration)
{
    MAGI_JM_SYNC_AS_OP op;
    if (!Ctx || AsId < 1u || AsId >= MAGI_MAX_AS_SLOTS) {
        return;
    }
    RtlZeroMemory(&op, sizeof(op));
    op.Ctx            = Ctx;
    op.AsId           = AsId;
    op.RootPa         = RootPa;
    op.BumpGeneration = BumpGeneration;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncPublishAsRoutine, &op);
}

VOID MagiJmAttachDeferredAs(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONGLONG ProcessSeq,
    _In_ ULONG FenceId,
    _In_ ULONG AsId,
    _In_ ULONG AsGeneration,
    _In_ BOOLEAN ConvertToSwRetire)
{
    MAGI_JM_SYNC_DEFERRED d;
    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES) {
        return;
    }
    RtlZeroMemory(&d, sizeof(d));
    d.Ctx               = Ctx;
    d.Slot              = Slot;
    d.ProcessSeq        = ProcessSeq;
    d.FenceId           = FenceId;
    d.AsId              = AsId;
    d.AsGeneration      = AsGeneration;
    d.ConvertToSwRetire = ConvertToSwRetire;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncAttachDeferredRoutine, &d);
}

static BOOLEAN APIENTRY MagiJmSyncKickDrainRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_DEFERRED *d = (MAGI_JM_SYNC_DEFERRED *)Context;
    if (!d || !d->Ctx || d->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    MagiJmDrainPendingAtDirql(d->Ctx, d->Slot, TRUE);
    return TRUE;
}

VOID MagiJmKickDrain(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot)
{
    MAGI_JM_SYNC_DEFERRED d;
    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES) {
        return;
    }
    RtlZeroMemory(&d, sizeof(d));
    d.Ctx  = Ctx;
    d.Slot = Slot;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncKickDrainRoutine, &d);
}

NTSTATUS MagiJmWaitFence(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG TargetFence,
    _In_ ULONG TimeoutMs,
    _Out_ PULONG OutCompletedFence)
{
    return MagiJmWaitFenceEx(Ctx, Slot, TargetFence, TimeoutMs, FALSE, OutCompletedFence);
}

NTSTATUS MagiJmWaitFenceEx(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG TargetFence,
    _In_ ULONG TimeoutMs,
    _In_ BOOLEAN SkipCpuInval,
    _Out_ PULONG OutCompletedFence)
{
    ULONGLONG start100ns;
    ULONGLONG max100ns;
    ULONG     maxMs;

    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES || !OutCompletedFence) {
        return STATUS_INVALID_PARAMETER;
    }

    maxMs      = (TimeoutMs > 5000u) ? 5000u : TimeoutMs;
    max100ns   = (ULONGLONG)maxMs * 10000ULL;
    start100ns = KeQueryInterruptTime();

    for (;;) {
        ULONG     completed         = 0u;
        BOOLEAN   jobFailed         = FALSE;
        ULONG     escapeFaultStatus = 0u;
        BOOLEAN   inFlight          = FALSE;
        ULONGLONG now100ns;

        /* Service any polled/deferred MMU faults at <= DISPATCH_LEVEL under AsLock. */
        if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            MagiMmuProcessPendingFaultsDpc(Ctx);
        }

        MagiJmSyncPollSlotEx(Ctx, Slot, TargetFence, &completed, &inFlight, &jobFailed, &escapeFaultStatus);
        if ((LONG)(completed - TargetFence) >= 0) {
            /* Non-coherent ARM64 (_CCA=0): invalidate CPU D-cache so CPU sees GPU output. */
            if (!SkipCpuInval && KeGetCurrentIrql() < DISPATCH_LEVEL) {
                MagiMmuInvalidateUserBosForCpu(Ctx);
            }
            if (jobFailed) {
                if (KeGetCurrentIrql() <= DISPATCH_LEVEL && Ctx->MaliMmioVa && Ctx->GpuPowered) {
                    static const char hex[] = "0123456789ABCDEF";
                    char line[128];
                    ULONG vals[6];
                    ULONG p = 0u, v, b;
                    const char *hdr = "MAGIKMD: JM_FAIL ";
                    vals[0] = Slot;
                    vals[1] = escapeFaultStatus;
                    vals[2] = JmRead32(Ctx, MALI_REG_MMU_IRQ_RAWSTAT);
                    vals[3] = Ctx->LastMmuFaultStatus;
                    vals[4] = (ULONG)(Ctx->LastMmuFaultVa & 0xFFFFFFFFu);
                    vals[5] = JmRead32(Ctx, MALI_REG_GPU_FAULTSTATUS);
                    while (*hdr && p < 30u) { line[p++] = *hdr++; }
                    for (v = 0u; v < 6u && (p + 10u) < sizeof(line); v++) {
                        if (v > 0u) { line[p++] = ' '; }
                        for (b = 0u; b < 8u; b++) {
                            line[p++] = hex[(vals[v] >> (28u - b * 4u)) & 0xFu];
                        }
                    }
                    line[p++] = '\n';
                    line[p]   = '\0';
                    MagiKmdRamoopsLog(Ctx, line);
                }
                *OutCompletedFence = completed;
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
            *OutCompletedFence = completed;
            return STATUS_SUCCESS;
        }

        now100ns = KeQueryInterruptTime();
        if (maxMs == 0u || (now100ns - start100ns) >= max100ns) {
            if (maxMs > 0u && Ctx->MaliMmioVa && Ctx->GpuPowered) {
                static const char hex[] = "0123456789ABCDEF";
                char line[128];
                ULONG vals[5];
                ULONG p = 0u, v, b;
                const char *hdr = "MAGIKMD: WAIT_TO ";
                vals[0] = JmRead32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_STATUS));
                vals[1] = JmRead32(Ctx, MALI_REG_JOB_IRQ_RAWSTAT);
                vals[2] = JmRead32(Ctx, MALI_REG_MMU_IRQ_RAWSTAT);
                vals[3] = Ctx->LastMmuFaultStatus;
                vals[4] = (ULONG)(Ctx->LastMmuFaultVa & 0xFFFFFFFFu);
                while (*hdr && p < 30u) { line[p++] = *hdr++; }
                for (v = 0u; v < 5u && (p + 10u) < sizeof(line); v++) {
                    if (v > 0u) { line[p++] = ' '; }
                    for (b = 0u; b < 8u; b++) {
                        line[p++] = hex[(vals[v] >> (28u - b * 4u)) & 0xFu];
                    }
                }
                line[p++] = '\n';
                line[p]   = '\0';
                MagiKmdRamoopsLog(Ctx, line);
            }
            *OutCompletedFence = completed;
            return (maxMs == 0u) ? STATUS_SUCCESS : STATUS_TIMEOUT;
        }

        if (KeGetCurrentIrql() < DISPATCH_LEVEL) {
            LARGE_INTEGER step;
            step.QuadPart = -10000LL; /* 1 ms relative (real wall-clock bounded by KeQueryInterruptTime) */
            (VOID)KeWaitForSingleObject(&Ctx->JmFenceEvent[Slot], Executive, KernelMode, FALSE, &step);
        } else {
            KeStallExecutionProcessor(50u);
        }
    }
}

static BOOLEAN MagiJmWaitSlotNotActive(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot, _In_ ULONG MaxMs)
{
    ULONGLONG start100ns = KeQueryInterruptTime();
    ULONGLONG limit100ns = (ULONGLONG)MaxMs * 10000ULL;

    for (;;) {
        if (JmRead32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_STATUS)) != 0x08u) {
            return TRUE;
        }
        if ((KeQueryInterruptTime() - start100ns) >= limit100ns) {
            return (JmRead32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_STATUS)) != 0x08u) ? TRUE : FALSE;
        }
        if (KeGetCurrentIrql() < DISPATCH_LEVEL) {
            LARGE_INTEGER step;
            step.QuadPart = -10000LL; /* 1 ms yield at PASSIVE/APC_LEVEL */
            KeDelayExecutionThread(KernelMode, FALSE, &step);
        } else {
            KeStallExecutionProcessor(10u);
        }
    }
}

typedef struct _MAGI_JM_SYNC_STOP {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Slot;
    BOOLEAN           HardStop;
    BOOLEAN           NeedGpuReset;
    BOOLEAN           AnyWddmAborted;
    ULONG             AbortedFence;
} MAGI_JM_SYNC_STOP;

static BOOLEAN APIENTRY MagiJmSyncIssueStopRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP  *st = (MAGI_JM_SYNC_STOP *)Context;
    MAGI_JM_SLOT_STATE *slotSt;
    BOOLEAN             hadPending = FALSE;
    ULONG               lastPendingFence;
    if (!st || !st->Ctx || st->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    slotSt = &st->Ctx->JmSlots[st->Slot];
    /* H2: Atomically supersede any active preemption before issuing engine reset stop. */
    slotSt->Stopping         = TRUE;
    slotSt->PreemptRequested = FALSE;
    slotSt->PreemptEscalated = FALSE;
    slotSt->PreemptFenceId   = 0u;
    slotSt->PreemptGeneration++;
    slotSt->StopToken++;
    lastPendingFence = MagiJmClearPendingAtDirql(st->Ctx, st->Slot, &hadPending);
    if (hadPending) {
        st->AnyWddmAborted = TRUE;
        st->AbortedFence   = lastPendingFence;
    }
    if (st->Ctx->MaliMmioVa && st->Ctx->GpuPowered) {
        JmWrite32(
            st->Ctx,
            MALI_REG_JS_SLOT(st->Slot, MALI_REG_JS0_COMMAND),
            st->HardStop ? MALI_JS_CMD_HARD_STOP : MALI_JS_CMD_SOFT_STOP);
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncEscalateHardStopRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP *st = (MAGI_JM_SYNC_STOP *)Context;
    if (!st || !st->Ctx || st->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    if (st->Ctx->MaliMmioVa && st->Ctx->GpuPowered &&
        JmRead32(st->Ctx, MALI_REG_JS_SLOT(st->Slot, MALI_REG_JS0_STATUS)) == 0x08u) {
        JmWrite32(st->Ctx, MALI_REG_JS_SLOT(st->Slot, MALI_REG_JS0_COMMAND), MALI_JS_CMD_HARD_STOP);
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncFinalizeStopRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP  *st = (MAGI_JM_SYNC_STOP *)Context;
    MAGI_JM_SLOT_STATE *slotSt;
    ULONG               slotBits;
    ULONG               jsSt = 0x04u;
    BOOLEAN             hadPending = FALSE;
    ULONG               lastPendingFence;

    if (!st || !st->Ctx || st->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    slotSt = &st->Ctx->JmSlots[st->Slot];

    if (st->Ctx->GpuResetInProgress || MagiIsAdmittedHwUnpowered(st->Ctx)) {
        /* H1/M1: Real hardware GPU is mid-reset/unpowered; keep Stopping/InFlight locked so ResetEngine returns STATUS_DEVICE_HUNG. */
        st->NeedGpuReset = TRUE;
        return TRUE;
    }
    if (st->Ctx->MaliMmioVa && st->Ctx->GpuPowered) {
        jsSt = JmRead32(st->Ctx, MALI_REG_JS_SLOT(st->Slot, MALI_REG_JS0_STATUS));
        if (jsSt == 0x08u) {
            /* Hardware slot still ACTIVE despite HARD_STOP: keep Stopping/InFlight/AsActiveCount locked and escalate reset. */
            if (slotSt->InFlight && slotSt->IsWddmSubmission) {
                if (!st->AnyWddmAborted ||
                    (LONG)(slotSt->LastSubmittedWddmFence - st->AbortedFence) > 0) {
                    st->AbortedFence = slotSt->LastSubmittedWddmFence;
                }
                st->AnyWddmAborted = TRUE;
            }
            st->NeedGpuReset = TRUE;
            return TRUE;
        }
        /* Clear any DONE/FAILED IRQ generated by the stop BEFORE accepting the next job on this slot. */
        slotBits = (1u << st->Slot) | (1u << (st->Slot + 16u));
        JmWrite32(st->Ctx, MALI_REG_JOB_IRQ_CLEAR, slotBits);
    }
    if (slotSt->InFlight) {
        if (slotSt->IsWddmSubmission) {
            if (slotSt->BoundAsId >= 1u && slotSt->BoundAsId < MAGI_MAX_AS_SLOTS) {
                InterlockedDecrement(&st->Ctx->AsActiveCount[slotSt->BoundAsId]);
            }
            if (!st->AnyWddmAborted ||
                (LONG)(slotSt->LastSubmittedWddmFence - st->AbortedFence) > 0) {
                st->AbortedFence = slotSt->LastSubmittedWddmFence;
            }
            st->AnyWddmAborted = TRUE;
        } else {
            ULONG escFence = slotSt->LastSubmittedEscapeFence;
            slotSt->FaultCount++;
            slotSt->LastStatus               = jsSt;
            slotSt->LastCompletedEscapeFence = escFence;
            MagiJmRecordEscapeFailureAtDirql(slotSt, escFence, (jsSt != 0u) ? jsSt : 0x04u);
            InterlockedExchange(&st->Ctx->PendingDpc, 1);
        }
    }
    lastPendingFence = MagiJmClearPendingAtDirql(st->Ctx, st->Slot, &hadPending);
    if (hadPending) {
        if (!st->AnyWddmAborted || (LONG)(lastPendingFence - st->AbortedFence) > 0) {
            st->AbortedFence = lastPendingFence;
        }
        st->AnyWddmAborted = TRUE;
    }
    slotSt->InFlight         = FALSE;
    slotSt->IsWddmSubmission = FALSE;
    slotSt->BoundAsId        = 0u;
    slotSt->BoundProcessSeq  = 0ULL;
    slotSt->PreemptRequested = FALSE;
    slotSt->PreemptEscalated = FALSE;
    slotSt->PreemptFenceId   = 0u;
    slotSt->PreemptGeneration++;
    slotSt->StopToken++;
    slotSt->OverflowLatched  = FALSE;
    slotSt->Stopping         = FALSE;
    return TRUE;
}

NTSTATUS MagiJmStopSlot(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ BOOLEAN HardStop,
    _Out_ PULONG OutAbortedFence)
{
    MAGI_JM_SYNC_STOP st;
    BOOLEAN           locked;

    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES || !OutAbortedFence) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutAbortedFence = 0u;
    RtlZeroMemory(&st, sizeof(st));
    st.Ctx      = Ctx;
    st.Slot     = Slot;
    st.HardStop = HardStop;

    locked = (KeGetCurrentIrql() <= APC_LEVEL) ? TRUE : FALSE;
    if (locked) {
        ExAcquireFastMutex(&Ctx->JmLock);
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ctx->PreemptTimerLock, &oldIrql);
        (VOID)KeCancelTimer(&Ctx->PreemptTimer[Slot]);
        KeReleaseSpinLock(&Ctx->PreemptTimerLock, oldIrql);
    }

    if (Ctx->MaliMmioVa && Ctx->GpuPowered) {
        BOOLEAN stopped;
        MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncIssueStopRoutine, &st);
        stopped = MagiJmWaitSlotNotActive(Ctx, Slot, 5u);
        if (!stopped && !HardStop) {
            MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncEscalateHardStopRoutine, &st);
            (VOID)MagiJmWaitSlotNotActive(Ctx, Slot, 5u);
        }
    }

    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncFinalizeStopRoutine, &st);
    if (st.NeedGpuReset) {
        /* C1: Single-engine ResetEngine failed to halt hung slot; do NOT reset all 3 nodes or fabricate
         * DMA_COMPLETED here. Return STATUS_DEVICE_HUNG so VidSch escalates cleanly to ResetFromTimeout. */
        if (locked) {
            ExReleaseFastMutex(&Ctx->JmLock);
        }
        *OutAbortedFence = 0u;
        return STATUS_DEVICE_HUNG;
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        KeSetEvent(&Ctx->JmFenceEvent[Slot], IO_NO_INCREMENT, FALSE);
    }
    if (locked) {
        ExReleaseFastMutex(&Ctx->JmLock);
    }
    *OutAbortedFence = st.AnyWddmAborted ? st.AbortedFence : 0u;
    return STATUS_SUCCESS;
}

static BOOLEAN APIENTRY MagiJmSyncStopAllNoResetIssueRoutine(_In_opt_ PVOID Context)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Context;
    ULONG             s;
    if (!ctx) {
        return FALSE;
    }
    if (ctx->MaliMmioVa && ctx->GpuPowered) {
        JmWrite32(ctx, MALI_REG_JOB_IRQ_MASK, 0u);
    }
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        MAGI_JM_SLOT_STATE *st = &ctx->JmSlots[s];
        /* M1: Clear PreemptRequested and bump generations BEFORE HARD_STOP so teardown emits zero DMA_PREEMPTED/DPC. */
        st->PreemptRequested = FALSE;
        st->PreemptEscalated = FALSE;
        st->PreemptFenceId   = 0u;
        st->PreemptGeneration++;
        st->StopToken++;
        st->Stopping         = TRUE;
        (VOID)MagiJmClearPendingAtDirql(ctx, s, NULL);
        if (ctx->MaliMmioVa && ctx->GpuPowered) {
            JmWrite32(ctx, MALI_REG_JS_SLOT(s, MALI_REG_JS0_COMMAND), MALI_JS_CMD_HARD_STOP);
        }
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncStopAllNoResetFinalizeRoutine(_In_opt_ PVOID Context)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Context;
    ULONG             s;
    if (!ctx) {
        return FALSE;
    }
    if (ctx->MaliMmioVa && ctx->GpuPowered) {
        JmWrite32(ctx, MALI_REG_JOB_IRQ_MASK, 0u);
        JmWrite32(ctx, MALI_REG_JOB_IRQ_CLEAR, 0xFFFFFFFFu);
    }
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        MAGI_JM_SLOT_STATE *st = &ctx->JmSlots[s];
        if (st->InFlight) {
            if (st->IsWddmSubmission) {
                if (st->BoundAsId >= 1u && st->BoundAsId < MAGI_MAX_AS_SLOTS) {
                    InterlockedDecrement(&ctx->AsActiveCount[st->BoundAsId]);
                }
            } else {
                ULONG escFence = st->LastSubmittedEscapeFence;
                st->LastStatus               = 0x04u;
                st->LastCompletedEscapeFence = escFence;
                MagiJmRecordEscapeFailureAtDirql(st, escFence, 0x04u);
            }
        }
        (VOID)MagiJmClearPendingAtDirql(ctx, s, NULL);
        st->InFlight         = FALSE;
        st->IsWddmSubmission = FALSE;
        st->BoundAsId        = 0u;
        st->BoundProcessSeq  = 0ULL;
        st->PreemptRequested = FALSE;
        st->PreemptEscalated = FALSE;
        st->PreemptFenceId   = 0u;
        st->PreemptGeneration++;
        st->StopToken++;
        st->OverflowLatched  = FALSE;
        st->Stopping         = MagiIsAdmittedHwUnpowered(ctx);
    }
    return TRUE;
}

/* Teardown-safe stop for StopDevice/RemoveDevice: hard-stops all slots with ZERO GPU reset and ZERO DPC queueing. */
VOID MagiJmStopAllSlotsNoReset(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG s;
    if (!Ctx) {
        return;
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        MagiJmCancelPreemptTimers(Ctx);
    }
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncStopAllNoResetIssueRoutine, Ctx);
    if (Ctx->MaliMmioVa && Ctx->GpuPowered) {
        for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
            (VOID)MagiJmWaitSlotNotActive(Ctx, s, 5u);
        }
    }
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncStopAllNoResetFinalizeRoutine, Ctx);
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
            KeSetEvent(&Ctx->JmFenceEvent[s], IO_NO_INCREMENT, FALSE);
        }
    }
}

typedef struct _MAGI_JM_SYNC_PREEMPT {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Slot;
    ULONG             PreemptionFenceId;
    ULONG             Generation;
    BOOLEAN           ArmTimer;
} MAGI_JM_SYNC_PREEMPT;

static BOOLEAN APIENTRY MagiJmSyncStartPreemptRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_PREEMPT *p = (MAGI_JM_SYNC_PREEMPT *)Context;
    MAGI_JM_SLOT_STATE   *st;
    if (!p || !p->Ctx || p->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    st = &p->Ctx->JmSlots[p->Slot];
    st->Stopping         = TRUE;
    st->PreemptRequested = TRUE;
    st->PreemptEscalated = FALSE;
    st->PreemptFenceId   = p->PreemptionFenceId;
    st->PreemptGeneration++;
    st->StopToken++;
    p->Generation        = st->PreemptGeneration;
    (VOID)MagiJmClearPendingAtDirql(p->Ctx, p->Slot, NULL);

    if (p->Ctx->GpuResetInProgress || MagiIsAdmittedHwUnpowered(p->Ctx)) {
        /* C1/M1: Admitted GPU is mid-reset or unpowered; keep Stopping & PreemptRequested locked
         * (completed cleanly by MagiJmSyncReinitHwOnlyRoutine or VidSch TDR). */
        p->ArmTimer = FALSE;
        return TRUE;
    }
    if (!st->InFlight || !p->Ctx->MaliMmioVa || !p->Ctx->MaliProbed || !p->Ctx->BoardEnv.pmu_allowed) {
        /* Slot already idle or software-only adapter: report DMA_PREEMPTED immediately with zero stall. */
        MagiJmCompletePreemptAtDirql(p->Ctx, p->Slot, TRUE);
        p->ArmTimer = FALSE;
        return TRUE;
    }

    JmWrite32(p->Ctx, MALI_REG_JS_SLOT(p->Slot, MALI_REG_JS0_COMMAND), MALI_JS_CMD_SOFT_STOP);
    p->ArmTimer = TRUE;
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncPreemptTimeoutRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_PREEMPT *p = (MAGI_JM_SYNC_PREEMPT *)Context;
    MAGI_JM_SLOT_STATE   *st;
    ULONG                 slotBits;
    if (!p || !p->Ctx || p->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    st = &p->Ctx->JmSlots[p->Slot];
    /* Ignore stale timer DPCs from earlier preemptions via monotonic PreemptGeneration check. */
    if (!st->PreemptRequested || st->PreemptGeneration != p->Generation) {
        p->ArmTimer = FALSE;
        return TRUE;
    }
    if (p->Ctx->GpuResetInProgress || MagiIsAdmittedHwUnpowered(p->Ctx)) {
        /* C1/M1: Admitted GPU is unpowered/mid-reset; keep preemption locked for ReinitHwOnly or VidSch TDR. */
        p->ArmTimer = FALSE;
        return TRUE;
    }
    if (p->Ctx->MaliMmioVa && p->Ctx->GpuPowered) {
        ULONG jsSt = JmRead32(p->Ctx, MALI_REG_JS_SLOT(p->Slot, MALI_REG_JS0_STATUS));
        if (jsSt == 0x08u) {
            if (!st->PreemptEscalated) {
                st->PreemptEscalated = TRUE;
                JmWrite32(p->Ctx, MALI_REG_JS_SLOT(p->Slot, MALI_REG_JS0_COMMAND), MALI_JS_CMD_HARD_STOP);
                p->ArmTimer = TRUE;
                return TRUE;
            }
            /* C5: Slot remained ACTIVE even after HARD_STOP; keep Stopping/InFlight/AsActiveCount locked
             * and do NOT report DMA_PREEMPTED so VidSch triggers TDR (ResetEngine/ResetFromTimeout). */
            p->ArmTimer = FALSE;
            return TRUE;
        }
        {
            ULONG   raw    = JmRead32(p->Ctx, MALI_REG_JOB_IRQ_RAWSTAT);
            BOOLEAN done   = ((raw & (1u << p->Slot)) != 0u || jsSt == 0x01u) ? TRUE : FALSE;
            BOOLEAN failed = ((raw & (1u << (p->Slot + 16u))) != 0u) ? TRUE : FALSE;
            slotBits = (1u << p->Slot) | (1u << (p->Slot + 16u));
            JmWrite32(p->Ctx, MALI_REG_JOB_IRQ_CLEAR, slotBits);
            /* M3: If job actually finished DONE before preemption timeout cleared IRQ, retire it first. */
            if (st->InFlight && done && !failed) {
                (VOID)MagiJmRetireSlotAtDirql(p->Ctx, p->Slot, FALSE, TRUE);
            }
        }
    }
    MagiJmCompletePreemptAtDirql(p->Ctx, p->Slot, TRUE);
    p->ArmTimer = FALSE;
    return TRUE;
}

static VOID MagiJmArmPreemptTimerLocked(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG Generation)
{
    KIRQL         oldIrql;
    LARGE_INTEGER due;

    due.QuadPart = -50000LL; /* 5 ms relative timeout */
    KeAcquireSpinLock(&Ctx->PreemptTimerLock, &oldIrql);
    if (Ctx->TimersArmed &&
        (LONG)(Generation - Ctx->PreemptDpcCtx[Slot].ExpectedGeneration) >= 0) {
        Ctx->PreemptDpcCtx[Slot].ExpectedGeneration = Generation;
        (VOID)KeSetTimer(&Ctx->PreemptTimer[Slot], due, &Ctx->PreemptDpc[Slot]);
    }
    KeReleaseSpinLock(&Ctx->PreemptTimerLock, oldIrql);
}

static VOID MagiJmPreemptTimeoutDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    MAGI_PREEMPT_DPC_CTX *dctx = (MAGI_PREEMPT_DPC_CTX *)DeferredContext;
    PMAGI_ADAPTER_CTX     adapter;
    MAGI_JM_SYNC_PREEMPT  p;
    KIRQL                 oldIrql;
    ULONG                 expectedGen;
    BOOLEAN               armed;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    if (!dctx || !dctx->Adapter || dctx->Slot >= MAGI_NUM_GPU_NODES) {
        return;
    }
    adapter = dctx->Adapter;
    KeAcquireSpinLock(&adapter->PreemptTimerLock, &oldIrql);
    armed       = adapter->TimersArmed;
    expectedGen = dctx->ExpectedGeneration;
    KeReleaseSpinLock(&adapter->PreemptTimerLock, oldIrql);
    if (!armed) {
        return;
    }

    RtlZeroMemory(&p, sizeof(p));
    p.Ctx        = adapter;
    p.Slot       = dctx->Slot;
    p.Generation = expectedGen;
    MagiSyncIrqMsg(adapter, MagiJmIrqMessage(adapter), MagiJmSyncPreemptTimeoutRoutine, &p);
    if (p.ArmTimer) {
        MagiJmArmPreemptTimerLocked(adapter, dctx->Slot, expectedGen);
    }
}

VOID MagiJmInitPreemptTimers(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG s;
    if (!Ctx) {
        return;
    }
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        Ctx->PreemptDpcCtx[s].Adapter            = Ctx;
        Ctx->PreemptDpcCtx[s].Slot               = s;
        Ctx->PreemptDpcCtx[s].ExpectedGeneration = 0u;
        KeInitializeTimer(&Ctx->PreemptTimer[s]);
        KeInitializeDpc(&Ctx->PreemptDpc[s], MagiJmPreemptTimeoutDpc, &Ctx->PreemptDpcCtx[s]);
    }
}

VOID MagiJmCancelPreemptTimers(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG s;
    KIRQL oldIrql;
    if (!Ctx || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }
    KeAcquireSpinLock(&Ctx->PreemptTimerLock, &oldIrql);
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        (VOID)KeCancelTimer(&Ctx->PreemptTimer[s]);
    }
    KeReleaseSpinLock(&Ctx->PreemptTimerLock, oldIrql);
}

/* Asynchronous preemption for DxgkDdiPreemptCommand (DISPATCH_LEVEL): zero busy-wait stall. */
VOID MagiJmPreemptSlot(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot, _In_ ULONG PreemptionFenceId)
{
    MAGI_JM_SYNC_PREEMPT p;
    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES) {
        return;
    }
    RtlZeroMemory(&p, sizeof(p));
    p.Ctx               = Ctx;
    p.Slot              = Slot;
    p.PreemptionFenceId = PreemptionFenceId;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncStartPreemptRoutine, &p);
    if (p.ArmTimer) {
        MagiJmArmPreemptTimerLocked(Ctx, Slot, p.Generation);
    }
}

ULONG MagiJmReadCompletedWddmFence(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot)
{
    MAGI_JM_SYNC_POLL poll;
    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES) {
        return 0u;
    }
    RtlZeroMemory(&poll, sizeof(poll));
    poll.Ctx  = Ctx;
    poll.Slot = Slot;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncPollRoutine, &poll);
    return poll.CompletedFence;
}

typedef struct _MAGI_JM_SYNC_STOP_AS0 {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Slot;
    ULONG             StopToken;
    BOOLEAN           Stopped;
    BOOLEAN           NeedGpuReset;
} MAGI_JM_SYNC_STOP_AS0;

static BOOLEAN APIENTRY MagiJmSyncIssueStopAs0Routine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP_AS0 *st = (MAGI_JM_SYNC_STOP_AS0 *)Context;
    PMAGI_ADAPTER_CTX      ctx;
    ULONG                  slot;
    ULONG                  slotBits;

    if (!st || !st->Ctx || st->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    if (st->Ctx->GpuResetInProgress || MagiIsAdmittedHwUnpowered(st->Ctx)) {
        /* L1/M1: Admitted GPU is unpowered/mid-reset; fail closed and require reset escalation. */
        st->NeedGpuReset = TRUE;
        return TRUE;
    }
    if (!st->Ctx->MaliMmioVa || !st->Ctx->GpuPowered) {
        return FALSE;
    }
    ctx      = st->Ctx;
    slot     = st->Slot;
    slotBits = (1u << slot) | (1u << (slot + 16u));

    /* First retire any already-completed job cleanly via the unified helper. */
    if (ctx->JmSlots[slot].InFlight && !ctx->JmSlots[slot].Stopping) {
        ULONG raw = JmRead32(ctx, MALI_REG_JOB_IRQ_RAWSTAT);
        if ((raw & slotBits) != 0u) {
            BOOLEAN failed = ((raw & (1u << (slot + 16u))) != 0u) ? TRUE : FALSE;
            JmWrite32(ctx, MALI_REG_JOB_IRQ_CLEAR, raw & slotBits);
            (VOID)MagiJmRetireSlotAtDirql(ctx, slot, failed, TRUE);
        }
    }

    /* Atomically verify slot still belongs to an AS0 escape job before issuing HARD_STOP. */
    if (ctx->JmSlots[slot].InFlight &&
        !ctx->JmSlots[slot].IsWddmSubmission &&
        ctx->JmSlots[slot].BoundAsId == 0u) {
        ctx->JmSlots[slot].Stopping = TRUE;
        ctx->JmSlots[slot].StopToken++;
        st->StopToken = ctx->JmSlots[slot].StopToken;
        JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_COMMAND), MALI_JS_CMD_HARD_STOP);
        st->Stopped = TRUE;
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncFinalizeStopAs0Routine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP_AS0 *st = (MAGI_JM_SYNC_STOP_AS0 *)Context;
    PMAGI_ADAPTER_CTX      ctx;
    MAGI_JM_SLOT_STATE    *slotSt;
    ULONG                  slot;
    ULONG                  slotBits;
    ULONG                  jsSt;

    if (!st || !st->Ctx || st->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    if (st->Ctx->GpuResetInProgress || MagiIsAdmittedHwUnpowered(st->Ctx)) {
        /* L1/M1: Admitted GPU is unpowered/mid-reset; fail closed and require reset escalation. */
        st->NeedGpuReset = TRUE;
        return TRUE;
    }
    if (!st->Ctx->MaliMmioVa || !st->Ctx->GpuPowered) {
        return FALSE;
    }
    ctx      = st->Ctx;
    slot     = st->Slot;
    slotSt   = &ctx->JmSlots[slot];
    slotBits = (1u << slot) | (1u << (slot + 16u));

    /* H3/C1: If preemption or another stop/reset superseded our StopToken, do NOT clobber Stopping state;
     * if our AS0 job is still in flight, require GPU reset escalation so caller never frees live DMA pages. */
    if (slotSt->StopToken != st->StopToken) {
        if (slotSt->InFlight && !slotSt->IsWddmSubmission && slotSt->BoundAsId == 0u) {
            st->NeedGpuReset = TRUE;
        }
        return TRUE;
    }

    if (slotSt->InFlight &&
        !slotSt->IsWddmSubmission &&
        slotSt->BoundAsId == 0u) {
        jsSt = JmRead32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_STATUS));
        if (jsSt == 0x08u) {
            /* Slot remained ACTIVE despite HARD_STOP: keep Stopping=TRUE, do NOT drain Pending[], escalate reset. */
            st->NeedGpuReset = TRUE;
            return TRUE;
        }
        JmWrite32(ctx, MALI_REG_JOB_IRQ_CLEAR, slotBits);
        if (slotSt->PreemptRequested) {
            MagiJmCompletePreemptAtDirql(ctx, slot, TRUE);
            return TRUE;
        }
        {
            ULONG escFence = slotSt->LastSubmittedEscapeFence;
            slotSt->FaultCount++;
            slotSt->LastStatus               = jsSt;
            slotSt->LastCompletedEscapeFence = escFence;
            MagiJmRecordEscapeFailureAtDirql(slotSt, escFence, (jsSt != 0u) ? jsSt : 0x04u);
        }
        slotSt->InFlight         = FALSE;
        slotSt->IsWddmSubmission = FALSE;
        slotSt->BoundAsId        = 0u;
        slotSt->BoundProcessSeq  = 0ULL;
        slotSt->StopToken++;
        slotSt->Stopping         = FALSE;
        /* Drain any WDDM FIFO entries that were queued behind this stopped AS0 escape job. */
        MagiJmDrainPendingAtDirql(ctx, slot, TRUE);
        InterlockedExchange(&ctx->PendingDpc, 1);
    } else if (!slotSt->InFlight && !slotSt->PreemptRequested) {
        slotSt->StopToken++;
        slotSt->Stopping = FALSE;
        MagiJmDrainPendingAtDirql(ctx, slot, TRUE);
    }
    return TRUE;
}

/* Caller MUST hold Ctx->JmLock (global lock order: g_MagiRegistryLock -> JmLock -> ScmiLock -> MmuLock -> AsLock). */
BOOLEAN MagiJmStopAs0Jobs(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG   s;
    BOOLEAN needReset = FALSE;
    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->MaliProbed || !Ctx->BoardEnv.pmu_allowed) {
        return TRUE;
    }
    if (!Ctx->GpuPowered) {
        /* M2: Admitted real GPU is unpowered/mid-reset; fail closed so caller does not unmap/free AS0 pages. */
        return FALSE;
    }
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        MAGI_JM_SYNC_STOP_AS0 st;
        RtlZeroMemory(&st, sizeof(st));
        st.Ctx  = Ctx;
        st.Slot = s;
        MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncIssueStopAs0Routine, &st);
        if (st.Stopped) {
            (VOID)MagiJmWaitSlotNotActive(Ctx, s, 5u);
            MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncFinalizeStopAs0Routine, &st);
            if (st.NeedGpuReset) {
                needReset = TRUE;
            } else if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
                KeSetEvent(&Ctx->JmFenceEvent[s], IO_NO_INCREMENT, FALSE);
            }
        } else if (st.NeedGpuReset) {
            needReset = TRUE;
        }
    }
    if (needReset) {
        /* Escalate a wedged slot via hardware-only GPU reset (preserves WDDM Pending[] and LastCompletedFence). */
        return MagiJmEscalateGpuReset(Ctx);
    }
    return TRUE;
}

typedef struct _MAGI_JM_SYNC_STOP_PROC {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Slot;
    ULONGLONG         ProcessSeq;
    ULONG             AsId;
    ULONG             StopToken;
    BOOLEAN           Stopped;
    BOOLEAN           NeedGpuReset;
} MAGI_JM_SYNC_STOP_PROC;

static BOOLEAN APIENTRY MagiJmSyncIssueStopProcRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP_PROC *req = (MAGI_JM_SYNC_STOP_PROC *)Context;
    PMAGI_ADAPTER_CTX       ctx;
    MAGI_JM_SLOT_STATE     *st;
    ULONG                   slot;
    ULONG                   i;

    if (!req || !req->Ctx || req->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    ctx  = req->Ctx;
    slot = req->Slot;
    st   = &ctx->JmSlots[slot];

    /* H1/M1: Mutate matching Pending[] entries IN-PLACE (strictly by ProcessSeq when non-zero). */
    if (st->Pending && st->PendingCap > 0u) {
        for (i = 0u; i < st->PendingCount; i++) {
            ULONG idx = (st->PendingHead + i) % st->PendingCap;
            MAGI_JM_PENDING_ITEM *item = &st->Pending[idx];
            BOOLEAN match = (req->ProcessSeq != 0ULL)
                                ? (item->ProcessSeq == req->ProcessSeq)
                                : (req->AsId >= 1u && req->AsId < MAGI_MAX_AS_SLOTS && item->AsId == req->AsId);
            if (!item->IsSwRetire && match) {
                item->IsSwRetire   = TRUE;
                item->JcGpuVa      = 0ULL;
                item->AsId         = 0u;
                item->AsGeneration = 0u;
                item->ProcessSeq   = 0ULL;
            }
        }
    }

    /* H1: Match in-flight WDDM job strictly by ProcessSeq when non-zero so a new process reusing AsId is untouched. */
    {
        BOOLEAN matchInFlight = (st->InFlight && st->IsWddmSubmission) &&
                                ((req->ProcessSeq != 0ULL)
                                     ? (st->BoundProcessSeq == req->ProcessSeq)
                                     : (req->AsId >= 1u && req->AsId < MAGI_MAX_AS_SLOTS && st->BoundAsId == req->AsId));
        if (matchInFlight) {
            st->Stopping = TRUE;
            st->StopToken++;
            req->StopToken = st->StopToken;
            if (ctx->MaliMmioVa && ctx->GpuPowered) {
                JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_COMMAND), MALI_JS_CMD_HARD_STOP);
            }
            req->Stopped = TRUE;
        } else if (!st->InFlight && !st->Stopping) {
            /* Immediately retire any newly-converted software-retire head items in strict FIFO order. */
            MagiJmDrainPendingAtDirql(ctx, slot, TRUE);
        }
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncFinalizeStopProcRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP_PROC *req = (MAGI_JM_SYNC_STOP_PROC *)Context;
    PMAGI_ADAPTER_CTX       ctx;
    MAGI_JM_SLOT_STATE     *st;
    ULONG                   slot;
    ULONG                   slotBits;
    BOOLEAN                 matchInFlight;

    if (!req || !req->Ctx || req->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    ctx           = req->Ctx;
    slot          = req->Slot;
    st            = &ctx->JmSlots[slot];
    slotBits      = (1u << slot) | (1u << (slot + 16u));
    matchInFlight = (st->InFlight && st->IsWddmSubmission) &&
                    ((req->ProcessSeq != 0ULL)
                         ? (st->BoundProcessSeq == req->ProcessSeq)
                         : (req->AsId >= 1u && req->AsId < MAGI_MAX_AS_SLOTS && st->BoundAsId == req->AsId));

    /* H3/C1: Never release Stopping if our StopToken was superseded; if our target process job is still in flight,
     * require GPU reset escalation so caller never unmaps page tables beneath live DMA. */
    if (st->StopToken != req->StopToken) {
        if (matchInFlight) {
            req->NeedGpuReset = TRUE;
        }
        return TRUE;
    }

    if (matchInFlight) {
        if (ctx->GpuResetInProgress || MagiIsAdmittedHwUnpowered(ctx)) {
            /* H1/M1: Admitted GPU is wedged/unpowered/mid-reset; escalate reset without fabricating DMA_COMPLETED. */
            req->NeedGpuReset = TRUE;
            return TRUE;
        }
        if (ctx->MaliMmioVa && ctx->GpuPowered) {
            if (JmRead32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_STATUS)) == 0x08u) {
                req->NeedGpuReset = TRUE;
                return TRUE;
            }
            JmWrite32(ctx, MALI_REG_JOB_IRQ_CLEAR, slotBits);
        }
        if (st->PreemptRequested) {
            MagiJmCompletePreemptAtDirql(ctx, slot, TRUE);
            return TRUE;
        }
        if (st->BoundAsId >= 1u && st->BoundAsId < MAGI_MAX_AS_SLOTS) {
            InterlockedDecrement(&ctx->AsActiveCount[st->BoundAsId]);
        }
        st->LastCompletedFence = st->LastSubmittedWddmFence;
        st->InFlight           = FALSE;
        st->IsWddmSubmission   = FALSE;
        st->BoundAsId          = 0u;
        st->BoundProcessSeq    = 0ULL;
        st->StopToken++;
        st->Stopping           = FALSE;
        MagiJmNotifyWddmFenceAtDirql(ctx, slot, st->LastCompletedFence, TRUE);
        MagiJmDrainPendingAtDirql(ctx, slot, TRUE);
    } else if (!st->InFlight && !st->PreemptRequested) {
        st->StopToken++;
        st->Stopping = FALSE;
        MagiJmDrainPendingAtDirql(ctx, slot, TRUE);
    }
    return TRUE;
}

BOOLEAN MagiJmStopJobsForProcess(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG ProcessSeq, _In_ ULONG AsId)
{
    ULONG   s;
    BOOLEAN needReset = FALSE;
    BOOLEAN locked;
    BOOLEAN ok = TRUE;

    if (!Ctx || (ProcessSeq == 0ULL && (AsId == 0u || AsId >= MAGI_MAX_AS_SLOTS))) {
        return FALSE;
    }
    locked = (KeGetCurrentIrql() <= APC_LEVEL) ? TRUE : FALSE;
    if (locked) {
        ExAcquireFastMutex(&Ctx->JmLock);
    }
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        MAGI_JM_SYNC_STOP_PROC req;
        RtlZeroMemory(&req, sizeof(req));
        req.Ctx        = Ctx;
        req.Slot       = s;
        req.ProcessSeq = ProcessSeq;
        req.AsId       = AsId;
        MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncIssueStopProcRoutine, &req);
        if (req.Stopped) {
            if (Ctx->MaliMmioVa && Ctx->GpuPowered) {
                (VOID)MagiJmWaitSlotNotActive(Ctx, s, 5u);
            }
            MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncFinalizeStopProcRoutine, &req);
            if (req.NeedGpuReset) {
                needReset = TRUE;
            }
        }
    }
    if (needReset) {
        ok = MagiJmEscalateGpuReset(Ctx);
    }
    if (locked) {
        ExReleaseFastMutex(&Ctx->JmLock);
    }
    return ok;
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

    /* Use MmWriteCombined (Normal Non-Cacheable) to avoid Device-nGnRnE RtlZeroMemory/memset faults on ARM64. */
    boVa = (UCHAR *)MmAllocateContiguousMemorySpecifyCache(4096u, lowAddr, highAddr, boundary, MmWriteCombined);
    if (!boVa) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(boVa, 4096u);
    boPa = MmGetPhysicalAddress(boVa);

    ExAcquireFastMutex(&Ctx->JmLock);
    status = MagiMmuMapSinglePage(Ctx, gpuVa, (ULONGLONG)boPa.QuadPart);
    if (!NT_SUCCESS(status)) {
        ExReleaseFastMutex(&Ctx->JmLock);
        MmFreeContiguousMemory(boVa);
        return status;
    }

    /* Pack two chained Bifrost v7 Write Value Jobs: IMM_64 magic + live GPU Cycle Counter. */
    j0 = (mali_v7_write_value_job_t *)(boVa + 0x000u);
    j1 = (mali_v7_write_value_job_t *)(boVa + 0x040u);
    mali_v7_pack_write_value_job(j0, 1u, 0u, gpuVa + 0x100ULL, MALI_V7_WRITE_VAL_IMM_64, expMagic, gpuVa + 0x040ULL);
    mali_v7_pack_write_value_job(j1, 2u, 1u, gpuVa + 0x108ULL, MALI_V7_WRITE_VAL_CYCLE_COUNTER, 0ULL, 0ULL);
    MagiArm64DsbSy();

    fence = (ULONG)InterlockedIncrement((volatile LONG *)&Ctx->NextEscapeFence);
    if (fence == 0u) {
        fence = (ULONG)InterlockedIncrement((volatile LONG *)&Ctx->NextEscapeFence);
    }
    {
        BOOLEAN safeToFree = TRUE;
        status = MagiJmSubmitJobChain(Ctx, 1u, 0u, gpuVa, 0ULL, fence, FALSE);
        if (NT_SUCCESS(status)) {
            BOOLEAN   completedOk = FALSE;
            ULONGLONG start100ns  = KeQueryInterruptTime();
            ULONGLONG deadline    = start100ns + (50ULL * 10000ULL); /* 50 ms bounded wait */

            /* Fast short-spin <= 50 us (5 * 10 us) for typical 10 us hardware completion, then PASSIVE/APC yield. */
            for (i = 0u; i < 5u; i++) {
                ULONG   completedEscape = 0u;
                BOOLEAN inFlight        = FALSE;
                MagiMmuProcessPendingFaultsDpc(Ctx);
                MagiJmSyncPollSlot(Ctx, 1u, &completedEscape, &inFlight);
                if ((LONG)(completedEscape - fence) >= 0) {
                    completedOk = TRUE;
                    break;
                }
                KeStallExecutionProcessor(10u);
            }
            while (!completedOk && KeQueryInterruptTime() < deadline) {
                LARGE_INTEGER step;
                ULONG         completedEscape = 0u;
                BOOLEAN       inFlight        = FALSE;
                step.QuadPart = -10000LL; /* 1 ms relative yield */
                (VOID)KeWaitForSingleObject(&Ctx->JmFenceEvent[1], Executive, KernelMode, FALSE, &step);
                MagiMmuProcessPendingFaultsDpc(Ctx);
                MagiJmSyncPollSlot(Ctx, 1u, &completedEscape, &inFlight);
                if ((LONG)(completedEscape - fence) >= 0) {
                    completedOk = TRUE;
                    break;
                }
            }
            Reply->elapsed_us = (uint32_t)((KeQueryInterruptTime() - start100ns) / 10ULL);
            if (!completedOk) {
                /* Atomically hard-stop only AS0 jobs before unmapping selftest page (never kills WDDM paging). */
                safeToFree = MagiJmStopAs0Jobs(Ctx);
                if (!safeToFree) {
                    MagiKmdRamoopsLog(Ctx, "MAGIKMD: StopAs0 fail on selftest\n");
                }
            }
        }

        MagiArm64DsbSy();
        outMagic  = (volatile ULONGLONG *)(boVa + 0x100u);
        outCycles = (volatile ULONGLONG *)(boVa + 0x108u);

        Reply->observed_magic    = *outMagic;
        Reply->gpu_cycle_counter = *outCycles;
        Reply->js_status         = (Ctx->PmuDomainPowered || Ctx->GpuPowered)
                                       ? JmRead32(Ctx, MALI_REG_JS_SLOT(1u, MALI_REG_JS0_STATUS))
                                       : 0u;
        Reply->mmu_fault_count   = (uint32_t)Ctx->MmuFaultCount;
        Reply->passed            = (Reply->observed_magic == expMagic) ? 1u : 0u;

        /* Unmap GPU VA and flush AS0 BEFORE freeing physical memory; never free if GPU remained wedged. */
        MagiMmuUnmapSinglePage(Ctx, gpuVa);
        ExReleaseFastMutex(&Ctx->JmLock);
        if (safeToFree) {
            MmFreeContiguousMemory(boVa);
        }
    }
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
        if ((done || failed) && Ctx->JmSlots[s].InFlight) {
            if (Ctx->JmSlots[s].Stopping) {
                /* While Stopping==TRUE, NEVER emit DMA_COMPLETED on FAILED/STOPPED; only true DONE may complete. */
                if (done && !failed) {
                    (VOID)MagiJmRetireSlotAtDirql(Ctx, s, FALSE, FALSE);
                }
                if (Ctx->JmSlots[s].PreemptRequested) {
                    MagiJmCompletePreemptAtDirql(Ctx, s, FALSE);
                    InterlockedExchange(&Ctx->PendingDpc, 1);
                }
            } else {
                (VOID)MagiJmRetireSlotAtDirql(Ctx, s, failed, FALSE);
            }
        }
    }

    return TRUE;
}
