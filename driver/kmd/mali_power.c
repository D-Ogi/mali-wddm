/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Mali-G52 Bifrost hardware power-up (RK3562 PMU pd_gpu@8, GPU soft reset,
 * L2/Tiler/Shader core PWRON/READY handshake, and coherency setup).
 *
 * All Mali register offsets come exclusively from mali_regs.generated.h.
 */

#include "magikmd.h"
#include "mali_scmi_proto.h"

/* RK3562 PMU power-domain & NIU bus-idle offsets (0xFF258000, verified from rk3562_pmu_info). */
#define RK3562_PMU_BUS_IDLE_REQ     0x0110u
#define RK3562_PMU_BUS_IDLE_ACK     0x0120u
#define RK3562_PMU_BUS_IDLE_ST      0x0128u
#define RK3562_PMU_PWR_GATE_SFTCON  0x0210u
#define RK3562_PMU_PWR_DWN_ST       0x0230u
#define RK3562_PD_GPU_BIT           (1u << 0)
#define RK3562_PD_GPU_IDLE_BIT      (1u << 1)

/* Mali GPU_COMMAND opcodes (Arm Mali Bifrost Architecture). */
#define MALI_GPU_CMD_SOFT_RESET     0x01u
#define MALI_GPU_CMD_HARD_RESET     0x02u

/* Mali GPU_IRQ bits. */
#define MALI_GPU_IRQ_FAULT          (1u << 0)
#define MALI_GPU_IRQ_RESET_DONE     (1u << 8)

static __inline ULONG PowerReadMali32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset)
{
    if (!Ctx || !Ctx->MaliMmioVa || (Offset & 3u) != 0u || ((SIZE_T)Offset + 4u) > Ctx->MaliMmioBytes) {
        return 0u;
    }
    InterlockedIncrement64((volatile LONG64 *)&Ctx->MmIoReadCount);
    return READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset));
}

static __inline VOID PowerWriteMali32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset, _In_ ULONG Val)
{
    if (!Ctx || !Ctx->MaliMmioVa || (Offset & 3u) != 0u || ((SIZE_T)Offset + 4u) > Ctx->MaliMmioBytes) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset), Val);
}

/* Mali coherency protocol values (Arm Mali Bifrost Architecture). */
#define MALI_COHERENCY_NONE         31u

/*
 * Bounded register poll wait: brief <= 50 us spin for fast silicon transitions,
 * then 1 ms scheduler yields at < DISPATCH_LEVEL (wall-clock bounded), or
 * step-bounded 10 us stalls at >= DISPATCH_LEVEL (safe even at HIGH_LEVEL where
 * KeQueryInterruptTime may not advance).
 */
static BOOLEAN MagiPowerPollWait(
    _In_ ULONG StepIndex,
    _In_ ULONGLONG Start100ns,
    _In_ ULONG MaxMs)
{
    ULONGLONG elapsed100ns = KeQueryInterruptTime() - Start100ns;
    ULONGLONG limit100ns   = (ULONGLONG)MaxMs * 10000ULL;

    if (elapsed100ns >= limit100ns) {
        return FALSE;
    }
    if (StepIndex < 10u) {
        KeStallExecutionProcessor(5u);
        return TRUE;
    }
    if (KeGetCurrentIrql() < DISPATCH_LEVEL) {
        LARGE_INTEGER delay;
        if (StepIndex >= (10u + MaxMs + 20u)) {
            return FALSE;
        }
        delay.QuadPart = -10000LL; /* 1 ms relative yield */
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
        return TRUE;
    }
    if (StepIndex >= (10u + (MaxMs * 100u))) {
        return FALSE;
    }
    KeStallExecutionProcessor(10u);
    return TRUE;
}

