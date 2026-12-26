/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * RK3562 VOP2 (0xFF400000) hardware scanout page-flip and 60 Hz VSync controller.
 *
 * Uses an explicit allowlist of RK3562 VOP2 primary window {CTRL, YRGB_MST, EN_BIT}
 * registers (silicon-verified Esmart0 Region0 @ +0x1810/+0x1814 on DOOGEE U10) so
 * flips never touch disabled windows, UV/CBR planes, or out-of-range MMIO.
 */

#include "magikmd.h"

/* RK3562 VOP2 global register latch (REG_CFG_DONE); VP0 IRQ offsets live in magikmd.h (0x00A0..0x00A8). */
#define RK3562_VOP2_REG_CFG_DONE       0x0000u
/* BIT16 = VP0 cfg_done write-mask, BIT15 = GLB_CFG_DONE_EN (must remain set), BIT0 = VP0 cfg_done. */
#define RK3562_VOP2_VP0_CFG_DONE_VAL   0x00018001u
#define RK3562_VOP2_WIN_SPACE_MIN      0x1000u
#define RK3562_VOP2_WIN_SPACE_LIMIT    0x2000u

typedef struct _MAGI_VOP2_WIN_DESC {
    ULONG CtrlOffset;
    ULONG YrgbMstOffset;
    ULONG EnableBit;
} MAGI_VOP2_WIN_DESC;

/* Explicit allowlist of RK3562 VOP2 primary windows strictly inside 0x1000..0x1FFC. */
static const MAGI_VOP2_WIN_DESC g_Rk3562Vop2Windows[] = {
    { 0x1810u, 0x1814u, 0x00000001u }, /* Esmart0 Region0 (live U-Boot/UEFI drm-logo on DOOGEE U10) */
    { 0x1A10u, 0x1A14u, 0x00000001u }, /* Esmart1 Region0 */
    { 0x1C10u, 0x1C14u, 0x00000001u }, /* Esmart2 Region0 */
    { 0x1E10u, 0x1E14u, 0x00000001u }, /* Esmart3 Region0 */
    { 0x1000u, 0x1010u, 0x00000001u }, /* Cluster0 Win0 */
};

BOOLEAN MagiVopFindLiveWindowOffset(
    _In_ PMAGI_ADAPTER_CTX Ctx,
    _In_ ULONG TargetPhys,
    _Out_ PULONG OutMstOffset)
{
    volatile UCHAR * vopBase;
    SIZE_T           vopBytes;
    ULONG            i;

    if (!OutMstOffset) {
        return FALSE;
    }
    *OutMstOffset = 0u;

    if (!Ctx || !Ctx->BoardEnv.vop_flip_allowed ||
        TargetPhys == 0u || (TargetPhys & 3u) != 0u) {
        return FALSE;
    }
    vopBase  = (volatile UCHAR *)ReadPointerAcquire((PVOID volatile *)&Ctx->VopMmioVa);
    vopBytes = Ctx->VopMmioBytes;
    if (!vopBase || vopBytes < RK3562_VOP2_WIN_SPACE_LIMIT) {
        return FALSE;
    }

    for (i = 0u; i < (ULONG)(sizeof(g_Rk3562Vop2Windows) / sizeof(g_Rk3562Vop2Windows[0])); i++) {
        ULONG ctrlOff = g_Rk3562Vop2Windows[i].CtrlOffset;
        ULONG mstOff  = g_Rk3562Vop2Windows[i].YrgbMstOffset;
        ULONG enBit   = g_Rk3562Vop2Windows[i].EnableBit;
        ULONG ctrlVal;
        ULONG mstVal;

        if (ctrlOff < RK3562_VOP2_WIN_SPACE_MIN || ctrlOff + 4u > RK3562_VOP2_WIN_SPACE_LIMIT ||
            mstOff < RK3562_VOP2_WIN_SPACE_MIN || mstOff + 4u > RK3562_VOP2_WIN_SPACE_LIMIT) {
            continue;
        }
        ctrlVal = READ_REGISTER_ULONG((volatile ULONG *)(vopBase + ctrlOff));
        if (ctrlVal == 0xFFFFFFFFu || (ctrlVal & enBit) == 0u) {
            continue;
        }
        mstVal = READ_REGISTER_ULONG((volatile ULONG *)(vopBase + mstOff));
        if (mstVal == TargetPhys) {
            *OutMstOffset = mstOff;
            return TRUE;
        }
    }
    return FALSE;
}

