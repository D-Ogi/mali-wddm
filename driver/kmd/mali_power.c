/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Mali-G52 Bifrost hardware power-up (RK3562 PMU pd_gpu@8, GPU soft reset,
 * L2/Tiler/Shader core PWRON/READY handshake, and coherency setup).
 *
 * All Mali register offsets come exclusively from mali_regs.generated.h.
 */

#include "magikmd.h"
#include "mali_scmi_proto.h"

/* RK3562 PMU power-domain offsets (0xFF258000, verified from rk3562_pmu_info). */
#define RK3562_PMU_PWR_GATE_SFTCON  0x0210u
#define RK3562_PMU_PWR_DWN_ST       0x0230u
#define RK3562_PD_GPU_BIT           (1u << 0)

/* Mali GPU_COMMAND opcodes (Arm Mali Bifrost Architecture). */
#define MALI_GPU_CMD_SOFT_RESET     0x01u
#define MALI_GPU_CMD_HARD_RESET     0x02u
#define MALI_GPU_CMD_CLEAN_INV_CACHES 0x08u

/* Mali GPU_IRQ bits. */
#define MALI_GPU_IRQ_FAULT          (1u << 0)
#define MALI_GPU_IRQ_POWER_CHANGED  (1u << 9)
#define MALI_GPU_IRQ_POWER_ALL      (1u << 10)
#define MALI_GPU_IRQ_RESET_DONE     (1u << 8)
#define MALI_GPU_IRQ_CLEAN_DONE     (1u << 17)

static __inline ULONG PowerReadMali32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset)
{
    if (!Ctx || !Ctx->MaliMmioVa || (Offset & 3u) != 0u || (SIZE_T)(Offset + 4u) > Ctx->MaliMmioBytes) {
        return 0u;
    }
    Ctx->MmIoReadCount++;
    return READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset));
}

static __inline VOID PowerWriteMali32(_In_ PMAGI_ADAPTER_CTX Ctx, _In_ ULONG Offset, _In_ ULONG Val)
{
    if (!Ctx || !Ctx->MaliMmioVa || (Offset & 3u) != 0u || (SIZE_T)(Offset + 4u) > Ctx->MaliMmioBytes) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->MaliMmioVa + Offset), Val);
}

static BOOLEAN MagiPowerOnRk3562PmuGpuDomain(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG i;
    ULONG st;

    if (!Ctx || !Ctx->PmuMmioVa || Ctx->PmuMmioBytes < 0x300u) {
        return TRUE; /* Non-RK3562 / QEMU board: PMU managed externally. */
    }

    st = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->PmuMmioVa + RK3562_PMU_PWR_DWN_ST));
    if ((st & RK3562_PD_GPU_BIT) == 0u) {
        return TRUE; /* Already powered on. */
    }

    /* Write-masked clear of PD_GPU power-down bit (upper 16 bits = write mask). */
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)((volatile UCHAR *)Ctx->PmuMmioVa + RK3562_PMU_PWR_GATE_SFTCON),
        (RK3562_PD_GPU_BIT << 16));

    for (i = 0u; i < 10000u; i++) {
        st = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->PmuMmioVa + RK3562_PMU_PWR_DWN_ST));
        if ((st & RK3562_PD_GPU_BIT) == 0u) {
            KeStallExecutionProcessor(50u);
            return TRUE;
        }
        KeStallExecutionProcessor(10u);
    }

    return FALSE;
}

