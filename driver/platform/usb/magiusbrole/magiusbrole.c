/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room Windows 11 24H2 ARM64 KMDF 1.33 + Microsoft UrsCx 1.0 USB
 * Role-Switch driver (magiusbrole.sys) for Rockchip RK3562 Synopsys DWC3
 * (ACPI\RKCP0D10, USB0) on DOOGEE U10.
 *
 * Role control path:
 *  - DWC3 Global/Device control window (0xFE50C000, 4 KB)
 *  - RK3562 I2C0 (0xFF200000, 4 KB, rockchip,rk3399-i2c v1):
 *      * RK817 PMIC (0x20): reg 0xB4 ONLY (0x44 = 5V VBUS ON, 0x40 = OFF)
 *      * HUSB320 Type-C CC (0x21): reg 0x03 (0x01 = SRC/DFP, 0x02 = SNK/UFP)
 *  - RK3562 SARADC v2 (0xFF730000, 4 KB) + PERI_CRU (0xFF130000, 4 KB):
 *      * 40 ms passive poll of Ch1 Volume-Up 5x quick-click role toggle
 */

#include <ntddk.h>
#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata"
#include <wdf.h>
#include <UrsCx.h>

#include "magiusbrole_logic.h"

#define MAGI_USBROLE_POLL_MS          40u
#define MAGI_USBROLE_CC_SETTLE_MS     30u        /* HUSB320 ErrorRecovery CC settle (~25 ms) */
#define MAGI_USBROLE_VBUS_DISCHARGE_MS 30u       /* VBUS tSafe0V discharge before SNK/Rd */
#define MAGI_I2C_TIMEOUT_100NS        150000ULL  /*  15 ms wall-clock deadline */
#define MAGI_I2C_STOP_TIMEOUT_100NS   50000ULL   /*   5 ms wall-clock deadline */
#define MAGI_SARADC_TIMEOUT_100NS     100000ULL  /*  10 ms wall-clock deadline */
#define MAGI_DWC3_HALT_TIMEOUT_100NS  5000000ULL /* 500 ms wall-clock deadline */

/* Diagnostic error bitmask stored in Device Parameters\LastHwError. */
#define MAGI_HWERR_NONE               0x00000000u
#define MAGI_HWERR_DWC3_FAULT         0x00000001u
#define MAGI_HWERR_DWC3_HALT_TIMEOUT  0x00000002u
#define MAGI_HWERR_I2C0_FAULT         0x00000004u
#define MAGI_HWERR_RK817_WRITE        0x00000008u
#define MAGI_HWERR_HUSB320_WRITE      0x00000010u

typedef struct _MAGI_USBROLE_DEV_CTX {
    WDFDEVICE             Device;
    WDFTIMER              PollTimer;
    WDFWAITLOCK           PollLock; /* Guards D0Active transitions and PollTimer arming. */
    WDFWAITLOCK           HwLock;   /* Serializes DWC3/I2C0/SARADC MMIO, WaitTimer, and role state. */
    PEX_TIMER             WaitTimer;
    volatile UCHAR *      Dwc3GlobalBase;
    volatile UCHAR *      I2c0Base;
    volatile UCHAR *      SaradcBase;
    volatile UCHAR *      PeriCruBase;
    ULONG                 I2c0ConTuning;
    BOOLEAN               I2c0Ready;
    BOOLEAN               HasReportedInitialRole;
    volatile LONG         D0Active;
    URS_ROLE              CurrentRole;
    URS_ROLE              DesiredRole;
    ULONG                 ToggleCount;
    ULONG                 LastSaradcVal;
    ULONG                 LastHwError;
    BOOLEAN               LastDiagValid;
    BOOLEAN               LastDiagRoleValid;
    ULONG                 LastDiagRole;
    ULONG                 LastDiagToggles;
    ULONG                 LastDiagHwErr;
    magi_volup_detector_t VolUpDetector;
} MAGI_USBROLE_DEV_CTX, *PMAGI_USBROLE_DEV_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_USBROLE_DEV_CTX, MagiUsbRoleGetCtx)

static URS_HARDWARE_EVENT MagiUsbRoleToHwEvent(_In_ URS_ROLE Role)
{
    return (Role == UrsRoleFunction) ? UrsHardwareEventIdFloat : UrsHardwareEventIdGround;
}

static BOOLEAN MagiUsbIsD0Active(_In_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    return (Ctx && ReadAcquire(&Ctx->D0Active) != 0) ? TRUE : FALSE;
}

static ULONGLONG MagiUsbNowMs(VOID)
{
    ULONG64 qpc = 0ULL;
    return KeQueryInterruptTimePrecise(&qpc) / 10000ULL;
}

/* Caller MUST hold Ctx->HwLock (serialized access to single shared EX_TIMER_NOTIFICATION). */
static VOID MagiUsbWaitShortUsLocked(_In_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ ULONG Micros)
{
    LONGLONG due;
    if (!Ctx || !Ctx->WaitTimer || Micros == 0u) {
        return;
    }
    due = -((LONGLONG)Micros * 10LL);
    (VOID)ExSetTimer(Ctx->WaitTimer, due, 0LL, NULL);
    (VOID)KeWaitForSingleObject(Ctx->WaitTimer, Executive, KernelMode, FALSE, NULL);
}