BOOLEAN MagiPowerOnRk3562PmuGpuDomain(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG     i;
    ULONG     st;
    ULONGLONG start100ns;
    BOOLEAN   powered = FALSE;

    if (!Ctx) {
        return FALSE;
    }
    if (!Ctx->BoardEnv.pmu_allowed) {
        Ctx->PmuDomainPowered = TRUE;
        return TRUE; /* Non-RK3562 / QEMU board: PMU managed externally. */
    }
    if (!Ctx->PmuMmioVa || Ctx->PmuMmioBytes < 0x300u) {
        Ctx->PmuDomainPowered = FALSE;
        return FALSE; /* Fail closed on admitted RK3562 if PMU MMIO resource is unavailable. */
    }

    st = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->PmuMmioVa + RK3562_PMU_PWR_DWN_ST));
    if ((st & RK3562_PD_GPU_BIT) == 0u) {
        powered = TRUE;
    } else {
        /* Write-masked clear of PD_GPU power-down bit (upper 16 bits = write mask). */
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)((volatile UCHAR *)Ctx->PmuMmioVa + RK3562_PMU_PWR_GATE_SFTCON),
            (RK3562_PD_GPU_BIT << 16));

        start100ns = KeQueryInterruptTime();
        for (i = 0u; ; i++) {
            st = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->PmuMmioVa + RK3562_PMU_PWR_DWN_ST));
            if ((st & RK3562_PD_GPU_BIT) == 0u) {
                KeStallExecutionProcessor(50u);
                powered = TRUE;
                break;
            }
            if (!MagiPowerPollWait(i, start100ns, 100u)) {
                break;
            }
        }
    }
    if (!powered) {
        Ctx->PmuDomainPowered = FALSE;
        return FALSE;
    }

    /* Release PD_GPU NIU bus-idle isolation if asserted (prevents AXI hang on GPU_ID read). */
    st = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->PmuMmioVa + RK3562_PMU_BUS_IDLE_ST));
    if ((st & RK3562_PD_GPU_IDLE_BIT) != 0u) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)((volatile UCHAR *)Ctx->PmuMmioVa + RK3562_PMU_BUS_IDLE_REQ),
            (RK3562_PD_GPU_IDLE_BIT << 16));

        start100ns = KeQueryInterruptTime();
        for (i = 0u; ; i++) {
            ULONG ack = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->PmuMmioVa + RK3562_PMU_BUS_IDLE_ACK));
            ULONG ist = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->PmuMmioVa + RK3562_PMU_BUS_IDLE_ST));
            if ((ack & RK3562_PD_GPU_IDLE_BIT) == 0u && (ist & RK3562_PD_GPU_IDLE_BIT) == 0u) {
                KeStallExecutionProcessor(50u);
                Ctx->PmuDomainPowered = TRUE;
                return TRUE;
            }
            if (!MagiPowerPollWait(i, start100ns, 100u)) {
                break;
            }
        }
        Ctx->PmuDomainPowered = FALSE;
        return FALSE;
    }

    Ctx->PmuDomainPowered = TRUE;
    return TRUE;
}

static BOOLEAN APIENTRY MagiSyncUnmaskGpuIrqRoutine(_In_opt_ PVOID Context)
{
    PMAGI_ADAPTER_CTX ctx = (PMAGI_ADAPTER_CTX)Context;
    if (!ctx || !ctx->MaliMmioVa || !ctx->GpuPowered || !ctx->IrqsArmed || ctx->GpuResetInProgress) {
        return FALSE;
    }
    PowerWriteMali32(ctx, MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);
    PowerWriteMali32(ctx, MALI_REG_GPU_IRQ_MASK, MALI_GPU_IRQ_FAULT | MALI_GPU_IRQ_RESET_DONE);
    return TRUE;
}

VOID MagiPowerUnmaskGpuIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered || Ctx->GpuResetInProgress) {
        return;
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        MagiSyncIrqMsg(Ctx, 0u, MagiSyncUnmaskGpuIrqRoutine, Ctx);
    }
}

