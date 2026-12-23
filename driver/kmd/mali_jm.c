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

static VOID MagiJmClearPendingAtDirql(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot)
{
    MAGI_JM_SLOT_STATE *st = &Ctx->JmSlots[Slot];
    while (st->PendingCount > 0u) {
        MAGI_JM_PENDING_ITEM item = st->Pending[st->PendingHead];
        st->PendingHead = (st->PendingHead + 1u) % MAGI_JM_PENDING_CAP;
        st->PendingCount--;
        st->LastSubmittedWddmFence = item.FenceId;
        if (!item.IsSwRetire && item.AsId >= 1u && item.AsId < MAGI_MAX_AS_SLOTS) {
            InterlockedDecrement(&Ctx->AsActiveCount[item.AsId]);
        }
    }
    st->PendingHead = 0u;
    st->PendingTail = 0u;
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

    while (!st->InFlight && !st->Stopping && st->PendingCount > 0u) {
        MAGI_JM_PENDING_ITEM item = st->Pending[st->PendingHead];
        if (!item.IsSwRetire && Ctx->MaliMmioVa && Ctx->GpuPowered && item.JcGpuVa != 0ULL) {
            ULONG cfg;
            if (JmRead32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_COMMAND_NEXT)) != 0u) {
                break;
            }
            st->PendingHead = (st->PendingHead + 1u) % MAGI_JM_PENDING_CAP;
            st->PendingCount--;

            cfg = (item.AsId & 0xFu) |
                  MALI_JS_CFG_START_FLUSH_CLEAN_INVALIDATE |
                  MALI_JS_CFG_END_FLUSH_CLEAN_INVALIDATE |
                  MALI_JS_CFG_THREAD_PRI_DEFAULT;
            st->LastSubmittedFence     = item.FenceId;
            st->LastSubmittedWddmFence = item.FenceId;
            st->BoundAsId              = item.AsId;
            st->InFlight               = TRUE;
            st->IsWddmSubmission       = TRUE;
            InterlockedIncrement64((volatile LONG64 *)&Ctx->JmSubmitCount);
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_HEAD_NEXT_LO), (ULONG)(item.JcGpuVa & 0xFFFFFFFFu));
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_HEAD_NEXT_HI), (ULONG)(item.JcGpuVa >> 32));
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_AFFINITY_NEXT_LO), (ULONG)(item.AffinityMask & 0xFFFFFFFFu));
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_AFFINITY_NEXT_HI), (ULONG)(item.AffinityMask >> 32));
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_CONFIG_NEXT), cfg);
            JmWrite32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_COMMAND_NEXT), MALI_JS_CMD_START);
            break;
        }

        /* Software-retire FIFO entry strictly in order once all preceding jobs on Slot have finished. */
        st->PendingHead = (st->PendingHead + 1u) % MAGI_JM_PENDING_CAP;
        st->PendingCount--;
        if (!item.IsSwRetire && item.AsId >= 1u && item.AsId < MAGI_MAX_AS_SLOTS) {
            InterlockedDecrement(&Ctx->AsActiveCount[item.AsId]);
        }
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
        MagiJmClearPendingAtDirql(ctx, s);
        ctx->JmSlots[s].LastSubmittedFence       = 0u;
        ctx->JmSlots[s].LastSubmittedWddmFence   = 0u;
        ctx->JmSlots[s].LastEnqueuedWddmFence    = 0u;
        ctx->JmSlots[s].LastSubmittedEscapeFence = 0u;
        ctx->JmSlots[s].LastCompletedFence       = 0u;
        ctx->JmSlots[s].LastCompletedEscapeFence = 0u;
        ctx->JmSlots[s].InFlight                 = FALSE;
        ctx->JmSlots[s].IsWddmSubmission         = FALSE;
        ctx->JmSlots[s].Stopping                 = FALSE;
        ctx->JmSlots[s].BoundAsId                = 0u;
        ctx->JmSlots[s].FaultCount               = 0u;
    }

    if (init->UnmaskIrqs && ctx->MaliMmioVa && ctx->GpuPowered) {
        /* Unmask DONE [2:0] and FAILED [18:16] for JS0..JS2. */
        JmWrite32(ctx, MALI_REG_JOB_IRQ_MASK, 0x00070007u);
    }
    return TRUE;
}