static VOID MagiUsbSleepMs(_In_ ULONG Millis)
{
    LARGE_INTEGER delay;
    if (Millis == 0u) {
        return;
    }
    delay.QuadPart = -((LONGLONG)Millis * 10000LL);
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

/* -------------------------------------------------------------------------
 * RK3562 I2C0 (rockchip,rk3399-i2c v1 @ 0xFF200000) Master Helpers
 * Caller MUST hold Ctx->HwLock at PASSIVE_LEVEL.
 * ------------------------------------------------------------------------- */

typedef enum _RK_I2C_WAIT_STATUS {
    RK_I2C_WAIT_OK = 0,
    RK_I2C_WAIT_NAK,
    RK_I2C_WAIT_TIMEOUT,
    RK_I2C_WAIT_FAULT
} RK_I2C_WAIT_STATUS;

static BOOLEAN RkI2c0EnsureInitLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    ULONG rawCon;
    ULONG rawClkdiv;

    if (!Ctx->I2c0Base) {
        return FALSE;
    }
    if (Ctx->I2c0Ready) {
        return TRUE;
    }

    rawCon = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CON));
    if (rawCon == 0xFFFFFFFFu) {
        return FALSE;
    }
    /* Preserve rk3399-i2c v1 tuning fields SDA_CFG[10:8], STA_CFG[13:12], STO_CFG[15:14]. */
    Ctx->I2c0ConTuning = rawCon & RK_I2C_CON_TUNING_MASK;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CON), Ctx->I2c0ConTuning);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IEN), 0u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), RK_I2C_IPD_ALL);

    /* Preserve U-Boot's verified I2C0 CLKDIV unless uninitialized (0). */
    rawClkdiv = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CLKDIV));
    if (rawClkdiv == 0xFFFFFFFFu) {
        return FALSE;
    }
    if (rawClkdiv == 0u) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CLKDIV), RK_I2C0_CLKDIV_FALLBACK);
    }

    Ctx->I2c0Ready = TRUE;
    return TRUE;
}

static RK_I2C_WAIT_STATUS RkI2c0WaitIpdLocked(_In_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ ULONG Mask)
{
    ULONG     i;
    BOOLEAN   checkNak = (Mask != (1u << 5)) ? TRUE : FALSE;
    ULONG64   qpc = 0ULL;
    ULONGLONG start100ns;
    ULONGLONG limit100ns = (Mask == (1u << 5)) ? MAGI_I2C_STOP_TIMEOUT_100NS : MAGI_I2C_TIMEOUT_100NS;

    /* Check immediately (0 us), then up to 3 * 10 us = 30 us (<= 50 us WDK stall limit). */
    for (i = 0u; i <= 3u; i++) {
        ULONG ipd = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD));
        if (ipd == 0xFFFFFFFFu) {
            return RK_I2C_WAIT_FAULT;
        }
        if (checkNak && (ipd & (1u << 6)) != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), RK_I2C_IPD_ALL);
            return RK_I2C_WAIT_NAK;
        }
        if ((ipd & Mask) == Mask) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), Mask);
            return RK_I2C_WAIT_OK;
        }
        if (i < 3u) {
            KeStallExecutionProcessor(10u);
        }
    }

    /* High-resolution timer poll bounded by exact counter-interpolated 100 ns deadline. */
    start100ns = KeQueryInterruptTimePrecise(&qpc);
    while ((KeQueryInterruptTimePrecise(&qpc) - start100ns) < limit100ns) {
        ULONG ipd;
        MagiUsbWaitShortUsLocked(Ctx, 200u);
        ipd = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD));
        if (ipd == 0xFFFFFFFFu) {
            return RK_I2C_WAIT_FAULT;
        }
        if (checkNak && (ipd & (1u << 6)) != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), RK_I2C_IPD_ALL);
            return RK_I2C_WAIT_NAK;
        }
        if ((ipd & Mask) == Mask) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), Mask);
            return RK_I2C_WAIT_OK;
        }
    }

    /* Final post-deadline check so preemption cannot cause a false timeout. */
    {
        ULONG ipd = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD));
        if (ipd == 0xFFFFFFFFu) {
            return RK_I2C_WAIT_FAULT;
        }
        if (checkNak && (ipd & (1u << 6)) != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), RK_I2C_IPD_ALL);
            return RK_I2C_WAIT_NAK;
        }
        if ((ipd & Mask) == Mask) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), Mask);
            return RK_I2C_WAIT_OK;
        }
    }
    return RK_I2C_WAIT_TIMEOUT;
}

static BOOLEAN RkI2c0IssueStopLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    RK_I2C_WAIT_STATUS st;
    ULONG              ipdPre = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD));

    if (ipdPre == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
        return FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), RK_I2C_IPD_ALL);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CON), Ctx->I2c0ConTuning | 0x00000011u);
    st = RkI2c0WaitIpdLocked(Ctx, 1u << 5);
    if (st == RK_I2C_WAIT_FAULT) {
        Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CON), Ctx->I2c0ConTuning);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), RK_I2C_IPD_ALL);
    return (st == RK_I2C_WAIT_OK) ? TRUE : FALSE;
}

static BOOLEAN RkI2c0WriteReg8Locked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ UCHAR Addr7,
    _In_ UCHAR Reg,
    _In_ UCHAR Value)
{
    ULONG              txWord;
    RK_I2C_WAIT_STATUS st;

    if (!RkI2c0EnsureInitLocked(Ctx)) {
        Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
        return FALSE;
    }

    txWord = ((ULONG)(UCHAR)(Addr7 << 1)) |
             ((ULONG)Reg << 8) |
             ((ULONG)Value << 16);

    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), RK_I2C_IPD_ALL);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CON), Ctx->I2c0ConTuning | 0x00000049u);
    st = RkI2c0WaitIpdLocked(Ctx, 1u << 4);
    if (st != RK_I2C_WAIT_OK) {
        if (st == RK_I2C_WAIT_FAULT) {
            Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
        }
        (VOID)RkI2c0IssueStopLocked(Ctx);
        return FALSE;
    }

    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_TXDATA_BASE), txWord);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CON), Ctx->I2c0ConTuning | 0x00000041u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_MTXCNT), 3u);
    st = RkI2c0WaitIpdLocked(Ctx, 1u << 2);
    if (st != RK_I2C_WAIT_OK) {
        if (st == RK_I2C_WAIT_FAULT) {
            Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
        }
        (VOID)RkI2c0IssueStopLocked(Ctx);
        return FALSE;
    }

    return RkI2c0IssueStopLocked(Ctx);
}