VOID MagiVopProbeLiveWindow(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    volatile UCHAR * vopBase;
    SIZE_T           vopBytes;
    ULONG            mstOff = 0u;
    ULONGLONG        phys64;

    if (!Ctx) {
        return;
    }

    WriteBooleanRelease(&Ctx->VopHwFlipActive, FALSE);
    KeMemoryBarrier();
    Ctx->VopWinMstOffset = 0u;
    Ctx->ActiveFbPhys    = 0ULL;
    Ctx->Caps.flags     &= ~MAGI_CAP_FLAG_VOP_HW_FLIP;

    if (!Ctx->BoardEnv.vop_flip_allowed) {
        return;
    }
    vopBase  = (volatile UCHAR *)ReadPointerAcquire((PVOID volatile *)&Ctx->VopMmioVa);
    vopBytes = Ctx->VopMmioBytes;
    if (!vopBase) {
        return;
    }

    /* Proactively mask and clear any bootloader-armed VP0 interrupts BEFORE IrqsArmed becomes TRUE. */
    if (vopBytes >= 0x100u) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_EN), 0xFFFF0000u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_CLEAR), 0xFFFFFFFFu);
        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_STATUS));
        MagiArm64DsbSy();
    }

    if (vopBytes < RK3562_VOP2_WIN_SPACE_LIMIT ||
        !Ctx->DisplayActive || Ctx->PostDisplay.PhysicAddress.QuadPart <= 0) {
        return;
    }

    phys64 = (ULONGLONG)Ctx->PostDisplay.PhysicAddress.QuadPart;
    if (phys64 >= 0x100000000ULL || (phys64 & 3ULL) != 0ULL) {
        return;
    }

    if (MagiVopFindLiveWindowOffset(Ctx, (ULONG)phys64, &mstOff)) {
        Ctx->VopWinMstOffset = mstOff;
        Ctx->ActiveFbPhys    = phys64;
        KeMemoryBarrier();
        WriteBooleanRelease(&Ctx->VopHwFlipActive, TRUE);
        Ctx->Caps.flags     |= MAGI_CAP_FLAG_VOP_HW_FLIP;
    }
}

static BOOLEAN APIENTRY MagiVopQuiesceSyncRoutine(_In_opt_ PVOID Arg)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Arg;
    volatile UCHAR *  vopBase;
    SIZE_T            vopBytes;

    if (!ctx) {
        return FALSE;
    }
    vopBase  = (volatile UCHAR *)ReadPointerAcquire((PVOID volatile *)&ctx->VopMmioVa);
    vopBytes = ctx->VopMmioBytes;
    if (ctx->BoardEnv.vop_flip_allowed && vopBase && vopBytes >= 0x100u) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_EN), 0xFFFF0000u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_CLEAR), 0xFFFFFFFFu);
        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_STATUS));
        MagiArm64DsbSy();
    }
    ctx->VSyncEnabled = FALSE;
    WriteBooleanRelease(&ctx->VopHwFlipActive, FALSE);
    KeMemoryBarrier();
    ctx->VopWinMstOffset = 0u;
    ctx->ActiveFbPhys    = 0ULL;
    ctx->Caps.flags     &= ~MAGI_CAP_FLAG_VOP_HW_FLIP;
    return TRUE;
}

VOID MagiVopQuiesceAtDirql(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    if (!Ctx) {
        return;
    }
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiVopQuiesceSyncRoutine, Ctx);
}

typedef struct _MAGI_VOP_FLIP_SYNC_ARG {
    PMAGI_ADAPTER_CTX Ctx;
    ULONGLONG         PhysAddr;
    BOOLEAN           Result;
} MAGI_VOP_FLIP_SYNC_ARG;