BOOLEAN MagiPowerUpMaliCores(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG     i;
    ULONGLONG start100ns;
    BOOLEAN   ready;
    ULONGLONG l2Mask;
    ULONGLONG tilerMask;
    ULONGLONG shaderMask;

    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->MaliProbed) {
        return FALSE;
    }

    Ctx->GpuHwResetActive = TRUE;
    KeMemoryBarrier();
    /* Drain any concurrent AsLock holder (MagiMmuFlushAs/ProgramAs) before issuing GPU SOFT_RESET. */
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ctx->AsLock, &oldIrql);
        KeReleaseSpinLock(&Ctx->AsLock, oldIrql);
    }

    if (!MagiPowerOnRk3562PmuGpuDomain(Ctx)) {
        Ctx->GpuPowered       = FALSE;
        Ctx->GpuHwResetActive = FALSE;
        KeMemoryBarrier();
        return FALSE;
    }

    /* 1. Soft-reset GPU and wait for RESET_COMPLETED IRQ raw bit; escalate to HARD_RESET on timeout. */
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_MASK, 0u);
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);
    PowerWriteMali32(Ctx, MALI_REG_GPU_COMMAND, MALI_GPU_CMD_SOFT_RESET);

    ready      = FALSE;
    start100ns = KeQueryInterruptTime();
    for (i = 0u; ; i++) {
        if ((PowerReadMali32(Ctx, MALI_REG_GPU_IRQ_RAWSTAT) & MALI_GPU_IRQ_RESET_DONE) != 0u) {
            ready = TRUE;
            break;
        }
        if (!MagiPowerPollWait(i, start100ns, 100u)) {
            break;
        }
    }
    if (!ready) {
        PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);
        PowerWriteMali32(Ctx, MALI_REG_GPU_COMMAND, MALI_GPU_CMD_HARD_RESET);
        start100ns = KeQueryInterruptTime();
        for (i = 0u; ; i++) {
            if ((PowerReadMali32(Ctx, MALI_REG_GPU_IRQ_RAWSTAT) & MALI_GPU_IRQ_RESET_DONE) != 0u) {
                ready = TRUE;
                break;
            }
            if (!MagiPowerPollWait(i, start100ns, 100u)) {
                break;
            }
        }
        if (!ready) {
            Ctx->GpuPowered       = FALSE;
            Ctx->GpuHwResetActive = FALSE;
            KeMemoryBarrier();
            return FALSE;
        }
    }
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);

    /* 2. Configure COHERENCY_NONE (31) before powering up L2/Tiler/Shader cores on non-coherent RK3562 (_CCA=0). */
    PowerWriteMali32(Ctx, MALI_REG_COHERENCY_ENABLE, MALI_COHERENCY_NONE);

    /* 3. Power on L2 cache, Tiler, and Shader cores present on this silicon. */
    l2Mask     = Ctx->Caps.l2_present ? Ctx->Caps.l2_present : 1ULL;
    tilerMask  = Ctx->Caps.tiler_present ? Ctx->Caps.tiler_present : 1ULL;
    shaderMask = Ctx->Caps.shader_present ? Ctx->Caps.shader_present : 1ULL;

    PowerWriteMali32(Ctx, MALI_REG_L2_PWRON_LO, (ULONG)(l2Mask & 0xFFFFFFFFu));
    PowerWriteMali32(Ctx, MALI_REG_L2_PWRON_HI, (ULONG)(l2Mask >> 32));
    PowerWriteMali32(Ctx, MALI_REG_TILER_PWRON_LO, (ULONG)(tilerMask & 0xFFFFFFFFu));
    PowerWriteMali32(Ctx, MALI_REG_TILER_PWRON_HI, (ULONG)(tilerMask >> 32));
    PowerWriteMali32(Ctx, MALI_REG_SHADER_PWRON_LO, (ULONG)(shaderMask & 0xFFFFFFFFu));
    PowerWriteMali32(Ctx, MALI_REG_SHADER_PWRON_HI, (ULONG)(shaderMask >> 32));

    ready      = FALSE;
    start100ns = KeQueryInterruptTime();
    for (i = 0u; ; i++) {
        ULONGLONG l2Rdy = (ULONGLONG)PowerReadMali32(Ctx, MALI_REG_L2_READY_LO) |
                          ((ULONGLONG)PowerReadMali32(Ctx, MALI_REG_L2_READY_HI) << 32);
        ULONGLONG tiRdy = (ULONGLONG)PowerReadMali32(Ctx, MALI_REG_TILER_READY_LO) |
                          ((ULONGLONG)PowerReadMali32(Ctx, MALI_REG_TILER_READY_HI) << 32);
        ULONGLONG shRdy = (ULONGLONG)PowerReadMali32(Ctx, MALI_REG_SHADER_READY_LO) |
                          ((ULONGLONG)PowerReadMali32(Ctx, MALI_REG_SHADER_READY_HI) << 32);
        if ((l2Rdy & l2Mask) == l2Mask &&
            (tiRdy & tilerMask) == tilerMask &&
            (shRdy & shaderMask) == shaderMask) {
            ready = TRUE;
            break;
        }
        if (!MagiPowerPollWait(i, start100ns, 100u)) {
            break;
        }
    }
    if (!ready) {
        Ctx->GpuPowered       = FALSE;
        Ctx->GpuHwResetActive = FALSE;
        KeMemoryBarrier();
        return FALSE;
    }

    /* 4. Publish GpuPowered=TRUE BEFORE unmasking GPU IRQs synchronized at DIRQL with MagiSyncMaskIrqsRoutine. */
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);
    Ctx->GpuHwResetActive = FALSE;
    Ctx->GpuPowered       = TRUE;
    KeMemoryBarrier();
    MagiPowerUnmaskGpuIrq(Ctx);