/* HARD SAFETY RULE: The ONLY RK817 register ever written is POWER_EN_REG(3) (0xB4),
 * using atomic write-masked bit 2 (OTG_SWITCH): 0x44 (ON) or 0x40 (OFF). */
static BOOLEAN Rk817SetOtgVbusLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ BOOLEAN Enable)
{
    const UCHAR val = Enable ? (UCHAR)MAGI_RK817_OTG_SWITCH_ON : (UCHAR)MAGI_RK817_OTG_SWITCH_OFF;
    ULONG       attempt;

    for (attempt = 0u; attempt < 2u; attempt++) {
        if (RkI2c0WriteReg8Locked(Ctx, MAGI_RK817_I2C_ADDR, MAGI_RK817_REG_POWER_EN3, val)) {
            return TRUE;
        }
        MagiUsbSleepMs(1u);
    }
    Ctx->LastHwError |= MAGI_HWERR_RK817_WRITE;
    return FALSE;
}

static BOOLEAN Husb320SetPortRoleLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ BOOLEAN HostMode)
{
    const UCHAR val = HostMode ? (UCHAR)MAGI_HUSB320_PORTROLE_SRC : (UCHAR)MAGI_HUSB320_PORTROLE_SNK;
    ULONG       attempt;

    for (attempt = 0u; attempt < 2u; attempt++) {
        if (RkI2c0WriteReg8Locked(Ctx, MAGI_HUSB320_I2C_ADDR, MAGI_HUSB320_REG_PORTROLE, val)) {
            return TRUE;
        }
        MagiUsbSleepMs(1u);
    }
    Ctx->LastHwError |= MAGI_HWERR_HUSB320_WRITE;
    return FALSE;
}

/* -------------------------------------------------------------------------
 * Synopsys DWC3 Global/Device Control Helpers (0xFE50C000, 4 KB)
 * Caller MUST hold Ctx->HwLock at PASSIVE_LEVEL.
 * ------------------------------------------------------------------------- */

static BOOLEAN Dwc3HaltDeviceModeIfActiveLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    ULONG     gctl;
    ULONG     gsts;
    ULONG     prtCap;
    ULONG     curMod;
    ULONG     phyCfg;
    ULONG     evtSiz;
    ULONG     evtRaw;
    ULONG     dctl;
    BOOLEAN   halted = FALSE;
    ULONG64   qpc = 0ULL;
    ULONGLONG start100ns;

    if (!Ctx->Dwc3GlobalBase) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }

    gctl = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL));
    if (gctl == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }

    gsts = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GSTS));
    if (gsts == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    prtCap = (gctl & MAGI_DWC3_GCTL_PRTCAP_MASK) >> MAGI_DWC3_GCTL_PRTCAP_SHIFT;
    curMod = gsts & MAGI_DWC3_GSTS_CURMOD_MASK;

    if (prtCap != MAGI_DWC3_GCTL_PRTCAP_DEVICE &&
        !(prtCap == MAGI_DWC3_GCTL_PRTCAP_OTG && curMod == MAGI_DWC3_GSTS_CURMOD_DEVICE)) {
        return TRUE;
    }

    /* Un-suspend UTMI PHY (snps,dis_u2_susphy_quirk) before halting device controller. */
    phyCfg = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0));
    if (phyCfg == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0),
        phyCfg & ~MAGI_DWC3_GUSB2PHYCFG_SUSPHY);
    MagiUsbWaitShortUsLocked(Ctx, 100u);

    /* Mask device events and event buffer 0 interrupt, then drain pending event count. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_DEVTEN), 0u);
    evtSiz = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTSIZ0));
    if (evtSiz == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTSIZ0),
        evtSiz | MAGI_DWC3_GEVNTSIZ_INTMASK);

    evtRaw = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTCOUNT0));
    if (evtRaw == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    evtRaw &= MAGI_DWC3_GEVNTCOUNT_MASK;
    if (evtRaw != 0u) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTCOUNT0), evtRaw);
    }

    /* Stop device controller cleanly without forcing DCTL.CSFTRST. */
    dctl = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_DCTL));
    if (dctl == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    dctl &= ~(MAGI_DWC3_DCTL_RUN_STOP | MAGI_DWC3_DCTL_KEEP_CONNECT | MAGI_DWC3_DCTL_ULSTCHNG_MASK);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_DCTL), dctl);

    start100ns = KeQueryInterruptTimePrecise(&qpc);
    for (;;) {
        ULONG dsts;
        evtRaw = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTCOUNT0));
        if (evtRaw == 0xFFFFFFFFu) {
            Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
            return FALSE;
        }
        evtRaw &= MAGI_DWC3_GEVNTCOUNT_MASK;
        if (evtRaw != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTCOUNT0), evtRaw);
        }
        dsts = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_DSTS));
        if (dsts == 0xFFFFFFFFu) {
            Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
            return FALSE;
        }
        if ((dsts & MAGI_DWC3_DSTS_DEVCTRLHLT) != 0u) {
            halted = TRUE;
            break;
        }
        if ((KeQueryInterruptTimePrecise(&qpc) - start100ns) >= MAGI_DWC3_HALT_TIMEOUT_100NS) {
            break;
        }
        MagiUsbSleepMs(1u);
    }

    if (halted) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTSIZ0),
            MAGI_DWC3_GEVNTSIZ_INTMASK);
        evtRaw = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTCOUNT0));
        if (evtRaw == 0xFFFFFFFFu) {
            Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
            return FALSE;
        }
        evtRaw &= MAGI_DWC3_GEVNTCOUNT_MASK;
        if (evtRaw != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTCOUNT0), evtRaw);
        }
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTADRLO0), 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GEVNTADRHI0), 0u);
    } else {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_HALT_TIMEOUT;
    }

    return halted;
}