static BOOLEAN MagiVopFlipExecute(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG PhysAddr)
{
    volatile UCHAR * vopBase;
    SIZE_T           vopBytes;
    ULONG            mstOff;

    if (!Ctx || !Ctx->BoardEnv.vop_flip_allowed || !ReadBooleanAcquire(&Ctx->VopHwFlipActive)) {
        return FALSE;
    }
    KeMemoryBarrier();
    vopBase  = (volatile UCHAR *)ReadPointerAcquire((PVOID volatile *)&Ctx->VopMmioVa);
    vopBytes = Ctx->VopMmioBytes;
    mstOff   = Ctx->VopWinMstOffset;
    if (!vopBase ||
        vopBytes < RK3562_VOP2_WIN_SPACE_LIMIT ||
        mstOff < RK3562_VOP2_WIN_SPACE_MIN ||
        (mstOff & 3u) != 0u ||
        ((SIZE_T)mstOff + 4u) > RK3562_VOP2_WIN_SPACE_LIMIT ||
        ((SIZE_T)mstOff + 4u) > vopBytes ||
        PhysAddr == 0ULL || PhysAddr >= 0x100000000ULL || (PhysAddr & 3ULL) != 0ULL) {
        return FALSE;
    }

    /* Drain CPU WC/NC framebuffer stores to DRAM before pointing VOP2 DMA at PhysAddr. */
    MagiArm64DsbSy();
    WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + mstOff), (ULONG)PhysAddr);
    /* Commit shadow window register on next VBlank while preserving GLB_CFG_DONE_EN (BIT15). */
    WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_REG_CFG_DONE), RK3562_VOP2_VP0_CFG_DONE_VAL);
    (VOID)READ_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_REG_CFG_DONE));
    MagiArm64DsbSy();

    Ctx->ActiveFbPhys = PhysAddr;
    Ctx->FlipCount++;
    return TRUE;
}

static BOOLEAN APIENTRY MagiVopFlipSyncRoutine(_In_opt_ PVOID Arg)
{
    MAGI_VOP_FLIP_SYNC_ARG * req = (MAGI_VOP_FLIP_SYNC_ARG *)Arg;
    if (!req || !req->Ctx) {
        return FALSE;
    }
    req->Result = MagiVopFlipExecute(req->Ctx, req->PhysAddr);
    return req->Result;
}

BOOLEAN MagiVopFlipAddress(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG PhysAddr)
{
    MAGI_VOP_FLIP_SYNC_ARG req;

    if (!Ctx || !Ctx->BoardEnv.vop_flip_allowed) {
        return FALSE;
    }
    req.Ctx      = Ctx;
    req.PhysAddr = PhysAddr;
    req.Result   = FALSE;
    MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiVopFlipSyncRoutine, &req);
    return req.Result;
}

/* Direct non-synchronized flip for HIGH_LEVEL bugcheck display recovery (MagiSystemDisplayEnable). */
BOOLEAN MagiVopFlipAddressDirectNoSync(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG PhysAddr)
{
    return MagiVopFlipExecute(Ctx, PhysAddr);
}

typedef struct _MAGI_VOP_VSYNC_SYNC_ARG {
    PMAGI_ADAPTER_CTX Ctx;
    BOOLEAN           Enable;
} MAGI_VOP_VSYNC_SYNC_ARG;

static BOOLEAN APIENTRY MagiVopSetVSyncSyncRoutine(_In_opt_ PVOID Arg)
{
    MAGI_VOP_VSYNC_SYNC_ARG * req = (MAGI_VOP_VSYNC_SYNC_ARG *)Arg;
    PMAGI_ADAPTER_CTX         ctx;
    volatile UCHAR *          vopBase;
    SIZE_T                    vopBytes;

    if (!req || !req->Ctx) {
        return FALSE;
    }
    ctx      = req->Ctx;
    vopBase  = (volatile UCHAR *)ReadPointerAcquire((PVOID volatile *)&ctx->VopMmioVa);
    vopBytes = ctx->VopMmioBytes;

    if (!ctx->BoardEnv.vop_flip_allowed || !vopBase || vopBytes < 0x100u) {
        ctx->VSyncEnabled = FALSE;
        return TRUE;
    }

    if (req->Enable && ReadBooleanAcquire(&ctx->VopHwFlipActive) && ReadBooleanAcquire(&ctx->IrqsArmed)) {
        /* Clear all pending VP0 bits and mask [15:1] so only Frame Start (BIT0) is enabled. */
        WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_CLEAR), 0xFFFFFFFFu);
        ctx->VSyncEnabled = TRUE;
        WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_EN), 0xFFFF0000u | RK3562_VOP2_VP0_FS_INTR_BIT);
        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_EN));
        MagiArm64DsbSy();
    } else {
        /* Disable ALL VP0 interrupt bits BEFORE clearing so no stale IRQ can latch in between. */
        WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_EN), 0xFFFF0000u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_CLEAR), 0xFFFFFFFFu);
        (VOID)READ_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_STATUS));
        MagiArm64DsbSy();
        ctx->VSyncEnabled = FALSE;
    }
    return TRUE;
}