VOID MagiJmInit(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    MAGI_JM_SYNC_INIT init;
    if (!Ctx) {
        return;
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
        Ctx->JmSlots[Slot].FaultCount++;
        Ctx->JmSlots[Slot].LastStatus = JmRead32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_STATUS));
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

    if (notifyWddm && boundAs >= 1u && boundAs < MAGI_MAX_AS_SLOTS) {
        InterlockedDecrement(&Ctx->AsActiveCount[boundAs]);
    }
    InterlockedExchange(&Ctx->PendingDpc, 1);

    /* Notify VidSch ONLY for WDDM submissions (never for private Escape/Selftest fences). */
    if (notifyWddm) {
        MagiJmNotifyWddmFenceAtDirql(Ctx, Slot, Ctx->JmSlots[Slot].LastCompletedFence, QueueDpcNow);
    }

    /* Immediately start or retire the next queued WDDM FIFO entry on this slot in strict order. */
    MagiJmDrainPendingAtDirql(Ctx, Slot, QueueDpcNow);
    return TRUE;
}

typedef struct _MAGI_JM_SYNC_POLL {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Slot;
    ULONG             CompletedFence;
    ULONG             CompletedEscapeFence;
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
            BOOLEAN failed = ((raw & (1u << (slot + 16u))) != 0u) ? TRUE : FALSE;
            JmWrite32(ctx, MALI_REG_JOB_IRQ_CLEAR, raw & slotBits);
            (VOID)MagiJmRetireSlotAtDirql(ctx, slot, failed, TRUE);
        }
    }
    p->CompletedFence       = ctx->JmSlots[slot].LastCompletedFence;
    p->CompletedEscapeFence = ctx->JmSlots[slot].LastCompletedEscapeFence;
    p->InFlight             = ctx->JmSlots[slot].InFlight;
    return TRUE;
}