static BOOLEAN Dwc3ConfigureHostLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    ULONG gctl;
    ULONG phyCfg;

    if (!Dwc3HaltDeviceModeIfActiveLocked(Ctx)) {
        return FALSE;
    }

    gctl = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL));
    if (gctl == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    gctl = (gctl & ~MAGI_DWC3_GCTL_PRTCAP_MASK) |
           (MAGI_DWC3_GCTL_PRTCAP_HOST << MAGI_DWC3_GCTL_PRTCAP_SHIFT);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL), gctl);

    phyCfg = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0));
    if (phyCfg == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0),
        phyCfg & ~MAGI_DWC3_GUSB2PHYCFG_SUSPHY);
    MagiUsbWaitShortUsLocked(Ctx, 100u);
    return TRUE;
}

static BOOLEAN Dwc3ConfigureDeviceLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    ULONG gctl;
    ULONG phyCfg;
    ULONG dcfg;

    if (!Ctx->Dwc3GlobalBase) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }

    if (!Dwc3HaltDeviceModeIfActiveLocked(Ctx)) {
        return FALSE;
    }

    gctl = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL));
    if (gctl == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    gctl = (gctl & ~MAGI_DWC3_GCTL_PRTCAP_MASK) |
           (MAGI_DWC3_GCTL_PRTCAP_DEVICE << MAGI_DWC3_GCTL_PRTCAP_SHIFT);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL), gctl);

    phyCfg = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0));
    if (phyCfg == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0),
        phyCfg & ~MAGI_DWC3_GUSB2PHYCFG_SUSPHY);
    MagiUsbWaitShortUsLocked(Ctx, 100u);

    /* Program High-Speed 2.0 (maximum-speed = "high-speed" on DOOGEE U10). */
    dcfg = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_DCFG));
    if (dcfg == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    dcfg = (dcfg & ~MAGI_DWC3_DCFG_DEVSPD_MASK) | MAGI_DWC3_DCFG_DEVSPD_HS;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_DCFG), dcfg);
    return TRUE;
}

/* -------------------------------------------------------------------------
 * RK3562 SARADC v2 Ch1 Reader (0xFF730000 + PERI_CRU 0xFF130000)
 * Caller MUST hold Ctx->HwLock at PASSIVE_LEVEL.
 * ------------------------------------------------------------------------- */

static ULONG Rk3562ReadSaradcCh1Locked(_In_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    ULONG     intSt;
    ULONG     val;
    BOOLEAN   done = FALSE;
    ULONG64   qpc = 0ULL;
    ULONGLONG start100ns;

    if (!Ctx->SaradcBase || !Ctx->PeriCruBase) {
        return MAGI_ADC_INVALID;
    }

    /* Configure 1 MHz clk_saradc + pulse APB soft-reset (silicon-verified on U10). */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->PeriCruBase + RK3562_PERI_CRU_CLK_SARADC), RK3562_PERI_CRU_CLK_1MHZ);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->PeriCruBase + RK3562_PERI_CRU_SRST_SARADC), RK3562_PERI_CRU_SRST_ASSERT);
    KeStallExecutionProcessor(10u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->PeriCruBase + RK3562_PERI_CRU_SRST_SARADC), RK3562_PERI_CRU_SRST_RELEASE);
    KeStallExecutionProcessor(10u);

    /* Program SARADC v2 timing, unmask END_INT, trigger single-shot Ch1 conversion. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_T_PD_SOC), 0x20u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_T_DAS_SOC), 0x0Cu);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_EN), RK3562_SARADC_INT_UNMASK);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_CONV_CON), RK3562_SARADC_START_CH1);

    /* Wait 100 us using high-res EX_TIMER (zero >50 us KeStallExecutionProcessor). */
    MagiUsbWaitShortUsLocked(Ctx, 100u);

    start100ns = KeQueryInterruptTimePrecise(&qpc);
    for (;;) {
        intSt = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_ST));
        if (intSt == 0xFFFFFFFFu) {
            return MAGI_ADC_INVALID;
        }
        if ((intSt & 0x1u) != 0u) {
            done = TRUE;
            break;
        }
        if ((KeQueryInterruptTimePrecise(&qpc) - start100ns) >= MAGI_SARADC_TIMEOUT_100NS) {
            break;
        }
        MagiUsbWaitShortUsLocked(Ctx, 200u);
    }

    if (!done) {
        intSt = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_ST));
        if (intSt == 0xFFFFFFFFu) {
            return MAGI_ADC_INVALID;
        }
        if ((intSt & 0x1u) != 0u) {
            done = TRUE;
        }
    }

    if (!done) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_CONV_CON), RK3562_SARADC_STOP_CH1);
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_EN), RK3562_SARADC_INT_MASK);
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_ST), 0x1u);
        return MAGI_ADC_INVALID;
    }

    val = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_DATA1));
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_EN), RK3562_SARADC_INT_MASK);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_ST), 0x1u);
    if (val == 0xFFFFFFFFu) {
        return MAGI_ADC_INVALID;
    }
    return val & 0x03FFu;
}

/* -------------------------------------------------------------------------
 * Diagnostics (PLUGPLAY_REGKEY_DEVICE / Device Parameters)
 * ------------------------------------------------------------------------- */

static VOID MagiUsbRecordDiagLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ BOOLEAN WriteRole)
{
    WDFKEY  hKey = NULL;
    ULONG   roleVal;
    BOOLEAN needRole;
    BOOLEAN needMeta;
    DECLARE_CONST_UNICODE_STRING(uRole, L"CurrentRole");
    DECLARE_CONST_UNICODE_STRING(uToggles, L"LastToggleCount");
    DECLARE_CONST_UNICODE_STRING(uHwErr, L"LastHwError");

    if (!Ctx || !Ctx->Device) {
        return;
    }
    roleVal  = (ULONG)Ctx->CurrentRole;
    needRole = (WriteRole && (!Ctx->LastDiagRoleValid || Ctx->LastDiagRole != roleVal)) ? TRUE : FALSE;
    needMeta = (!Ctx->LastDiagValid ||
                Ctx->LastDiagToggles != Ctx->ToggleCount ||
                Ctx->LastDiagHwErr != Ctx->LastHwError) ? TRUE : FALSE;
    if (!needRole && !needMeta) {
        return;
    }

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Ctx->Device,
            PLUGPLAY_REGKEY_DEVICE,
            KEY_SET_VALUE,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey))) {
        NTSTATUS stRole = STATUS_SUCCESS;
        NTSTATUS stTog  = STATUS_SUCCESS;
        NTSTATUS stErr  = STATUS_SUCCESS;
        if (needRole) {
            stRole = WdfRegistryAssignULong(hKey, &uRole, roleVal);
        }
        if (needMeta) {
            stTog = WdfRegistryAssignULong(hKey, &uToggles, Ctx->ToggleCount);
            stErr = WdfRegistryAssignULong(hKey, &uHwErr, Ctx->LastHwError);
        }
        WdfRegistryClose(hKey);
        if (needRole && NT_SUCCESS(stRole)) {
            Ctx->LastDiagRoleValid = TRUE;
            Ctx->LastDiagRole      = roleVal;
        }
        if (needMeta && NT_SUCCESS(stTog) && NT_SUCCESS(stErr)) {
            Ctx->LastDiagValid   = TRUE;
            Ctx->LastDiagToggles = Ctx->ToggleCount;
            Ctx->LastDiagHwErr   = Ctx->LastHwError;
        }
    }
}

/* -------------------------------------------------------------------------
 * Electrically-Safe Hardware Role Sequencing (Caller MUST hold Ctx->HwLock)
 * ------------------------------------------------------------------------- */