static BOOLEAN APIENTRY MagiSwVSyncBarrierSyncRoutine(_In_opt_ PVOID Arg)
{
    UNREFERENCED_PARAMETER(Arg);
    return TRUE;
}

static BOOLEAN APIENTRY MagiSwVSyncNotifySyncRoutine(_In_opt_ PVOID Arg)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Arg;
    if (!ctx || !ctx->FullWddmActive || !ReadBooleanAcquire(&ctx->IrqsArmed) ||
        !ReadBooleanAcquire(&ctx->SwVSyncEnabled) || ReadBooleanAcquire(&ctx->VopHwFlipActive)) {
        return FALSE;
    }
    ctx->VSyncCount++;
    if (ctx->Dxgk.DxgkCbNotifyInterrupt) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA note;
        ULONGLONG fbPhys = ctx->ActiveFbPhys
                               ? ctx->ActiveFbPhys
                               : (ULONGLONG)ctx->PostDisplay.PhysicAddress.QuadPart;
        RtlZeroMemory(&note, sizeof(note));
        note.InterruptType                      = DXGK_INTERRUPT_CRTC_VSYNC;
        note.CrtcVsync.VidPnTargetId            = MAGI_VIDPN_TARGET_ID;
        note.CrtcVsync.PhysicalAddress.QuadPart = (LONGLONG)fbPhys;
        ctx->Dxgk.DxgkCbNotifyInterrupt(ctx->Dxgk.DeviceHandle, &note);
        if (ctx->Dxgk.DxgkCbQueueDpc) {
            ctx->Dxgk.DxgkCbQueueDpc(ctx->Dxgk.DeviceHandle);
        }
    }
    return TRUE;
}

static KDEFERRED_ROUTINE MagiSwVSyncDpcRoutine;
static VOID MagiSwVSyncDpcRoutine(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)DeferredContext;
    KIRQL             oldIrql;
    LARGE_INTEGER     due;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    if (!ctx || !ReadBooleanAcquire(&ctx->IrqsArmed)) {
        return;
    }
    MagiSyncIrqMsg(ctx, MagiJmIrqMessage(ctx), MagiSwVSyncNotifySyncRoutine, ctx);

    KeAcquireSpinLock(&ctx->PreemptTimerLock, &oldIrql);
    if (ctx->TimersArmed && ReadBooleanAcquire(&ctx->SwVSyncEnabled) && ReadBooleanAcquire(&ctx->IrqsArmed) &&
        !ReadBooleanAcquire(&ctx->VopHwFlipActive)) {
        due.QuadPart = -166667LL; /* 60 Hz relative interval */
        (VOID)KeSetTimer(&ctx->SwVSyncTimer, due, &ctx->SwVSyncDpc);
    }
    KeReleaseSpinLock(&ctx->PreemptTimerLock, oldIrql);
}

VOID MagiVopInitSwVSyncTimer(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    if (!Ctx) {
        return;
    }
    WriteBooleanRelease(&Ctx->SwVSyncEnabled, FALSE);
    KeInitializeTimer(&Ctx->SwVSyncTimer);
    KeInitializeDpc(&Ctx->SwVSyncDpc, MagiSwVSyncDpcRoutine, Ctx);
}

VOID MagiVopCancelSwVSyncTimer(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    KIRQL oldIrql;
    if (!Ctx || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }
    KeAcquireSpinLock(&Ctx->PreemptTimerLock, &oldIrql);
    WriteBooleanRelease(&Ctx->SwVSyncEnabled, FALSE);
    (VOID)KeCancelTimer(&Ctx->SwVSyncTimer);
    KeReleaseSpinLock(&Ctx->PreemptTimerLock, oldIrql);
}