static VOID MagiJmSyncPollSlot(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _Out_ PULONG CompletedEscapeFence,
    _Out_ PBOOLEAN InFlight)
{
    MAGI_JM_SYNC_POLL poll;
    poll.Ctx                  = Ctx;
    poll.Slot                 = Slot;
    poll.CompletedFence       = 0u;
    poll.CompletedEscapeFence = 0u;
    poll.InFlight             = FALSE;

    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncPollRoutine, &poll);
    *CompletedEscapeFence = poll.CompletedEscapeFence;
    *InFlight             = poll.InFlight;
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
    if (ctx->JmSlots[slot].Stopping ||
        ctx->JmSlots[slot].InFlight ||
        JmRead32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_COMMAND_NEXT)) != 0u) {
        s->Busy = TRUE;
        return FALSE;
    }

    ctx->JmSlots[slot].LastSubmittedFence = s->FenceId;
    if (s->IsWddmSubmission) {
        ctx->JmSlots[slot].LastSubmittedWddmFence = s->FenceId;
    } else {
        ctx->JmSlots[slot].LastSubmittedEscapeFence = s->FenceId;
    }
    ctx->JmSlots[slot].BoundAsId          = s->AsId;
    ctx->JmSlots[slot].InFlight           = TRUE;
    ctx->JmSlots[slot].IsWddmSubmission   = s->IsWddmSubmission;
    InterlockedIncrement64((volatile LONG64 *)&ctx->JmSubmitCount);
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_HEAD_NEXT_LO), (ULONG)(s->JcGpuVa & 0xFFFFFFFFu));
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_HEAD_NEXT_HI), (ULONG)(s->JcGpuVa >> 32));
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_AFFINITY_NEXT_LO), (ULONG)(s->AffinityMask & 0xFFFFFFFFu));
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_AFFINITY_NEXT_HI), (ULONG)(s->AffinityMask >> 32));
    JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_CONFIG_NEXT), s->Cfg);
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
    if (s->Ctx->JmSlots[s->Slot].InFlight) {
        s->Busy = TRUE;
        return FALSE;
    }
    s->Ctx->JmSlots[s->Slot].LastSubmittedFence       = s->FenceId;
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
    ULONG               cfg;
    MAGI_JM_SYNC_SUBMIT sub;
    ULONG               waitMs;

    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES || AsId >= MAGI_MAX_AS_SLOTS) {
        return STATUS_INVALID_PARAMETER;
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

    /* If AS0 was switched to UNMAPPED after a prior unhandled fault, restore AS0 before next submit. */
    if (AsId == 0u && (InterlockedAnd(&Ctx->AsFaultedMask, ~(LONG)1) & 1) != 0) {
        MagiMmuRestoreAs0(Ctx);
    }

    /* Non-coherent ARM64 (_CCA=0): clean CPU D-cache for pinned user BOs before GPU reads them. */
    if (KeGetCurrentIrql() < DISPATCH_LEVEL) {
        MagiMmuFlushUserBosForGpu(Ctx);
    }

    if (AffinityMask == 0ULL) {
        AffinityMask = Ctx->Caps.shader_present ? Ctx->Caps.shader_present : 1ULL;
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
    PMAGI_ADAPTER_CTX    Ctx;
    ULONG                Slot;
    MAGI_JM_PENDING_ITEM Item;
    BOOLEAN              Queued;
} MAGI_JM_SYNC_WDDM_FIFO;

static BOOLEAN APIENTRY MagiJmSyncWddmEnqueueRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_WDDM_FIFO *req = (MAGI_JM_SYNC_WDDM_FIFO *)Context;
    MAGI_JM_SLOT_STATE     *st;

    if (!req || !req->Ctx || req->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    st = &req->Ctx->JmSlots[req->Slot];
    if (st->Stopping || st->PendingCount >= MAGI_JM_PENDING_CAP) {
        req->Queued = FALSE;
        return FALSE;
    }
    st->Pending[st->PendingTail] = req->Item;
    st->PendingTail = (st->PendingTail + 1u) % MAGI_JM_PENDING_CAP;
    st->PendingCount++;
    st->LastEnqueuedWddmFence = req->Item.FenceId;
    req->Queued = TRUE;

    /* If the slot is currently idle, immediately launch or software-retire in strict FIFO order. */
    MagiJmDrainPendingAtDirql(req->Ctx, req->Slot, TRUE);
    return TRUE;
}

NTSTATUS MagiJmSubmitWddmFifo(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG AsId,
    _In_ ULONGLONG JcGpuVa,
    _In_ ULONG FenceId,
    _In_ BOOLEAN IsSwRetire)
{
    MAGI_JM_SYNC_WDDM_FIFO req;
    ULONG                  attempt;

    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES || AsId >= MAGI_MAX_AS_SLOTS) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(&req, sizeof(req));
    req.Ctx               = Ctx;
    req.Slot              = Slot;
    req.Item.JcGpuVa      = IsSwRetire ? 0ULL : JcGpuVa;
    req.Item.AffinityMask = Ctx->Caps.shader_present ? Ctx->Caps.shader_present : 1ULL;
    req.Item.AsId         = AsId;
    req.Item.FenceId      = FenceId;
    req.Item.IsSwRetire   = IsSwRetire;
    req.Queued            = FALSE;

    for (attempt = 0u; attempt < 50u; attempt++) {
        MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncWddmEnqueueRoutine, &req);
        if (req.Queued) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(10u);
    }
    return STATUS_DEVICE_BUSY;
}