static NTSTATUS MagiUsbQuiesceHardwareLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    BOOLEAN dwc3Ok = Dwc3HaltDeviceModeIfActiveLocked(Ctx);

    if (!Rk817SetOtgVbusLocked(Ctx, FALSE)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    MagiUsbSleepMs(MAGI_USBROLE_VBUS_DISCHARGE_MS);
    if (!Husb320SetPortRoleLocked(Ctx, FALSE)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    return dwc3Ok ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static NTSTATUS MagiUsbApplyRoleHardwareLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ URS_ROLE Role)
{
    switch (Role) {
    case UrsRoleHost:
        /* 1. Ensure 5V VBUS is OFF and discharged before HUSB320 PORTROLE write enters ErrorRecovery. */
        if (!Rk817SetOtgVbusLocked(Ctx, FALSE)) {
            return STATUS_IO_DEVICE_ERROR;
        }
        MagiUsbSleepMs(MAGI_USBROLE_VBUS_DISCHARGE_MS);
        /* 2. Halt Device mode cleanly if active; set PRTCAPDIR=1 + SUSPHY=0. */
        if (!Dwc3ConfigureHostLocked(Ctx)) {
            return STATUS_DEVICE_NOT_READY;
        }
        /* 3. Switch Type-C CC controller to Source/DFP (Rp). Never drive VBUS if this fails. */
        if (!Husb320SetPortRoleLocked(Ctx, TRUE)) {
            return STATUS_IO_DEVICE_ERROR;
        }
        /* 4. Wait 30 ms for HUSB320 ErrorRecovery CC settle (~25 ms) before energizing VBUS. */
        MagiUsbSleepMs(MAGI_USBROLE_CC_SETTLE_MS);
        /* 5. Enable RK817 OTG_SWITCH (reg 0xB4 = 0x44) -> 5V VBUS ON.
         * On failure, only assert Sink (Rd) if VBUS is confirmed OFF and discharged (tSafe0V). */
        if (!Rk817SetOtgVbusLocked(Ctx, TRUE)) {
            if (Rk817SetOtgVbusLocked(Ctx, FALSE)) {
                MagiUsbSleepMs(MAGI_USBROLE_VBUS_DISCHARGE_MS);
                (VOID)Husb320SetPortRoleLocked(Ctx, FALSE);
            }
            return STATUS_IO_DEVICE_ERROR;
        }
        return STATUS_SUCCESS;

    case UrsRoleFunction:
        /* 1. Disable 5V VBUS first (reg 0xB4 = 0x40); abort if boost might still be ON. */
        if (!Rk817SetOtgVbusLocked(Ctx, FALSE)) {
            return STATUS_IO_DEVICE_ERROR;
        }
        /* 2. Wait 30 ms for VBUS discharge (tSafe0V) before asserting HUSB320 SNK (Rd). */
        MagiUsbSleepMs(MAGI_USBROLE_VBUS_DISCHARGE_MS);
        /* 3. Switch Type-C CC controller to Sink/UFP (Rd). */
        if (!Husb320SetPortRoleLocked(Ctx, FALSE)) {
            return STATUS_IO_DEVICE_ERROR;
        }
        /* 4. Set PRTCAPDIR=2, SUSPHY=0, DCFG.DEVSPD=0 (High-Speed 2.0). */
        if (!Dwc3ConfigureDeviceLocked(Ctx)) {
            return STATUS_DEVICE_NOT_READY;
        }
        return STATUS_SUCCESS;

    case UrsRoleNone:
        return MagiUsbQuiesceHardwareLocked(Ctx);

    default:
        return STATUS_INVALID_PARAMETER;
    }
}

/* -------------------------------------------------------------------------
 * UrsCx Callbacks
 * ------------------------------------------------------------------------- */

static NTSTATUS MagiUsbFilterResources(
    _In_ WDFDEVICE Device,
    _In_ WDFIORESREQLIST IoResourceRequirementsList,
    _In_ URSIORESLIST HostRoleResources,
    _In_ URSIORESLIST FunctionRoleResources)
{
    ULONG    listCount;
    ULONG    listIdx;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(Device);

    listCount = WdfIoResourceRequirementsListGetCount(IoResourceRequirementsList);
    for (listIdx = 0u; listIdx < listCount; listIdx++) {
        WDFIORESLIST resList = WdfIoResourceRequirementsListGetIoResList(IoResourceRequirementsList, listIdx);
        ULONG        resCount;
        ULONG        resIdx;

        if (!resList) {
            continue;
        }

        resCount = WdfIoResourceListGetCount(resList);
        resIdx   = 0u;
        while (resIdx < resCount) {
            PIO_RESOURCE_DESCRIPTOR desc = WdfIoResourceListGetDescriptor(resList, resIdx);
            if (desc && (desc->Type == CmResourceTypeMemory ||
                         desc->Type == CmResourceTypeMemoryLarge ||
                         desc->Type == CmResourceTypeInterrupt)) {
                /* Forward the DWC3 BAR and GSIV 181 exclusively to Host (USBXHCI) and
                 * Function (UfxSynopsys) child stacks; UrsCx activates only one child at a time. */
                if (listIdx == 0u) {
                    status = UrsIoResourceListAppendDescriptor(HostRoleResources, desc);
                    if (!NT_SUCCESS(status)) {
                        return status;
                    }
                    status = UrsIoResourceListAppendDescriptor(FunctionRoleResources, desc);
                    if (!NT_SUCCESS(status)) {
                        return status;
                    }
                }

                /* Remove from parent FDO requirements list to avoid PnP Code 12 conflict with child PDO. */
                WdfIoResourceListRemove(resList, resIdx);
                resCount--;
            } else {
                resIdx++;
            }
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS MagiUsbSetRole(_In_ WDFDEVICE Device, _In_ URS_ROLE Role)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(Device);
    NTSTATUS              status;

    if (!ctx || !ctx->HwLock) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Role != UrsRoleHost && Role != UrsRoleFunction && Role != UrsRoleNone) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(ctx->HwLock, NULL);
    ctx->LastHwError = MAGI_HWERR_NONE;

    status = MagiUsbApplyRoleHardwareLocked(ctx, Role);
    if (NT_SUCCESS(status)) {
        ctx->CurrentRole = Role;
        if (Role == UrsRoleHost || Role == UrsRoleFunction) {
            ctx->DesiredRole = Role;
        }
        MagiUsbRecordDiagLocked(ctx, TRUE);
    } else {
        /* Clear stale CurrentRole so the next 5x Vol Up toggles away from DesiredRole (last reported to UrsCx). */
        ctx->CurrentRole = UrsRoleNone;
        MagiUsbRecordDiagLocked(ctx, TRUE);
    }

    WdfWaitLockRelease(ctx->HwLock);
    return status;
}

/* -------------------------------------------------------------------------
 * Passive 40 ms Volume-Up 5x Click Polling Timer
 * ------------------------------------------------------------------------- */

static VOID MagiUsbPollTimerCallback(_In_ WDFTIMER Timer)
{
    WDFDEVICE             dev = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(dev);
    BOOLEAN               triggered = FALSE;
    URS_HARDWARE_EVENT    newEvent = UrsHardwareEventNone;

    if (!ctx || !ctx->HwLock || !MagiUsbIsD0Active(ctx)) {
        return;
    }

    WdfWaitLockAcquire(ctx->HwLock, NULL);
    if (MagiUsbIsD0Active(ctx)) {
        ULONG     adc   = Rk3562ReadSaradcCh1Locked(ctx);
        ULONGLONG nowMs = MagiUsbNowMs();
        ctx->LastSaradcVal = adc;
        if (magi_volup_detector_update(&ctx->VolUpDetector, (uint32_t)adc, (uint64_t)nowMs)) {
            URS_ROLE baseRole = (ctx->CurrentRole == UrsRoleHost || ctx->CurrentRole == UrsRoleFunction)
                                    ? ctx->CurrentRole
                                    : ctx->DesiredRole;
            magi_usb_role_t cur;
            magi_usb_role_t next;
            if (baseRole == UrsRoleHost) {
                cur = MAGI_USB_ROLE_HOST;
            } else if (baseRole == UrsRoleFunction) {
                cur = MAGI_USB_ROLE_FUNCTION;
            } else {
                cur = MAGI_USB_ROLE_NONE;
            }
            next             = magi_usb_role_toggle(cur);
            ctx->DesiredRole = (next == MAGI_USB_ROLE_HOST) ? UrsRoleHost : UrsRoleFunction;
            ctx->ToggleCount++;
            newEvent  = MagiUsbRoleToHwEvent(ctx->DesiredRole);
            triggered = TRUE;
            MagiUsbRecordDiagLocked(ctx, FALSE);
        }
    }
    WdfWaitLockRelease(ctx->HwLock);

    /* Never hold HwLock across UrsReportHardwareEvent. */
    if (triggered && MagiUsbIsD0Active(ctx)) {
        UrsReportHardwareEvent(ctx->Device, newEvent);
    }

    if (ctx->PollLock) {
        WdfWaitLockAcquire(ctx->PollLock, NULL);
        if (MagiUsbIsD0Active(ctx) && ctx->PollTimer) {
            (VOID)WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(MAGI_USBROLE_POLL_MS));
        }
        WdfWaitLockRelease(ctx->PollLock);
    }
}

/* -------------------------------------------------------------------------
 * KMDF PnP / Power Callbacks
 * ------------------------------------------------------------------------- */

static VOID MagiUsbCleanupMmio(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    if (Ctx->Dwc3GlobalBase) {
        MmUnmapIoSpace((PVOID)Ctx->Dwc3GlobalBase, MAGI_DWC3_GLOBAL_LEN);
        Ctx->Dwc3GlobalBase = NULL;
    }
    if (Ctx->I2c0Base) {
        MmUnmapIoSpace((PVOID)Ctx->I2c0Base, MAGI_I2C0_LEN);
        Ctx->I2c0Base = NULL;
    }
    if (Ctx->SaradcBase) {
        MmUnmapIoSpace((PVOID)Ctx->SaradcBase, MAGI_SARADC_LEN);
        Ctx->SaradcBase = NULL;
    }
    if (Ctx->PeriCruBase) {
        MmUnmapIoSpace((PVOID)Ctx->PeriCruBase, MAGI_PERI_CRU_LEN);
        Ctx->PeriCruBase = NULL;
    }
    Ctx->I2c0Ready = FALSE;
}

static VOID MagiUsbStopPollTimer(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    if (Ctx->PollLock) {
        WdfWaitLockAcquire(Ctx->PollLock, NULL);
        InterlockedExchange(&Ctx->D0Active, 0);
        if (Ctx->PollTimer) {
            (VOID)WdfTimerStop(Ctx->PollTimer, FALSE);
        }
        WdfWaitLockRelease(Ctx->PollLock);
    } else {
        InterlockedExchange(&Ctx->D0Active, 0);
    }

    if (Ctx->PollTimer) {
        (VOID)WdfTimerStop(Ctx->PollTimer, TRUE);
    }
}

static NTSTATUS MagiUsbPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(Device);
    PHYSICAL_ADDRESS      phys;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    phys.QuadPart = (LONGLONG)MAGI_DWC3_GLOBAL_PHYS;
    ctx->Dwc3GlobalBase = (volatile UCHAR *)MmMapIoSpaceEx(
        phys, MAGI_DWC3_GLOBAL_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!ctx->Dwc3GlobalBase) {
        MagiUsbCleanupMmio(ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    phys.QuadPart = (LONGLONG)MAGI_I2C0_PHYS;
    ctx->I2c0Base = (volatile UCHAR *)MmMapIoSpaceEx(
        phys, MAGI_I2C0_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!ctx->I2c0Base) {
        MagiUsbCleanupMmio(ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    phys.QuadPart = (LONGLONG)MAGI_SARADC_PHYS;
    ctx->SaradcBase = (volatile UCHAR *)MmMapIoSpaceEx(
        phys, MAGI_SARADC_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!ctx->SaradcBase) {
        MagiUsbCleanupMmio(ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    phys.QuadPart = (LONGLONG)MAGI_PERI_CRU_PHYS;
    ctx->PeriCruBase = (volatile UCHAR *)MmMapIoSpaceEx(
        phys, MAGI_PERI_CRU_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!ctx->PeriCruBase) {
        MagiUsbCleanupMmio(ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfWaitLockAcquire(ctx->HwLock, NULL);
    ctx->I2c0Ready              = FALSE;
    ctx->HasReportedInitialRole = FALSE;
    (VOID)RkI2c0EnsureInitLocked(ctx);
    magi_volup_detector_init(&ctx->VolUpDetector);
    WdfWaitLockRelease(ctx->HwLock);

    /* Per URS DDI contract, UrsSetHardwareEventSupport is called in PrepareHardware. */
    UrsSetHardwareEventSupport(Device, TRUE);
    return STATUS_SUCCESS;
}

static NTSTATUS MagiUsbReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (ctx) {
        MagiUsbStopPollTimer(ctx);
        if (ctx->HwLock) {
            WdfWaitLockAcquire(ctx->HwLock, NULL);
            if (ctx->Dwc3GlobalBase || ctx->I2c0Base) {
                (VOID)MagiUsbQuiesceHardwareLocked(ctx);
            }
            MagiUsbCleanupMmio(ctx);
            WdfWaitLockRelease(ctx->HwLock);
        } else {
            MagiUsbCleanupMmio(ctx);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiUsbD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(Device);
    NTSTATUS              hwStatus = STATUS_SUCCESS;
    BOOLEAN               needReport = FALSE;
    URS_HARDWARE_EVENT    reportEvent = UrsHardwareEventNone;

    if (!ctx || !ctx->HwLock || !ctx->PollLock) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    WdfWaitLockAcquire(ctx->HwLock, NULL);
    ctx->I2c0Ready = FALSE;
    magi_volup_detector_init(&ctx->VolUpDetector);

    if (PreviousState == WdfPowerDeviceD3Final || !ctx->HasReportedInitialRole) {
        /* Cold start / initial D0 entry: default to Host and let UrsCx drive EvtUrsSetRole. */
        (VOID)RkI2c0EnsureInitLocked(ctx);
        ctx->DesiredRole            = UrsRoleHost;
        ctx->CurrentRole            = UrsRoleNone;
        ctx->HasReportedInitialRole = TRUE;
        reportEvent                 = UrsHardwareEventIdGround;
        needReport                  = TRUE;
    } else {
        /* D1/D2/D3 resume: preserve DesiredRole and re-apply hardware state directly because
         * UrsCx preserves its role across Dx and will not re-invoke EvtUrsSetRole. */
        BOOLEAN  wasUnassigned = (ctx->CurrentRole == UrsRoleNone) ? TRUE : FALSE;
        URS_ROLE targetRole;

        if (ctx->CurrentRole == UrsRoleHost || ctx->CurrentRole == UrsRoleFunction) {
            targetRole = ctx->CurrentRole;
        } else {
            targetRole = (ctx->DesiredRole == UrsRoleFunction) ? UrsRoleFunction : UrsRoleHost;
        }

        ctx->LastHwError = MAGI_HWERR_NONE;
        hwStatus         = MagiUsbApplyRoleHardwareLocked(ctx, targetRole);
        if (NT_SUCCESS(hwStatus)) {
            ctx->CurrentRole = targetRole;
            if (wasUnassigned) {
                ctx->DesiredRole = targetRole;
                reportEvent      = MagiUsbRoleToHwEvent(targetRole);
                needReport       = TRUE;
            } else if ((ctx->DesiredRole == UrsRoleHost || ctx->DesiredRole == UrsRoleFunction) &&
                       ctx->DesiredRole != ctx->CurrentRole) {
                reportEvent = MagiUsbRoleToHwEvent(ctx->DesiredRole);
                needReport  = TRUE;
            }
            MagiUsbRecordDiagLocked(ctx, TRUE);
        } else {
            ctx->CurrentRole = UrsRoleNone;
            MagiUsbRecordDiagLocked(ctx, TRUE);
        }
    }
    WdfWaitLockRelease(ctx->HwLock);

    if (!NT_SUCCESS(hwStatus)) {
        return hwStatus;
    }

    /* Report initial/resume hardware event BEFORE enabling PollTimer to prevent event ordering inversion. */
    if (needReport) {
        UrsReportHardwareEvent(Device, reportEvent);
    }

    WdfWaitLockAcquire(ctx->PollLock, NULL);
    InterlockedExchange(&ctx->D0Active, 1);
    if (ctx->PollTimer) {
        (VOID)WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(MAGI_USBROLE_POLL_MS));
    }
    WdfWaitLockRelease(ctx->PollLock);
    return STATUS_SUCCESS;
}

static NTSTATUS MagiUsbD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(Device);

    if (ctx) {
        NTSTATUS qStatus = STATUS_SUCCESS;

        MagiUsbStopPollTimer(ctx);

        if (ctx->HwLock) {
            WdfWaitLockAcquire(ctx->HwLock, NULL);
        }
        if (ctx->Dwc3GlobalBase || ctx->I2c0Base) {
            ctx->LastHwError = MAGI_HWERR_NONE;
            qStatus          = MagiUsbQuiesceHardwareLocked(ctx);
        }
        /* Force I2C0 re-initialization on next D0Entry in case controller lost state in Dx. */
        ctx->I2c0Ready = FALSE;
        if (TargetState == WdfPowerDeviceD3Final) {
            ctx->CurrentRole            = UrsRoleNone;
            ctx->HasReportedInitialRole = FALSE;
            (VOID)qStatus;
            MagiUsbRecordDiagLocked(ctx, TRUE);
        } else {
            /* Preserve CurrentRole and DesiredRole across D1/D2/D3 sleep so D0Entry
             * re-applies the exact active role (including Function mode) in hardware. */
            MagiUsbRecordDiagLocked(ctx, FALSE);
        }
        if (ctx->HwLock) {
            WdfWaitLockRelease(ctx->HwLock);
        }
    }
    return STATUS_SUCCESS;
}

static VOID MagiUsbDeviceCleanup(_In_ WDFOBJECT DeviceObject)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx((WDFDEVICE)DeviceObject);
    if (!ctx) {
        return;
    }
    if (ctx->WaitTimer) {
        (VOID)ExDeleteTimer(ctx->WaitTimer, TRUE, TRUE, NULL);
        ctx->WaitTimer = NULL;
    }
}

static NTSTATUS MagiUsbDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attrs;
    WDF_TIMER_CONFIG             tcfg;
    URS_CONFIG                   ursConfig;
    WDFDEVICE                    device;
    PMAGI_USBROLE_DEV_CTX        ctx;
    NTSTATUS                     status;

    UNREFERENCED_PARAMETER(Driver);

    /* UrsDeviceInitInitialize MUST be called before WdfDeviceCreate. */
    status = UrsDeviceInitInitialize(DeviceInit);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = MagiUsbPrepareHardware;
    pnp.EvtDeviceReleaseHardware = MagiUsbReleaseHardware;
    pnp.EvtDeviceD0Entry         = MagiUsbD0Entry;
    pnp.EvtDeviceD0Exit          = MagiUsbD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, MAGI_USBROLE_DEV_CTX);
    attrs.EvtCleanupCallback = MagiUsbDeviceCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = MagiUsbRoleGetCtx(device);
    ctx->Device        = device;
    ctx->CurrentRole   = UrsRoleNone;
    ctx->DesiredRole   = UrsRoleHost;
    ctx->LastSaradcVal = MAGI_ADC_INVALID;
    magi_volup_detector_init(&ctx->VolUpDetector);

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->PollLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->HwLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT(&tcfg, MagiUsbPollTimerCallback);
    tcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&tcfg, &attrs, &ctx->PollTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx->WaitTimer = ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION | EX_TIMER_NOTIFICATION);
    if (!ctx->WaitTimer) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    URS_CONFIG_INIT(&ursConfig, UrsHostInterfaceTypeXhci, MagiUsbFilterResources);
    ursConfig.EvtUrsSetRole = MagiUsbSetRole;
    status = UrsDeviceInitialize(device, &ursConfig);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&cfg, MagiUsbDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