BOOLEAN MagiPowerUpMaliCores(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG     i;
    ULONGLONG l2Mask;
    ULONGLONG tilerMask;
    ULONGLONG shaderMask;

    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->MaliProbed) {
        return FALSE;
    }

    (VOID)MagiPowerOnRk3562PmuGpuDomain(Ctx);

    /* 1. Soft-reset GPU and wait for RESET_COMPLETED IRQ raw bit. */
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_MASK, 0u);
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);
    PowerWriteMali32(Ctx, MALI_REG_GPU_COMMAND, MALI_GPU_CMD_SOFT_RESET);

    for (i = 0u; i < 20000u; i++) {
        if ((PowerReadMali32(Ctx, MALI_REG_GPU_IRQ_RAWSTAT) & MALI_GPU_IRQ_RESET_DONE) != 0u) {
            break;
        }
        KeStallExecutionProcessor(5u);
    }
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);

    /* 2. Power on L2 cache, Tiler, and Shader cores present on this silicon. */
    l2Mask     = Ctx->Caps.l2_present ? Ctx->Caps.l2_present : 1ULL;
    tilerMask  = Ctx->Caps.tiler_present ? Ctx->Caps.tiler_present : 1ULL;
    shaderMask = Ctx->Caps.shader_present ? Ctx->Caps.shader_present : 1ULL;

    PowerWriteMali32(Ctx, MALI_REG_L2_PWRON_LO, (ULONG)(l2Mask & 0xFFFFFFFFu));
    PowerWriteMali32(Ctx, MALI_REG_L2_PWRON_HI, (ULONG)(l2Mask >> 32));
    PowerWriteMali32(Ctx, MALI_REG_TILER_PWRON_LO, (ULONG)(tilerMask & 0xFFFFFFFFu));
    PowerWriteMali32(Ctx, MALI_REG_TILER_PWRON_HI, (ULONG)(tilerMask >> 32));
    PowerWriteMali32(Ctx, MALI_REG_SHADER_PWRON_LO, (ULONG)(shaderMask & 0xFFFFFFFFu));
    PowerWriteMali32(Ctx, MALI_REG_SHADER_PWRON_HI, (ULONG)(shaderMask >> 32));

    for (i = 0u; i < 20000u; i++) {
        ULONG l2Rdy = PowerReadMali32(Ctx, MALI_REG_L2_READY_LO);
        ULONG tiRdy = PowerReadMali32(Ctx, MALI_REG_TILER_READY_LO);
        ULONG shRdy = PowerReadMali32(Ctx, MALI_REG_SHADER_READY_LO);
        if ((l2Rdy & (ULONG)l2Mask) == (ULONG)l2Mask &&
            (tiRdy & (ULONG)tilerMask) == (ULONG)tilerMask &&
            (shRdy & (ULONG)shaderMask) == (ULONG)shaderMask) {
            break;
        }
        KeStallExecutionProcessor(5u);
    }

    /* 3. Enable coherency if advertised and unmask GPU fault + reset IRQs. */
    if ((Ctx->Caps.coherency_features & 1u) != 0u) {
        PowerWriteMali32(Ctx, MALI_REG_COHERENCY_ENABLE, 0u); /* ACE_LITE if coherent */
    }
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_MASK, MALI_GPU_IRQ_FAULT | MALI_GPU_IRQ_RESET_DONE);

    Ctx->GpuPowered = TRUE;

    /*
     * Optional SCMI GPU DVFS boost (strictly gated by Nagi ADR-0021 board envelope):
     * queries current clk_mali rate via ATF BL31 SCMI mailbox (0x0010F000 / smc 0x82000010)
     * and requests 800 MHz within the admitted 300..900 MHz envelope.
     */
    if (Ctx->BoardEnv.scmi_dvfs_allowed && Ctx->BoardEnv.max_gpu_khz >= 800000u) {
        PHYSICAL_ADDRESS shmPhys;
        volatile magi_scmi_shmem_t *shmVa;
        shmPhys.QuadPart = (LONGLONG)MAGI_SCMI_RK3562_SHMEM_PHYS;
        shmVa = (volatile magi_scmi_shmem_t *)MmMapIoSpaceEx(
            shmPhys, MAGI_SCMI_RK3562_SHMEM_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (shmVa) {
            if ((shmVa->channel_status & MAGI_SCMI_CH_STATUS_FREE) != 0u) {
                magi_scmi_shmem_t pkt;
                if (magi_scmi_build_clock_rate_set(
                        &pkt,
                        Ctx->BoardEnv.scmi_clk_id,
                        800000000ULL,
                        (uint64_t)Ctx->BoardEnv.min_gpu_khz * 1000ULL,
                        (uint64_t)Ctx->BoardEnv.max_gpu_khz * 1000ULL,
                        1u)) {
                    RtlCopyMemory((PVOID)shmVa, &pkt, sizeof(pkt));
                    KeMemoryBarrier();
                    {
                        register ULONGLONG x0 __asm__("x0") = (ULONGLONG)MAGI_SCMI_RK3562_SMC_ID;
                        register ULONGLONG x1 __asm__("x1") = 0ULL;
                        register ULONGLONG x2 __asm__("x2") = 0ULL;
                        register ULONGLONG x3 __asm__("x3") = 0ULL;
                        __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory");
                        if (x0 == 0ULL && (shmVa->channel_status & MAGI_SCMI_CH_STATUS_FREE) != 0u &&
                            (shmVa->channel_status & MAGI_SCMI_CH_STATUS_ERROR) == 0u &&
                            shmVa->payload[0] == 0u) {
                            Ctx->Caps.flags |= MAGI_CAP_FLAG_SCMI_DVFS;
                        }
                    }
                }
            }
            MmUnmapIoSpace((PVOID)shmVa, MAGI_SCMI_RK3562_SHMEM_SIZE);
        }
    }

    return TRUE;
}

VOID MagiCleanInvalidateMaliCaches(_Inout_ PMAGI_ADAPTER_CTX Ctx)
{
    ULONG i;
    if (!Ctx || !Ctx->MaliMmioVa || !Ctx->GpuPowered) {
        return;
    }
    PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_CLEAR, MALI_GPU_IRQ_CLEAN_DONE);
    PowerWriteMali32(Ctx, MALI_REG_GPU_COMMAND, MALI_GPU_CMD_CLEAN_INV_CACHES);
    for (i = 0u; i < 5000u; i++) {
        if ((PowerReadMali32(Ctx, MALI_REG_GPU_IRQ_RAWSTAT) & MALI_GPU_IRQ_CLEAN_DONE) != 0u) {
            PowerWriteMali32(Ctx, MALI_REG_GPU_IRQ_CLEAR, MALI_GPU_IRQ_CLEAN_DONE);
            break;
        }
        KeStallExecutionProcessor(2u);
    }
}