VOID MagiVopSetVSyncEnable(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ BOOLEAN Enable)
{
    MAGI_VOP_VSYNC_SYNC_ARG req;
    KIRQL                   oldIrql;
    LARGE_INTEGER           due;
    BOOLEAN                 armedSw = FALSE;

    if (!Ctx || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }
    if (ReadBooleanAcquire(&Ctx->VopHwFlipActive)) {
        MagiVopCancelSwVSyncTimer(Ctx);
        req.Ctx    = Ctx;
        req.Enable = Enable;
        MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiVopSetVSyncSyncRoutine, &req);
        return;
    }
    /* Full WDDM without VOP2 HW VSync IRQ (e.g. non-DOOGEE boards / QEMU): 60 Hz software VSync timer. */
    KeAcquireSpinLock(&Ctx->PreemptTimerLock, &oldIrql);
    if (Enable && Ctx->FullWddmActive && Ctx->TimersArmed && ReadBooleanAcquire(&Ctx->IrqsArmed)) {
        WriteBooleanRelease(&Ctx->SwVSyncEnabled, TRUE);
        due.QuadPart = -166667LL;
        (VOID)KeSetTimer(&Ctx->SwVSyncTimer, due, &Ctx->SwVSyncDpc);
        armedSw = TRUE;
    } else {
        WriteBooleanRelease(&Ctx->SwVSyncEnabled, FALSE);
        (VOID)KeCancelTimer(&Ctx->SwVSyncTimer);
    }
    KeReleaseSpinLock(&Ctx->PreemptTimerLock, oldIrql);
    if (!armedSw) {
        /* DIRQL barrier: ensure any in-flight MagiSwVSyncNotifySyncRoutine finishes before returning. */
        MagiSyncIrqMsg(Ctx, MagiJmIrqMessage(Ctx), MagiSwVSyncBarrierSyncRoutine, Ctx);
    }
}

BOOLEAN MagiVopHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    volatile UCHAR * vopBase;
    SIZE_T           vopBytes;
    ULONG            st;
    ULONG            mask;
    ULONG            wanted;
    ULONG            unwanted;
    BOOLEAN          hwFlip;

    if (!Ctx || !Ctx->BoardEnv.vop_flip_allowed) {
        return FALSE;
    }
    vopBase  = (volatile UCHAR *)ReadPointerAcquire((PVOID volatile *)&Ctx->VopMmioVa);
    vopBytes = Ctx->VopMmioBytes;
    if (!vopBase || vopBytes < 0x100u) {
        return FALSE;
    }

    st = READ_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_STATUS));
    if (st == 0xFFFFFFFFu) {
        return FALSE;
    }
    mask = st & 0xFFFFu;
    if (mask == 0u) {
        return FALSE;
    }

    /* Mask any unexpected or unrequested VP0 interrupt sources so level-triggered GSIV 167 cannot storm. */
    hwFlip   = ReadBooleanAcquire(&Ctx->VopHwFlipActive);
    wanted   = (Ctx->VSyncEnabled && hwFlip) ? RK3562_VOP2_VP0_FS_INTR_BIT : 0u;
    unwanted = mask & ~wanted;
    if (unwanted != 0u) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_EN), (unwanted << 16));
    }

    /* Acknowledge ALL asserted VP0 interrupt bits and flush posted APB write before GIC EOI. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_CLEAR), (mask << 16) | mask);
    (VOID)READ_REGISTER_ULONG((volatile ULONG *)(vopBase + RK3562_VOP2_VP0_INTR_STATUS));
    MagiArm64DsbSy();

    if ((mask & RK3562_VOP2_VP0_FS_INTR_BIT) != 0u && hwFlip && Ctx->VSyncEnabled) {
        Ctx->VSyncCount++;
        if (Ctx->FullWddmActive && Ctx->Dxgk.DxgkCbNotifyInterrupt) {
            DXGKARGCB_NOTIFY_INTERRUPT_DATA note;
            RtlZeroMemory(&note, sizeof(note));
            note.InterruptType                      = DXGK_INTERRUPT_CRTC_VSYNC;
            note.CrtcVsync.VidPnTargetId            = MAGI_VIDPN_TARGET_ID;
            note.CrtcVsync.PhysicalAddress.QuadPart = (LONGLONG)Ctx->ActiveFbPhys;
            Ctx->Dxgk.DxgkCbNotifyInterrupt(Ctx->Dxgk.DeviceHandle, &note);
            InterlockedExchange(&Ctx->PendingDpc, 1);
        }
    }
    return TRUE;
}