#if defined(__aarch64__) || defined(_M_ARM64)
    /*
     * Optional SCMI GPU DVFS boost (strictly gated by Nagi ADR-0021 board envelope & < DISPATCH_LEVEL):
     * Cap default SCMI rate to 600 MHz (valid at 825 mV boot rail across all RK3562 bins including J-bin
     * per stock /gpu-opp-table, without requiring I2C0 RK817 mali-supply voltage boost).
     */
    if (KeGetCurrentIrql() < DISPATCH_LEVEL &&
        Ctx->BoardEnv.scmi_dvfs_allowed && Ctx->BoardEnv.max_gpu_khz >= 600000u) {
        PHYSICAL_ADDRESS shmPhys;
        volatile ULONG *shmWords;
        ExAcquireFastMutex(&Ctx->ScmiLock);
        shmPhys.QuadPart = (LONGLONG)MAGI_SCMI_RK3562_SHMEM_PHYS;
        shmWords = (volatile ULONG *)MmMapIoSpaceEx(
            shmPhys, MAGI_SCMI_RK3562_SHMEM_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (shmWords) {
            ULONG chSt = READ_REGISTER_ULONG(&shmWords[1]);
            if ((chSt & MAGI_SCMI_CH_STATUS_FREE) != 0u) {
                magi_scmi_shmem_t pkt;
                if (magi_scmi_build_clock_rate_set(
                        &pkt,
                        Ctx->BoardEnv.scmi_clk_id,
                        600000000ULL,
                        (uint64_t)Ctx->BoardEnv.min_gpu_khz * 1000ULL,
                        (uint64_t)Ctx->BoardEnv.max_gpu_khz * 1000ULL,
                        1u)) {
                    /* Write flags, length, msg_header, payload[0..3] before clearing channel_status. */
                    WRITE_REGISTER_ULONG(&shmWords[4], pkt.flags);
                    WRITE_REGISTER_ULONG(&shmWords[5], pkt.length);
                    WRITE_REGISTER_ULONG(&shmWords[6], pkt.msg_header);
                    WRITE_REGISTER_ULONG(&shmWords[7], pkt.payload[0]);
                    WRITE_REGISTER_ULONG(&shmWords[8], pkt.payload[1]);
                    WRITE_REGISTER_ULONG(&shmWords[9], pkt.payload[2]);
                    WRITE_REGISTER_ULONG(&shmWords[10], pkt.payload[3]);
                    MagiArm64DsbSy();
                    WRITE_REGISTER_ULONG(&shmWords[1], 0u); /* Clear FREE bit last */
                    MagiArm64DsbSy();
                    {
                        register ULONGLONG x0 __asm__("x0") = (ULONGLONG)MAGI_SCMI_RK3562_SMC_ID;
                        register ULONGLONG x1 __asm__("x1") = 0ULL;
                        register ULONGLONG x2 __asm__("x2") = 0ULL;
                        register ULONGLONG x3 __asm__("x3") = 0ULL;
                        __asm__ volatile(
                            "smc #0"
                            : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                            :
                            : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                              "x12", "x13", "x14", "x15", "x16", "x17", "memory");
                        MagiArm64DsbSy();
                        chSt = READ_REGISTER_ULONG(&shmWords[1]);
                        if (x0 == 0ULL &&
                            (chSt & MAGI_SCMI_CH_STATUS_FREE) != 0u &&
                            (chSt & MAGI_SCMI_CH_STATUS_ERROR) == 0u &&
                            READ_REGISTER_ULONG(&shmWords[7]) == 0u) {
                            Ctx->Caps.flags |= MAGI_CAP_FLAG_SCMI_DVFS;
                        }
                    }
                }
            }
            MmUnmapIoSpace((PVOID)shmWords, MAGI_SCMI_RK3562_SHMEM_SIZE);
        }
        ExReleaseFastMutex(&Ctx->ScmiLock);
    }
#endif

    return TRUE;
}

BOOLEAN MagiGpuHandleIrq(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG status;

    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered) {
        return FALSE;
    }

    status = PowerReadMali32(Ctx, MALI_REG_GPU_IRQ_STATUS);
    if (status == 0u) {
        return FALSE;
    }

    if ((status & MALI_GPU_IRQ_FAULT) != 0u) {
        Ctx->GpuFaultCount++;
        Ctx->LastGpuFaultStatus = PowerReadMali32(Ctx, MALI_REG_GPU_FAULTSTATUS);
    }
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_CLEAR, status);
    return TRUE;
}