NTSTATUS MagiJmWaitFence(
    _Inout_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG Slot,
    _In_ ULONG TargetFence,
    _In_ ULONG TimeoutMs,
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
        ULONG     completed = 0u;
        BOOLEAN   inFlight  = FALSE;
        ULONGLONG now100ns;

        /* Service any polled/deferred MMU faults at <= DISPATCH_LEVEL under AsLock. */
        if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            MagiMmuProcessPendingFaultsDpc(Ctx);
        }

        MagiJmSyncPollSlot(Ctx, Slot, &completed, &inFlight);
        if ((LONG)(completed - TargetFence) >= 0) {
            /* Non-coherent ARM64 (_CCA=0): invalidate CPU D-cache so CPU sees GPU output. */
            if (KeGetCurrentIrql() < DISPATCH_LEVEL) {
                MagiMmuInvalidateUserBosForCpu(Ctx);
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

typedef struct _MAGI_JM_SYNC_STOP {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Slot;
    BOOLEAN           HardStop;
    ULONG             AbortedFence;
} MAGI_JM_SYNC_STOP;

static BOOLEAN APIENTRY MagiJmSyncIssueStopRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP *st = (MAGI_JM_SYNC_STOP *)Context;
    if (!st || !st->Ctx || st->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    /* Block ISR/WDDM/Escape from launching any new job on this slot while stopping. */
    st->Ctx->JmSlots[st->Slot].Stopping = TRUE;
    MagiJmClearPendingAtDirql(st->Ctx, st->Slot);
    if (st->Ctx->MaliMmioVa && st->Ctx->GpuPowered) {
        JmWrite32(
            st->Ctx,
            MALI_REG_JS_SLOT(st->Slot, MALI_REG_JS0_COMMAND),
            st->HardStop ? MALI_JS_CMD_HARD_STOP : MALI_JS_CMD_SOFT_STOP);
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncFinalizeStopRoutine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP *st = (MAGI_JM_SYNC_STOP *)Context;
    ULONG              slotBits;
    if (!st || !st->Ctx || st->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    if (st->Ctx->MaliMmioVa && st->Ctx->GpuPowered) {
        if (JmRead32(st->Ctx, MALI_REG_JS_SLOT(st->Slot, MALI_REG_JS0_STATUS)) == 0x08u) {
            JmWrite32(st->Ctx, MALI_REG_JS_SLOT(st->Slot, MALI_REG_JS0_COMMAND), MALI_JS_CMD_HARD_STOP);
        }
        /* Clear any DONE/FAILED IRQ generated by the stop BEFORE accepting the next job on this slot. */
        slotBits = (1u << st->Slot) | (1u << (st->Slot + 16u));
        JmWrite32(st->Ctx, MALI_REG_JOB_IRQ_CLEAR, slotBits);
    }
    if (st->Ctx->JmSlots[st->Slot].InFlight &&
        st->Ctx->JmSlots[st->Slot].IsWddmSubmission &&
        st->Ctx->JmSlots[st->Slot].BoundAsId >= 1u &&
        st->Ctx->JmSlots[st->Slot].BoundAsId < MAGI_MAX_AS_SLOTS) {
        InterlockedDecrement(&st->Ctx->AsActiveCount[st->Ctx->JmSlots[st->Slot].BoundAsId]);
    }
    MagiJmClearPendingAtDirql(st->Ctx, st->Slot);
    st->AbortedFence                            = st->Ctx->JmSlots[st->Slot].LastEnqueuedWddmFence;
    st->Ctx->JmSlots[st->Slot].InFlight         = FALSE;
    st->Ctx->JmSlots[st->Slot].IsWddmSubmission = FALSE;
    st->Ctx->JmSlots[st->Slot].BoundAsId        = 0u;
    st->Ctx->JmSlots[st->Slot].Stopping         = FALSE;
    return TRUE;
}

ULONG MagiJmStopSlot(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Slot, _In_ BOOLEAN HardStop)
{
    MAGI_JM_SYNC_STOP st;
    ULONG             tries;
    if (!Ctx || Slot >= MAGI_NUM_GPU_NODES) {
        return 0u;
    }
    st.Ctx          = Ctx;
    st.Slot         = Slot;
    st.HardStop     = HardStop;
    st.AbortedFence = Ctx->JmSlots[Slot].LastEnqueuedWddmFence;
    if (Ctx->MaliMmioVa && Ctx->GpuPowered) {
        MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncIssueStopRoutine, &st);

        /* Wait (bounded 5 ms) for hardware slot to leave ACTIVE (0x08) before clearing IRQ / unmapping memory. */
        for (tries = 0u; tries < 500u; tries++) {
            ULONG jsSt = JmRead32(Ctx, MALI_REG_JS_SLOT(Slot, MALI_REG_JS0_STATUS));
            if (jsSt != 0x08u) {
                break;
            }
            KeStallExecutionProcessor(10u);
        }
    }

    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncFinalizeStopRoutine, &st);
    return st.AbortedFence;
}

typedef struct _MAGI_JM_SYNC_STOP_AS0 {
    PMAGI_ADAPTER_CTX Ctx;
    ULONG             Slot;
    BOOLEAN           Stopped;
} MAGI_JM_SYNC_STOP_AS0;

static BOOLEAN APIENTRY MagiJmSyncIssueStopAs0Routine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP_AS0 *st = (MAGI_JM_SYNC_STOP_AS0 *)Context;
    PMAGI_ADAPTER_CTX      ctx;
    ULONG                  slot;
    ULONG                  slotBits;

    if (!st || !st->Ctx || !st->Ctx->MaliMmioVa || !st->Ctx->GpuPowered || st->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    ctx      = st->Ctx;
    slot     = st->Slot;
    slotBits = (1u << slot) | (1u << (slot + 16u));

    /* First retire any already-completed job cleanly via the unified helper. */
    if (ctx->JmSlots[slot].InFlight) {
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
        JmWrite32(ctx, MALI_REG_JS_SLOT(slot, MALI_REG_JS0_COMMAND), MALI_JS_CMD_HARD_STOP);
        st->Stopped = TRUE;
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiJmSyncFinalizeStopAs0Routine(_In_opt_ PVOID Context)
{
    MAGI_JM_SYNC_STOP_AS0 *st = (MAGI_JM_SYNC_STOP_AS0 *)Context;
    PMAGI_ADAPTER_CTX      ctx;
    ULONG                  slot;
    ULONG                  slotBits;

    if (!st || !st->Ctx || !st->Ctx->MaliMmioVa || !st->Ctx->GpuPowered || st->Slot >= MAGI_NUM_GPU_NODES) {
        return FALSE;
    }
    ctx      = st->Ctx;
    slot     = st->Slot;
    slotBits = (1u << slot) | (1u << (slot + 16u));

    if (ctx->JmSlots[slot].InFlight &&
        !ctx->JmSlots[slot].IsWddmSubmission &&
        ctx->JmSlots[slot].BoundAsId == 0u) {
        JmWrite32(ctx, MALI_REG_JOB_IRQ_CLEAR, slotBits);
        ctx->JmSlots[slot].InFlight         = FALSE;
        ctx->JmSlots[slot].IsWddmSubmission = FALSE;
        ctx->JmSlots[slot].BoundAsId        = 0u;
        /* Drain any WDDM FIFO entries that were queued behind this stopped AS0 escape job. */
        MagiJmDrainPendingAtDirql(ctx, slot, TRUE);
        InterlockedExchange(&ctx->PendingDpc, 1);
    }
    return TRUE;
}

VOID MagiJmStopAs0Jobs(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG s;
    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered) {
        return;
    }
    for (s = 0u; s < MAGI_NUM_GPU_NODES; s++) {
        MAGI_JM_SYNC_STOP_AS0 st;
        st.Ctx     = Ctx;
        st.Slot    = s;
        st.Stopped = FALSE;
        MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncIssueStopAs0Routine, &st);
        if (st.Stopped) {
            ULONG tries;
            for (tries = 0u; tries < 500u; tries++) {
                ULONG jsSt = JmRead32(Ctx, MALI_REG_JS_SLOT(s, MALI_REG_JS0_STATUS));
                if (jsSt != 0x08u) {
                    break;
                }
                KeStallExecutionProcessor(10u);
            }
            MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiJmSyncFinalizeStopAs0Routine, &st);
        }
    }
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
    KeMemoryBarrier();

    fence = (ULONG)InterlockedIncrement((volatile LONG *)&Ctx->NextEscapeFence);
    if (fence == 0u) {
        fence = (ULONG)InterlockedIncrement((volatile LONG *)&Ctx->NextEscapeFence);
    }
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
            if (!inFlight && (LONG)(completedEscape - fence) >= 0) {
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
            if (!inFlight && (LONG)(completedEscape - fence) >= 0) {
                completedOk = TRUE;
                break;
            }
        }
        Reply->elapsed_us = (uint32_t)((KeQueryInterruptTime() - start100ns) / 10ULL);
        if (!completedOk) {
            /* Atomically hard-stop only AS0 jobs before unmapping selftest page (never kills WDDM paging). */
            MagiJmStopAs0Jobs(Ctx);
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

    /* Unmap GPU VA and flush AS0 BEFORE freeing physical memory (eliminates GPU MMU UAF). */
    MagiMmuUnmapSinglePage(Ctx, gpuVa);
    ExReleaseFastMutex(&Ctx->JmLock);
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
        if ((done || failed) && Ctx->JmSlots[s].InFlight) {
            (VOID)MagiJmRetireSlotAtDirql(Ctx, s, failed, FALSE);
        }
    }

    return TRUE;
}
