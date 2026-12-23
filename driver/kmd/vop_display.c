/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * RK3562 VOP2 (0xFF400000) hardware scanout page-flip and 60 Hz VSync controller.
 *
 * Automatically discovers the live VOP2 window YRGB_MST address register matching the
 * U-Boot / UEFI drm-logo framebuffer (0xF9E00000) so DWM flips execute in zero-copy
 * hardware without hardcoding a specific Esmart/Cluster window index.
 */

#include "magikmd.h"

/* RK3562 VOP2 global register latch (REG_CFG_DONE); VP0 IRQ offsets live in magikmd.h (0x00A0..0x00A8). */
#define RK3562_VOP2_REG_CFG_DONE       0x0000u

VOID MagiVopProbeLiveWindow(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG off;
    ULONG targetPhys;

    if (!Ctx || !Ctx->VopMmioVa || Ctx->VopMmioBytes < 0x2000u ||
        !Ctx->DisplayActive || Ctx->PostDisplay.PhysicAddress.QuadPart == 0) {
        return;
    }

    targetPhys = (ULONG)(Ctx->PostDisplay.PhysicAddress.QuadPart & 0xFFFFFFFFu);
    Ctx->VopHwFlipActive = FALSE;
    Ctx->VopWinMstOffset = 0u;

    /* Scan VOP2 window register space (0x1000..0x1FFC) for the live drm-logo scanout base. */
    for (off = 0x1000u; off + 4u <= Ctx->VopMmioBytes; off += 4u) {
        ULONG val = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->VopMmioVa + off));
        if (val == targetPhys) {
            Ctx->VopWinMstOffset = off;
            Ctx->VopHwFlipActive = TRUE;
            Ctx->ActiveFbPhys    = (ULONGLONG)targetPhys;
            Ctx->Caps.flags     |= MAGI_CAP_FLAG_VOP_HW_FLIP;
            break;
        }
    }
}

BOOLEAN MagiVopFlipAddress(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONGLONG PhysAddr)
{
    if (!Ctx || !Ctx->VopMmioVa || !Ctx->VopHwFlipActive ||
        PhysAddr == 0ULL || PhysAddr >= 0x100000000ULL) {
        return FALSE;
    }

    WRITE_REGISTER_ULONG(
        (volatile ULONG *)((volatile UCHAR *)Ctx->VopMmioVa + Ctx->VopWinMstOffset),
        (ULONG)PhysAddr);
    /* Commit shadow window register on next VBlank (VP0 cfg_done bit + write mask). */
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)((volatile UCHAR *)Ctx->VopMmioVa + RK3562_VOP2_REG_CFG_DONE),
        0x00010001u);

    Ctx->ActiveFbPhys = PhysAddr;
    Ctx->FlipCount++;
    return TRUE;
}

VOID MagiVopSetVSyncEnable(_Inout_ PMAGI_ADAPTER_CTX Ctx, _In_ BOOLEAN Enable)
{
    if (!Ctx) {
        return;
    }
    Ctx->VSyncEnabled = Enable;
    if (Ctx->VopMmioVa && Ctx->VopMmioBytes >= 0x100u && Ctx->VopHwFlipActive) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)((volatile UCHAR *)Ctx->VopMmioVa + RK3562_VOP2_VP0_INTR_CLEAR),
            (RK3562_VOP2_VP0_FS_INTR_BIT << 16) | RK3562_VOP2_VP0_FS_INTR_BIT);
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)((volatile UCHAR *)Ctx->VopMmioVa + RK3562_VOP2_VP0_INTR_EN),
            (RK3562_VOP2_VP0_FS_INTR_BIT << 16) | (Enable ? RK3562_VOP2_VP0_FS_INTR_BIT : 0u));
    }
}

BOOLEAN MagiVopHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG st;
    ULONG mask;

    if (!Ctx || !Ctx->BoardEnv.vop_flip_allowed || !Ctx->VopMmioVa || Ctx->VopMmioBytes < 0x100u) {
        return FALSE;
    }

    st   = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->VopMmioVa + RK3562_VOP2_VP0_INTR_STATUS));
    mask = st & 0xFFFFu;
    if (mask == 0u) {
        return FALSE;
    }

    /* Acknowledge ALL asserted VP0 interrupt bits so level-triggered GSIV 167 never storms. */
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)((volatile UCHAR *)Ctx->VopMmioVa + RK3562_VOP2_VP0_INTR_CLEAR),
        (mask << 16) | mask);

    if ((mask & RK3562_VOP2_VP0_FS_INTR_BIT) != 0u) {
        Ctx->VSyncCount++;
        if (Ctx->VopHwFlipActive && Ctx->FullWddmActive && Ctx->VSyncEnabled && Ctx->Dxgk.DxgkCbNotifyInterrupt) {
            DXGKARGCB_NOTIFY_INTERRUPT_DATA note;
            RtlZeroMemory(&note, sizeof(note));
            note.InterruptType              = DXGK_INTERRUPT_CRTC_VSYNC;
            note.CrtcVsync.VidPnTargetId    = MAGI_VIDPN_TARGET_ID;
            note.CrtcVsync.PhysicalAddress.QuadPart = (LONGLONG)Ctx->ActiveFbPhys;
            Ctx->Dxgk.DxgkCbNotifyInterrupt(Ctx->Dxgk.DeviceHandle, &note);
            InterlockedExchange(&Ctx->PendingDpc, 1);
        }
    }
    return TRUE;
}
