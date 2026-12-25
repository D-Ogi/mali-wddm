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

#define MAGI_USBROLE_POLL_MS             40u
#define MAGI_USBROLE_VBUS_DISCHARGE_MS   30u       /* Minimum VBUS discharge settle before vSafe0V poll */
#define MAGI_USBROLE_VSAFE0V_TIMEOUT_MS  650u      /* USB Type-C tSafe0V max (650 ms) */
#define MAGI_USBROLE_VSAFE0V_POLL_MS     20u
#define MAGI_USBROLE_VBUS_POLL_TICKS     3u        /* Poll HUSB320 attach/detach every ~120 ms (<= 650 ms tVBUSOFF) */
#define MAGI_I2C_FAIL_THRESHOLD          3u
#define MAGI_I2C_BACKOFF_MS              1000u     /* Cooldown after consecutive I2C0 poll faults */
#define MAGI_WAKE_RETRY_MS               1000u     /* Retry cadence if WdfDeviceStopIdle fails transiently */
#define MAGI_SARADC_FAIL_THRESHOLD       3u
#define MAGI_SARADC_BACKOFF_MS           1000u     /* Cooldown after consecutive SARADC faults/timeouts */
#define MAGI_DIAG_BACKOFF_BASE_MS        1000u     /* Initial retry cooldown after registry flush failure */
#define MAGI_DIAG_BACKOFF_MAX_MS         30000u    /* Cap on exponential diagnostic flush backoff */
#define MAGI_TOGGLE_PROTECT_MS           5000ULL   /* Window protecting a fresh Vol-Up toggle from stale pre-toggle EvtUrsSetRole */
#define MAGI_I2C_TIMEOUT_100NS           150000ULL /*  15 ms wall-clock deadline */
#define MAGI_I2C_STOP_TIMEOUT_100NS      50000ULL  /*   5 ms wall-clock deadline */
#define MAGI_SARADC_TIMEOUT_100NS        100000ULL /*  10 ms wall-clock deadline */
#define MAGI_DWC3_HALT_TIMEOUT_100NS     5000000ULL /* 500 ms wall-clock deadline */

/* Diagnostic error bitmask stored in Device Parameters\LastHwError. */
#define MAGI_HWERR_NONE                0x00000000u
#define MAGI_HWERR_DWC3_FAULT          0x00000001u
#define MAGI_HWERR_DWC3_HALT_TIMEOUT   0x00000002u
#define MAGI_HWERR_I2C0_FAULT          0x00000004u
#define MAGI_HWERR_RK817_WRITE         0x00000008u
#define MAGI_HWERR_HUSB320_WRITE       0x00000010u
#define MAGI_HWERR_SARADC_FAULT        0x00000020u
#define MAGI_HWERR_EXT_VBUS_BLOCKED    0x00000040u
#define MAGI_HWERR_ROLE_FAULT_MASK     (MAGI_HWERR_DWC3_FAULT | MAGI_HWERR_DWC3_HALT_TIMEOUT | \
                                        MAGI_HWERR_I2C0_FAULT | MAGI_HWERR_RK817_WRITE | \
                                        MAGI_HWERR_HUSB320_WRITE)
#define MAGI_HWERR_ROLE_MASK           (MAGI_HWERR_ROLE_FAULT_MASK | MAGI_HWERR_EXT_VBUS_BLOCKED)

typedef struct _MAGI_USBROLE_DEV_CTX {
    WDFDEVICE             Device;
    WDFTIMER              PollTimer;
    WDFWORKITEM           DiagWorkItem; /* Async registry diagnostic flush; never flushed in D0Exit. */
    WDFWORKITEM           WakeWorkItem; /* Async non-blocking WdfDeviceStopIdle(FALSE) for SxVerifyPending in Dx. */
    WDFWAITLOCK           PollLock;     /* Guards D0Active, S0TimerEligible, UrsEventsArmed, PollAllowed, D0ExitInProgress, and PollTimer arming. */
    WDFWAITLOCK           UrsEventLock; /* Serializes UrsEventsArmed/RoleSeq check + UrsReportHardwareEvent vs MagiUsbStopS0PollTimer. */
    WDFWAITLOCK           DiagLock;     /* Serializes registry diagnostic writes outside HwLock (never taken by D0Exit/PowerCb). */
    WDFWAITLOCK           HwLock;       /* Serializes DWC3/I2C0/SARADC MMIO, WaitTimer, D0Powered, and role state. */
    PEX_TIMER             WaitTimer;
    PCALLBACK_OBJECT      PowerCbObj;
    PVOID                 PowerCbReg;
    volatile UCHAR *      Dwc3GlobalBase;
    volatile UCHAR *      I2c0Base;
    volatile UCHAR *      SaradcBase;
    volatile UCHAR *      PeriCruBase;
    volatile UCHAR *      UsbPhyGrfBase;
    ULONG                 I2c0ConTuning;
    BOOLEAN               I2c0Ready;
    BOOLEAN               SaradcReady;
    BOOLEAN               D0Powered;
    BOOLEAN               InD3Final;
    BOOLEAN               HostVbusActive;
    BOOLEAN               I2cQuiesced;
    BOOLEAN               HwQuiesced;
    BOOLEAN               HwNeedsRestore;
    BOOLEAN               CcNeedsRestore;
    BOOLEAN               SxVerifyPending;
    BOOLEAN               HasReportedInitialRole;
    BOOLEAN               TogglePending;
    BOOLEAN               ToggleReported;
    BOOLEAN               ToggleWasUserVolUp;
    BOOLEAN               PrevAutoDrpUserOverride;
    BOOLEAN               DiagDirty;
    BOOLEAN               DiagWriteRole;
    BOOLEAN               PowerReturnDeferred; /* Guarded by PollLock: PowerCb(1) arrived while D0ExitInProgress == 1. */
    volatile LONG         D0Active;
    volatile LONG         S0TimerEligible;
    volatile LONG         UrsEventsArmed;
    volatile LONG         PollAllowed;
    volatile LONG         SystemLeavingS0;
    volatile LONG         D0ExitInProgress;
    volatile LONG         RoleSeq;
    volatile LONG         LastEventRole;
    volatile LONG         DiagWorkQueued;
    volatile LONG         WakeWorkQueued;
    URS_ROLE              CurrentRole;
    URS_ROLE              DesiredRole;
    URS_ROLE              ReportedRole;
    ULONG                 ToggleCount;
    ULONG                 SetRoleCount;
    ULONG                 WakeStopIdleRefs;
    ULONG                 VbusPollDiv;
    ULONG                 I2cFailCount;
    ULONGLONG             I2cBackoffUntilMs;
    ULONGLONG             WakeRetryAfterMs;
    ULONGLONG             ToggleTimestampMs;
    ULONGLONG             HostVbusDischargeUntilMs;
    ULONG                 SaradcFailCount;
    ULONGLONG             SaradcBackoffUntilMs;
    ULONG                 DiagFailCount;
    ULONGLONG             DiagBackoffUntilMs;
    ULONG                 LastHwError;
    BOOLEAN               LastDiagValid;
    BOOLEAN               LastDiagRoleValid;
    ULONG                 LastDiagRole;
    ULONG                 LastDiagToggles;
    ULONG                 LastDiagSetRoles;
    ULONG                 LastDiagHwErr;
    magi_volup_detector_t     VolUpDetector;
    magi_usb_autodrp_state_t  AutoDrp;
} MAGI_USBROLE_DEV_CTX, *PMAGI_USBROLE_DEV_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_USBROLE_DEV_CTX, MagiUsbRoleGetCtx)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD MagiUsbDeviceAdd;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP MagiUsbDeviceCleanup;
static EVT_WDF_DEVICE_PREPARE_HARDWARE MagiUsbPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE MagiUsbReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY MagiUsbD0Entry;
static EVT_WDF_DEVICE_D0_EXIT MagiUsbD0Exit;
static EVT_URS_DEVICE_FILTER_RESOURCE_REQUIREMENTS MagiUsbFilterResources;
static EVT_URS_SET_ROLE MagiUsbSetRole;
static EVT_WDF_TIMER MagiUsbPollTimerCallback;
static EVT_WDF_WORKITEM MagiUsbDiagWorkItemCallback;
static EVT_WDF_WORKITEM MagiUsbWakeWorkItemCallback;
static CALLBACK_FUNCTION MagiUsbSystemPowerCallback;
static VOID MagiUsbMarkDiagDirtyLocked(_Inout_opt_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ BOOLEAN WriteRole);

static URS_HARDWARE_EVENT MagiUsbRoleToHwEvent(_In_ URS_ROLE Role)
{
    return (Role == UrsRoleFunction) ? UrsHardwareEventIdFloat : UrsHardwareEventIdGround;
}

static URS_ROLE MagiUsbHwEventToRole(_In_ URS_HARDWARE_EVENT Event)
{
    if (Event == UrsHardwareEventIdFloat) {
        return UrsRoleFunction;
    }
    if (Event == UrsHardwareEventIdGround) {
        return UrsRoleHost;
    }
    return UrsRoleNone;
}

static URS_ROLE MagiUsbGetLastEventRole(_In_opt_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    return Ctx ? (URS_ROLE)ReadAcquire(&Ctx->LastEventRole) : UrsRoleNone;
}

static BOOLEAN MagiUsbIsD0Active(_In_opt_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    return (Ctx && ReadAcquire(&Ctx->D0Active) != 0) ? TRUE : FALSE;
}

static BOOLEAN MagiUsbIsUrsEventsArmed(_In_opt_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    return (Ctx && ReadAcquire(&Ctx->UrsEventsArmed) != 0) ? TRUE : FALSE;
}

static BOOLEAN MagiUsbIsPollAllowed(_In_opt_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    return (Ctx && ReadAcquire(&Ctx->PollAllowed) != 0) ? TRUE : FALSE;
}

static BOOLEAN MagiUsbIsLeavingS0(_In_opt_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    return (Ctx && ReadAcquire(&Ctx->SystemLeavingS0) != 0) ? TRUE : FALSE;
}

static ULONGLONG MagiUsbNowMs(VOID)
{
    ULONG64 qpc = 0ULL;
    return KeQueryInterruptTimePrecise(&qpc) / 10000ULL;
}

/* Caller MUST hold Ctx->HwLock (serialized access to single shared EX_TIMER_NOTIFICATION). */
_IRQL_requires_(PASSIVE_LEVEL)
static VOID MagiUsbWaitShortUsLocked(_In_opt_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ ULONG Micros)
{
    LONGLONG due;
    if (!Ctx || !Ctx->WaitTimer || Micros == 0u) {
        return;
    }
    due = -((LONGLONG)Micros * 10LL);
    (VOID)ExSetTimer(Ctx->WaitTimer, due, 0LL, NULL);
    (VOID)KeWaitForSingleObject(Ctx->WaitTimer, Executive, KernelMode, FALSE, NULL);
}

_IRQL_requires_(PASSIVE_LEVEL)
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

_IRQL_requires_(PASSIVE_LEVEL)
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

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN RkI2c0IssueStopLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    RK_I2C_WAIT_STATUS st;
    ULONG              ipdPre = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD));

    if (ipdPre == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
        Ctx->I2c0Ready    = FALSE;
        return FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), RK_I2C_IPD_ALL);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CON), Ctx->I2c0ConTuning | 0x00000011u);
    st = RkI2c0WaitIpdLocked(Ctx, 1u << 5);
    if (st == RK_I2C_WAIT_FAULT) {
        Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
        Ctx->I2c0Ready    = FALSE;
        return FALSE;
    }
    if (st == RK_I2C_WAIT_TIMEOUT) {
        Ctx->I2c0Ready = FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CON), Ctx->I2c0ConTuning);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), RK_I2C_IPD_ALL);
    return (st == RK_I2C_WAIT_OK) ? TRUE : FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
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
            Ctx->I2c0Ready    = FALSE;
            return FALSE;
        }
        if (st == RK_I2C_WAIT_TIMEOUT) {
            Ctx->I2c0Ready = FALSE;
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
            Ctx->I2c0Ready    = FALSE;
            return FALSE;
        }
        if (st == RK_I2C_WAIT_TIMEOUT) {
            Ctx->I2c0Ready = FALSE;
        }
        (VOID)RkI2c0IssueStopLocked(Ctx);
        return FALSE;
    }

    return RkI2c0IssueStopLocked(Ctx);
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN RkI2c0ReadReg8Locked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ UCHAR Addr7,
    _In_ UCHAR Reg,
    _Out_opt_ UCHAR * OutValue)
{
    ULONG              rxWord;
    ULONG              conBase;
    RK_I2C_WAIT_STATUS st;

    if (!OutValue) {
        return FALSE;
    }
    *OutValue = 0u;

    if (!RkI2c0EnsureInitLocked(Ctx)) {
        Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
        return FALSE;
    }

    /* Single-byte Rockchip rk3399-i2c v1 MODE_TRX read (LASTACK=1, ACT2NAK=1, EN=1). */
    conBase = Ctx->I2c0ConTuning | 0x00000063u;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_IPD), RK_I2C_IPD_ALL);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CON), conBase | 0x00000008u);
    st = RkI2c0WaitIpdLocked(Ctx, 1u << 4);
    if (st != RK_I2C_WAIT_OK) {
        if (st == RK_I2C_WAIT_FAULT) {
            Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
            Ctx->I2c0Ready    = FALSE;
            return FALSE;
        }
        if (st == RK_I2C_WAIT_TIMEOUT) {
            Ctx->I2c0Ready = FALSE;
        }
        (VOID)RkI2c0IssueStopLocked(Ctx);
        return FALSE;
    }

    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_MRXADDR), (1u << 24) | ((ULONG)(UCHAR)(Addr7 << 1)));
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_MRXRADDR), (1u << 24) | (ULONG)Reg);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_CON), conBase);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_MRXCNT), 1u);
    st = RkI2c0WaitIpdLocked(Ctx, 1u << 3);
    if (st != RK_I2C_WAIT_OK) {
        if (st == RK_I2C_WAIT_FAULT) {
            Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
            Ctx->I2c0Ready    = FALSE;
            return FALSE;
        }
        if (st == RK_I2C_WAIT_TIMEOUT) {
            Ctx->I2c0Ready = FALSE;
        }
        (VOID)RkI2c0IssueStopLocked(Ctx);
        return FALSE;
    }

    rxWord = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2c0Base + RK_I2C_RXDATA_BASE));
    if (!RkI2c0IssueStopLocked(Ctx)) {
        return FALSE;
    }
    *OutValue = (UCHAR)(rxWord & 0xFFu);
    return TRUE;
}

typedef enum _MAGI_VBUS_WAIT_RESULT {
    MAGI_VBUS_SAFE0V = 0,
    MAGI_VBUS_EXT_PRESENT,
    MAGI_VBUS_READ_ERROR
} MAGI_VBUS_WAIT_RESULT;

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Husb320ReadReg8RetryLocked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ UCHAR Reg,
    _Out_ UCHAR * OutVal);

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Rk817ReadSysStsRetryLocked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _Out_ UCHAR * OutVal);

/* Read-only external-VBUS / vSafe0V verification using BOTH HUSB320 STATUS (0x11 bit 6 VSAFE0V)
 * and RK817 SYS_STS (0xF0 bit 6 PLUG_IN_STS). Fail-closed on any I2C read error. */
_IRQL_requires_(PASSIVE_LEVEL)
static MAGI_VBUS_WAIT_RESULT MagiUsbCheckVbusSafe0VLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    UCHAR husbStatus = 0u;
    UCHAR pmicStatus = 0u;

    if (!Husb320ReadReg8RetryLocked(Ctx, MAGI_HUSB320_REG_STATUS, &husbStatus) ||
        !Rk817ReadSysStsRetryLocked(Ctx, &pmicStatus)) {
        return MAGI_VBUS_READ_ERROR;
    }

    if ((husbStatus & MAGI_HUSB320_STATUS_VSAFE0V) != 0u &&
        (pmicStatus & MAGI_RK817_SYS_STS_PLUG_IN) == 0u) {
        return MAGI_VBUS_SAFE0V;
    }
    return MAGI_VBUS_EXT_PRESENT;
}

/* Wait up to MaxWaitMs (Type-C tSafe0V = 650 ms) for VBUS to discharge to vSafe0V with no
 * external 5V supply present. Returns immediately once vSafe0V is confirmed after MinSettleMs. */
_IRQL_requires_(PASSIVE_LEVEL)
static MAGI_VBUS_WAIT_RESULT MagiUsbWaitVbusSafe0VLocked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ ULONG MinSettleMs,
    _In_ ULONG MaxWaitMs)
{
    ULONG64               qpc = 0ULL;
    ULONGLONG             start100ns;
    ULONGLONG             limit100ns = (ULONGLONG)MaxWaitMs * 10000ULL;
    MAGI_VBUS_WAIT_RESULT res;

    start100ns = KeQueryInterruptTimePrecise(&qpc);
    if (MinSettleMs > 0u) {
        MagiUsbSleepMs(MinSettleMs);
    }

    for (;;) {
        res = MagiUsbCheckVbusSafe0VLocked(Ctx);
        if (res == MAGI_VBUS_SAFE0V || res == MAGI_VBUS_READ_ERROR) {
            return res;
        }
        if ((KeQueryInterruptTimePrecise(&qpc) - start100ns) >= limit100ns) {
            break;
        }
        MagiUsbSleepMs(MAGI_USBROLE_VSAFE0V_POLL_MS);
    }

    return res;
}

/* HARD SAFETY RULE: The ONLY RK817 register ever written is POWER_EN_REG(3) (0xB4),
 * using atomic write-masked bit 2 (OTG_SWITCH): 0x44 (ON) or 0x40 (OFF). */
_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Rk817SetOtgVbusLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ BOOLEAN Enable)
{
    const UCHAR   val = Enable ? (UCHAR)MAGI_RK817_OTG_SWITCH_ON : (UCHAR)MAGI_RK817_OTG_SWITCH_OFF;
    const BOOLEAN hadI2cFault = ((Ctx->LastHwError & MAGI_HWERR_I2C0_FAULT) != 0u) ? TRUE : FALSE;
    ULONG         attempt;

    for (attempt = 0u; attempt < 2u; attempt++) {
        if (RkI2c0WriteReg8Locked(Ctx, MAGI_RK817_I2C_ADDR, MAGI_RK817_REG_POWER_EN3, val)) {
            if (!hadI2cFault) {
                Ctx->LastHwError &= ~MAGI_HWERR_I2C0_FAULT;
            }
            return TRUE;
        }
        if (attempt + 1u < 2u) {
            MagiUsbSleepMs(1u);
        }
    }
    Ctx->LastHwError |= MAGI_HWERR_RK817_WRITE;
    return FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Husb320ReadReg8RetryLocked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ UCHAR Reg,
    _Out_ UCHAR * OutVal)
{
    const BOOLEAN hadI2cFault = ((Ctx->LastHwError & MAGI_HWERR_I2C0_FAULT) != 0u) ? TRUE : FALSE;
    ULONG         attempt;
    *OutVal = 0u;
    for (attempt = 0u; attempt < 2u; attempt++) {
        if (RkI2c0ReadReg8Locked(Ctx, MAGI_HUSB320_I2C_ADDR, Reg, OutVal)) {
            if (!hadI2cFault) {
                Ctx->LastHwError &= ~MAGI_HWERR_I2C0_FAULT;
            }
            return TRUE;
        }
        if (attempt + 1u < 2u) {
            MagiUsbSleepMs(1u);
        }
    }
    Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
    return FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Husb320RmwReg8Locked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ UCHAR Reg,
    _In_ UCHAR ClearMask,
    _In_ UCHAR SetBits)
{
    const BOOLEAN hadI2cFault = ((Ctx->LastHwError & MAGI_HWERR_I2C0_FAULT) != 0u) ? TRUE : FALSE;
    UCHAR         curVal = 0u;
    BOOLEAN       readOk = FALSE;
    UCHAR         newVal;
    ULONG         attempt;

    for (attempt = 0u; attempt < 2u; attempt++) {
        if (RkI2c0ReadReg8Locked(Ctx, MAGI_HUSB320_I2C_ADDR, Reg, &curVal)) {
            readOk = TRUE;
            break;
        }
        if (attempt + 1u < 2u) {
            MagiUsbSleepMs(1u);
        }
    }
    if (!readOk) {
        Ctx->LastHwError |= MAGI_HWERR_HUSB320_WRITE;
        return FALSE;
    }
    if (!hadI2cFault) {
        Ctx->LastHwError &= ~MAGI_HWERR_I2C0_FAULT;
    }

    newVal = (UCHAR)((curVal & (UCHAR)(~ClearMask)) | (SetBits & ClearMask));
    if (newVal == curVal) {
        return TRUE;
    }
    for (attempt = 0u; attempt < 2u; attempt++) {
        if (RkI2c0WriteReg8Locked(Ctx, MAGI_HUSB320_I2C_ADDR, Reg, newVal)) {
            if (!hadI2cFault) {
                Ctx->LastHwError &= ~MAGI_HWERR_I2C0_FAULT;
            }
            return TRUE;
        }
        if (attempt + 1u < 2u) {
            MagiUsbSleepMs(1u);
        }
    }
    Ctx->LastHwError |= MAGI_HWERR_HUSB320_WRITE;
    return FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Husb320VerifyConfigLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ BOOLEAN HostMode)
{
    const UCHAR expectedRole = HostMode ? (UCHAR)MAGI_HUSB320_PORTROLE_SRC : (UCHAR)MAGI_HUSB320_PORTROLE_SNK;
    UCHAR       portRole = 0u;
    UCHAR       ctrl = 0u;
    UCHAR       ctrl1 = 0u;

    if (!Husb320ReadReg8RetryLocked(Ctx, MAGI_HUSB320_REG_PORTROLE, &portRole) ||
        !Husb320ReadReg8RetryLocked(Ctx, MAGI_HUSB320_REG_CONTROL, &ctrl) ||
        !Husb320ReadReg8RetryLocked(Ctx, MAGI_HUSB320_REG_CONTROL1, &ctrl1)) {
        return FALSE;
    }
    return ((portRole & MAGI_HUSB320_PORTROLE_MASK) == expectedRole &&
            (ctrl & MAGI_HUSB320_CTRL_CFG_MASK) == MAGI_HUSB320_CTRL_CFG_VALUE &&
            (ctrl1 & MAGI_HUSB320_CTRL1_CFG_MASK) == MAGI_HUSB320_CTRL1_CFG_VALUE)
               ? TRUE
               : FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Husb320SetPortRoleLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ BOOLEAN HostMode)
{
    const UCHAR role = HostMode ? (UCHAR)MAGI_HUSB320_PORTROLE_SRC : (UCHAR)MAGI_HUSB320_PORTROLE_SNK;

    /* 1. Program CONTROL (0x04): 1.5 A Rp source current (HOST_CUR=10b; POR default 00b
     *    has no Rp pull-up) and INT_MASK=1 (polled mode), preserving [7:3]. */
    if (!Husb320RmwReg8Locked(
            Ctx,
            MAGI_HUSB320_REG_CONTROL,
            MAGI_HUSB320_CTRL_CFG_MASK,
            MAGI_HUSB320_CTRL_CFG_VALUE)) {
        return FALSE;
    }

    /* 2. Program PORTROLE (0x03): SRC (0x01) or SNK (0x02), preserving [7] rsvd,
     *    [6] ORIENTDEB, and [3] AUDIOACC while clearing [5:4] TRY and [2:0] DRP/SNK/SRC. */
    if (!Husb320RmwReg8Locked(
            Ctx,
            MAGI_HUSB320_REG_PORTROLE,
            MAGI_HUSB320_PORTROLE_MASK,
            role)) {
        return FALSE;
    }

    /* 3. Program CONTROL1 (0x05): ENABLE=1 (exit POR I2CDisable state so CC state machine
     *    runs and reports STATUS.ATTACH / TYPE.SOURCE) and AUTO_SNK_EN=0, preserving [7:5]
     *    and [2:0] TCCDEB. */
    if (!Husb320RmwReg8Locked(
            Ctx,
            MAGI_HUSB320_REG_CONTROL1,
            MAGI_HUSB320_CTRL1_CFG_MASK,
            MAGI_HUSB320_CTRL1_CFG_VALUE)) {
        return FALSE;
    }

    return TRUE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Rk817ReadSysStsRetryLocked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _Out_ UCHAR * OutVal)
{
    const BOOLEAN hadI2cFault = ((Ctx->LastHwError & MAGI_HWERR_I2C0_FAULT) != 0u) ? TRUE : FALSE;
    ULONG         attempt;
    *OutVal = 0u;
    for (attempt = 0u; attempt < 2u; attempt++) {
        if (RkI2c0ReadReg8Locked(Ctx, MAGI_RK817_I2C_ADDR, MAGI_RK817_REG_SYS_STS, OutVal)) {
            if (!hadI2cFault) {
                Ctx->LastHwError &= ~MAGI_HWERR_I2C0_FAULT;
            }
            return TRUE;
        }
        if (attempt + 1u < 2u) {
            MagiUsbSleepMs(1u);
        }
    }
    Ctx->LastHwError |= MAGI_HWERR_I2C0_FAULT;
    return FALSE;
}

/* -------------------------------------------------------------------------
 * Synopsys DWC3 Global/Device Control Helpers (0xFE50C000, 4 KB)
 * Caller MUST hold Ctx->HwLock at PASSIVE_LEVEL.
 * ------------------------------------------------------------------------- */

/* Ensure RK3562 Innosilicon USB2PHY OTG port is awake (release U-Boot software suspend /
 * device pull-up override in USB2PHY_CON0 and keep 480 MHz PHY clock enabled in CON2). */
_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Rk3562EnsureUsb2PhyActiveLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    ULONG con2;
    ULONG con0;
    BOOLEAN needPllLock;

    if (!Ctx->UsbPhyGrfBase) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }

    con2 = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->UsbPhyGrfBase + RK3562_USB2PHY_CON2_CLKOUT));
    if (con2 == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    con0 = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->UsbPhyGrfBase + RK3562_USB2PHY_CON0_OTG_SUS));
    if (con0 == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }

    needPllLock = ((con2 & RK3562_USB2PHY_CLKOUT_MASK) != 0u) ||
                  ((con0 & RK3562_USB2PHY_OTG_SUS_MASK) != 0u);

    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->UsbPhyGrfBase + RK3562_USB2PHY_CON2_CLKOUT),
        RK3562_USB2PHY_CLKOUT_ENABLE_VAL);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->UsbPhyGrfBase + RK3562_USB2PHY_CON0_OTG_SUS),
        RK3562_USB2PHY_OTG_RESUME_VAL);

    /* Innosilicon USB2PHY 480 MHz PLL takes ~1.2-1.5 ms to lock when waking from suspend/clock-gate. */
    if (needPllLock) {
        MagiUsbSleepMs(2u);
    } else {
        MagiUsbWaitShortUsLocked(Ctx, 100u);
    }

    con2 = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->UsbPhyGrfBase + RK3562_USB2PHY_CON2_CLKOUT));
    con0 = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->UsbPhyGrfBase + RK3562_USB2PHY_CON0_OTG_SUS));
    if (con2 == 0xFFFFFFFFu || con0 == 0xFFFFFFFFu ||
        (con2 & RK3562_USB2PHY_CLKOUT_MASK) != 0u ||
        (con0 & RK3562_USB2PHY_OTG_SUS_MASK) != 0u) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    return TRUE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Dwc3HaltDeviceModeIfActiveLocked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ BOOLEAN PhyAlreadyActive)
{
    ULONG     gctl;
    ULONG     gsts;
    ULONG     prtCap;
    ULONG     curMod;
    ULONG     phyCfg;
    ULONG     pipeCtl;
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

    /* If the core is already held in CORESOFTRESET, device mode is already halted; let the
     * caller proceed directly to Dwc3CoreSoftResetAndSetRoleLocked (or quiesce cleanly). */
    if ((gctl & MAGI_DWC3_GCTL_CORESOFTRESET) != 0u) {
        return TRUE;
    }

    if (prtCap != MAGI_DWC3_GCTL_PRTCAP_DEVICE &&
        !(prtCap == MAGI_DWC3_GCTL_PRTCAP_OTG && curMod == MAGI_DWC3_GSTS_CURMOD_DEVICE)) {
        return TRUE;
    }

    /* Wake RK3562 USB2PHY (480 MHz clock + UTMI un-suspend) if caller did not already do so. */
    if (!PhyAlreadyActive && !Rk3562EnsureUsb2PhyActiveLocked(Ctx)) {
        return FALSE;
    }

    /* Release any stuck PHYSOFTRST and un-suspend UTMI PHY (SUSPHY/ENBLSLPM) and USB3 PIPE
     * SUSPHY so the device controller state machine has active PHY clocks to assert DEVCTRLHLT. */
    phyCfg  = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0));
    pipeCtl = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB3PIPECTL0));
    if (phyCfg == 0xFFFFFFFFu || pipeCtl == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB3PIPECTL0),
        pipeCtl & ~(MAGI_DWC3_GUSB3PIPECTL_SUSPHY | MAGI_DWC3_GUSB3PIPECTL_PHYSOFTRST));
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0),
        phyCfg & ~(MAGI_DWC3_GUSB2PHYCFG_SUSPHY | MAGI_DWC3_GUSB2PHYCFG_ENBLSLPM | MAGI_DWC3_GUSB2PHYCFG_PHYSOFTRST));
    if ((phyCfg & MAGI_DWC3_GUSB2PHYCFG_PHYSOFTRST) != 0u ||
        (pipeCtl & MAGI_DWC3_GUSB3PIPECTL_PHYSOFTRST) != 0u) {
        MagiUsbSleepMs(2u);
    } else {
        MagiUsbWaitShortUsLocked(Ctx, 100u);
    }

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
    dctl &= ~(MAGI_DWC3_DCTL_RUN_STOP | MAGI_DWC3_DCTL_CSFTRST | MAGI_DWC3_DCTL_KEEP_CONNECT | MAGI_DWC3_DCTL_ULSTCHNG_MASK);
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

/* Synopsys DWC3 core + UTMI/PIPE PHY soft-reset sequence per DWC3 Databook & RK3562 TRM.
 * Required when transitioning between Device (U-Boot/EDK2 fastboot) and Host (USBXHCI.SYS)
 * so the DWC3 MAC clears latched Device-mode state, clears USB3 PIPE SUSPHY (no combphy on
 * DOOGEE U10), enforces snps,dis_u2_susphy_quirk / USBTRDTIM, and locks GFLADJ for 24 MHz refclk. */
_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Dwc3CoreSoftResetAndSetRoleLocked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ ULONG PrtCapMode)
{
    ULONG gctl;
    ULONG phyCfg;
    ULONG pipeCtl;
    ULONG gfladj;
    ULONG cleanPhyCfg;
    ULONG cleanPipeCtl;
    ULONG trdtim;

    gctl    = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL));
    phyCfg  = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0));
    pipeCtl = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB3PIPECTL0));
    if (gctl == 0xFFFFFFFFu || phyCfg == 0xFFFFFFFFu || pipeCtl == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }

    trdtim = ((phyCfg & MAGI_DWC3_GUSB2PHYCFG_PHYIF) != 0u)
                 ? MAGI_DWC3_GUSB2PHYCFG_USBTRDTIM_16BIT
                 : MAGI_DWC3_GUSB2PHYCFG_USBTRDTIM_8BIT;
    cleanPhyCfg = (phyCfg & ~(MAGI_DWC3_GUSB2PHYCFG_SUSPHY |
                              MAGI_DWC3_GUSB2PHYCFG_ENBLSLPM |
                              MAGI_DWC3_GUSB2PHYCFG_USBTRDTIM_MASK |
                              MAGI_DWC3_GUSB2PHYCFG_PHYSOFTRST)) |
                  (trdtim << MAGI_DWC3_GUSB2PHYCFG_USBTRDTIM_SHIFT);
    cleanPipeCtl = (pipeCtl & ~(MAGI_DWC3_GUSB3PIPECTL_SUSPHY |
                                MAGI_DWC3_GUSB3PIPECTL_PHYSOFTRST)) |
                   MAGI_DWC3_GUSB3PIPECTL_DISRXDETINP3;

    /* 1. Ensure UTMI and PIPE clocks are active before asserting PHY/core soft resets. */
    if ((pipeCtl & MAGI_DWC3_GUSB3PIPECTL_SUSPHY) != 0u ||
        (phyCfg & (MAGI_DWC3_GUSB2PHYCFG_SUSPHY | MAGI_DWC3_GUSB2PHYCFG_ENBLSLPM)) != 0u) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB3PIPECTL0),
            cleanPipeCtl);
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0),
            cleanPhyCfg);
        MagiUsbWaitShortUsLocked(Ctx, 100u);
    }

    /* 2. Assert GCTL.CORESOFTRESET + GUSB3PIPECTL0.PHYSOFTRST + GUSB2PHYCFG0.PHYSOFTRST. */
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL),
        gctl | MAGI_DWC3_GCTL_CORESOFTRESET);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB3PIPECTL0),
        cleanPipeCtl | MAGI_DWC3_GUSB3PIPECTL_PHYSOFTRST);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0),
        cleanPhyCfg | MAGI_DWC3_GUSB2PHYCFG_PHYSOFTRST);
    MagiUsbSleepMs(50u);

    /* 3. Deassert PHY soft resets first, wait 50 ms for PHY clock/UTMI stabilization. */
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB3PIPECTL0),
        cleanPipeCtl);
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0),
        cleanPhyCfg);
    MagiUsbSleepMs(50u);

    /* 4. Deassert GCTL.CORESOFTRESET alone (leaving PRTCAPDIR untouched) and wait 20 ms
     * per Synopsys DWC3 Databook so internal reset synchronizers settle cleanly before
     * re-reading post-reset GCTL/GFLADJ defaults and changing PRTCAPDIR. */
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL),
        gctl & ~MAGI_DWC3_GCTL_CORESOFTRESET);
    MagiUsbSleepMs(20u);

    gctl   = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL));
    gfladj = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GFLADJ));
    if (gctl == 0xFFFFFFFFu || gfladj == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }

    /* 5. Program post-reset GCTL (clock gating/scaledown/U2RSTECN + PRTCAPDIR) and GFLADJ
     * (30 MHz sideband adjustment 0x20 for RK3562 24 MHz refclk). */
    gctl &= ~(MAGI_DWC3_GCTL_CORESOFTRESET |
              MAGI_DWC3_GCTL_DSBLCLKGTNG |
              MAGI_DWC3_GCTL_SCALEDOWN_MASK |
              MAGI_DWC3_GCTL_PRTCAP_MASK);
    gctl |= MAGI_DWC3_GCTL_U2RSTECN | (PrtCapMode << MAGI_DWC3_GCTL_PRTCAP_SHIFT);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL), gctl);

    gfladj = (gfladj & ~MAGI_DWC3_GFLADJ_30MHZ_MASK) |
             MAGI_DWC3_GFLADJ_30MHZ_SDBND_SEL |
             MAGI_DWC3_GFLADJ_30MHZ_DEFAULT;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GFLADJ), gfladj);

    /* Read-back verify bus integrity and that PRTCAPDIR, GCTL mode/clock-gating bits,
     * USBTRDTIM, DISRXDETINP3, SUSPHY=0, ENBLSLPM=0, PHYSOFTRST=0, and GFLADJ latched. */
    gctl    = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL));
    phyCfg  = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0));
    pipeCtl = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB3PIPECTL0));
    gfladj  = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GFLADJ));
    if (gctl == 0xFFFFFFFFu || phyCfg == 0xFFFFFFFFu ||
        pipeCtl == 0xFFFFFFFFu || gfladj == 0xFFFFFFFFu ||
        ((gctl & MAGI_DWC3_GCTL_PRTCAP_MASK) >> MAGI_DWC3_GCTL_PRTCAP_SHIFT) != PrtCapMode ||
        (gctl & (MAGI_DWC3_GCTL_CORESOFTRESET | MAGI_DWC3_GCTL_DSBLCLKGTNG | MAGI_DWC3_GCTL_SCALEDOWN_MASK)) != 0u ||
        (gctl & MAGI_DWC3_GCTL_U2RSTECN) == 0u ||
        (phyCfg & (MAGI_DWC3_GUSB2PHYCFG_SUSPHY | MAGI_DWC3_GUSB2PHYCFG_ENBLSLPM | MAGI_DWC3_GUSB2PHYCFG_PHYSOFTRST)) != 0u ||
        ((phyCfg & MAGI_DWC3_GUSB2PHYCFG_USBTRDTIM_MASK) >> MAGI_DWC3_GUSB2PHYCFG_USBTRDTIM_SHIFT) != trdtim ||
        (pipeCtl & (MAGI_DWC3_GUSB3PIPECTL_SUSPHY | MAGI_DWC3_GUSB3PIPECTL_PHYSOFTRST)) != 0u ||
        (pipeCtl & MAGI_DWC3_GUSB3PIPECTL_DISRXDETINP3) == 0u ||
        (gfladj & (MAGI_DWC3_GFLADJ_30MHZ_SDBND_SEL | MAGI_DWC3_GFLADJ_30MHZ_MASK)) !=
            (MAGI_DWC3_GFLADJ_30MHZ_SDBND_SEL | MAGI_DWC3_GFLADJ_30MHZ_DEFAULT)) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    return TRUE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Dwc3ConfigureHostLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    if (!Ctx->Dwc3GlobalBase) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }

    if (!Rk3562EnsureUsb2PhyActiveLocked(Ctx)) {
        return FALSE;
    }

    if (!Dwc3HaltDeviceModeIfActiveLocked(Ctx, TRUE)) {
        return FALSE;
    }

    return Dwc3CoreSoftResetAndSetRoleLocked(Ctx, MAGI_DWC3_GCTL_PRTCAP_HOST);
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN Dwc3ConfigureDeviceLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    ULONG dcfg;

    if (!Ctx->Dwc3GlobalBase) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }

    if (!Rk3562EnsureUsb2PhyActiveLocked(Ctx)) {
        return FALSE;
    }

    if (!Dwc3HaltDeviceModeIfActiveLocked(Ctx, TRUE)) {
        return FALSE;
    }

    if (!Dwc3CoreSoftResetAndSetRoleLocked(Ctx, MAGI_DWC3_GCTL_PRTCAP_DEVICE)) {
        return FALSE;
    }

    /* Program High-Speed 2.0 (maximum-speed = "high-speed" on DOOGEE U10) and verify latch. */
    dcfg = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_DCFG));
    if (dcfg == 0xFFFFFFFFu) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    dcfg = (dcfg & ~MAGI_DWC3_DCFG_DEVSPD_MASK) | MAGI_DWC3_DCFG_DEVSPD_HS;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_DCFG), dcfg);
    dcfg = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_DCFG));
    if (dcfg == 0xFFFFFFFFu || (dcfg & MAGI_DWC3_DCFG_DEVSPD_MASK) != MAGI_DWC3_DCFG_DEVSPD_HS) {
        Ctx->LastHwError |= MAGI_HWERR_DWC3_FAULT;
        return FALSE;
    }
    return TRUE;
}

/* -------------------------------------------------------------------------
 * RK3562 SARADC v2 Ch1 Reader (0xFF730000 + PERI_CRU 0xFF130000)
 * Caller MUST hold Ctx->HwLock at PASSIVE_LEVEL.
 * ------------------------------------------------------------------------- */

static VOID Rk3562RecordSaradcFaultLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ ULONGLONG NowMs)
{
    Ctx->SaradcReady = FALSE;
    if ((Ctx->LastHwError & MAGI_HWERR_SARADC_FAULT) == 0u) {
        Ctx->LastHwError |= MAGI_HWERR_SARADC_FAULT;
        MagiUsbMarkDiagDirtyLocked(Ctx, FALSE);
    }
    if (Ctx->SaradcFailCount < MAGI_SARADC_FAIL_THRESHOLD) {
        Ctx->SaradcFailCount++;
    }
    if (Ctx->SaradcFailCount >= MAGI_SARADC_FAIL_THRESHOLD) {
        Ctx->SaradcBackoffUntilMs = NowMs + MAGI_SARADC_BACKOFF_MS;
    }
}

static BOOLEAN Rk3562InitSaradcLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    ULONG conv;

    /* Configure 1 MHz clk_saradc + one-time APB soft-reset (PERI_CRU uses atomic upper-16-bit
     * write-masked registers; DOOGEE U10 DSDT has no separate Windows SARADC driver). */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->PeriCruBase + RK3562_PERI_CRU_CLK_SARADC), RK3562_PERI_CRU_CLK_1MHZ);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->PeriCruBase + RK3562_PERI_CRU_SRST_SARADC), RK3562_PERI_CRU_SRST_ASSERT);
    KeStallExecutionProcessor(10u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->PeriCruBase + RK3562_PERI_CRU_SRST_SARADC), RK3562_PERI_CRU_SRST_RELEASE);
    KeStallExecutionProcessor(10u);

    conv = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_CONV_CON));
    if (conv == 0xFFFFFFFFu) {
        return FALSE;
    }

    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_T_PD_SOC), 0x20u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_T_DAS_SOC), 0x0Cu);
    Ctx->SaradcReady = TRUE;
    return TRUE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static ULONG Rk3562ReadSaradcCh1Locked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ ULONGLONG NowMs)
{
    ULONG     intSt;
    ULONG     val;
    BOOLEAN   done = FALSE;
    ULONG64   qpc = 0ULL;
    ULONGLONG start100ns;

    if (!Ctx->SaradcBase || !Ctx->PeriCruBase) {
        return MAGI_ADC_INVALID;
    }

    if (Ctx->SaradcBackoffUntilMs != 0ULL && NowMs < Ctx->SaradcBackoffUntilMs) {
        return MAGI_ADC_INVALID;
    }

    if (!Ctx->SaradcReady && !Rk3562InitSaradcLocked(Ctx)) {
        Rk3562RecordSaradcFaultLocked(Ctx, NowMs);
        return MAGI_ADC_INVALID;
    }

    /* Unmask END_INT and trigger single-shot Ch1 conversion without pulsing PERI_CRU reset every poll. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_ST), 0x1u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_EN), RK3562_SARADC_INT_UNMASK);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_CONV_CON), RK3562_SARADC_START_CH1);

    /* Wait 100 us using high-res EX_TIMER (zero >50 us KeStallExecutionProcessor). */
    MagiUsbWaitShortUsLocked(Ctx, 100u);

    start100ns = KeQueryInterruptTimePrecise(&qpc);
    for (;;) {
        intSt = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_ST));
        if (intSt == 0xFFFFFFFFu) {
            Rk3562RecordSaradcFaultLocked(Ctx, NowMs);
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
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_CONV_CON), RK3562_SARADC_STOP_CH1);
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_EN), RK3562_SARADC_INT_MASK);
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_ST), 0x1u);
        Rk3562RecordSaradcFaultLocked(Ctx, NowMs);
        return MAGI_ADC_INVALID;
    }

    val = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_DATA1));
    if (val == 0xFFFFFFFFu) {
        Rk3562RecordSaradcFaultLocked(Ctx, NowMs);
        return MAGI_ADC_INVALID;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_EN), RK3562_SARADC_INT_MASK);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SaradcBase + RK3562_SARADC_END_INT_ST), 0x1u);
    Ctx->SaradcFailCount      = 0u;
    Ctx->SaradcBackoffUntilMs = 0ULL;
    if ((Ctx->LastHwError & MAGI_HWERR_SARADC_FAULT) != 0u) {
        Ctx->LastHwError &= ~MAGI_HWERR_SARADC_FAULT;
        MagiUsbMarkDiagDirtyLocked(Ctx, FALSE);
    }
    return val & 0x03FFu;
}

/* -------------------------------------------------------------------------
 * Diagnostics (PLUGPLAY_REGKEY_DEVICE / Device Parameters)
 * ------------------------------------------------------------------------- */

static VOID MagiUsbMarkDiagDirtyLocked(_Inout_opt_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ BOOLEAN WriteRole)
{
    if (!Ctx) {
        return;
    }
    Ctx->DiagDirty          = TRUE;
    Ctx->DiagFailCount      = 0u;
    Ctx->DiagBackoffUntilMs = 0ULL;
    if (WriteRole) {
        Ctx->DiagWriteRole = TRUE;
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID MagiUsbFlushDiag(_Inout_opt_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    WDFKEY  hKey = NULL;
    ULONG   roleVal = 0u;
    ULONG   toggles = 0u;
    ULONG   setRoles = 0u;
    ULONG   hwErr = 0u;
    BOOLEAN needRole = FALSE;
    BOOLEAN needMeta = FALSE;
    NTSTATUS stRole = STATUS_SUCCESS;
    NTSTATUS stTog  = STATUS_SUCCESS;
    NTSTATUS stSet  = STATUS_SUCCESS;
    NTSTATUS stErr  = STATUS_SUCCESS;
    BOOLEAN  openOk = FALSE;
    DECLARE_CONST_UNICODE_STRING(uRole, L"CurrentRole");
    DECLARE_CONST_UNICODE_STRING(uToggles, L"LastToggleCount");
    DECLARE_CONST_UNICODE_STRING(uSetRoles, L"SetRoleCount");
    DECLARE_CONST_UNICODE_STRING(uHwErr, L"LastHwError");

    if (!Ctx || !Ctx->Device || !Ctx->DiagLock || !Ctx->HwLock) {
        return;
    }

    /* Strict lock order: DiagLock -> HwLock (brief snapshot/commit only).
     * D0Exit and MagiUsbSystemPowerCallback never acquire DiagLock, so power
     * transitions never block on synchronous registry or storage I/O. */
    WdfWaitLockAcquire(Ctx->DiagLock, NULL);

    WdfWaitLockAcquire(Ctx->HwLock, NULL);
    if (!Ctx->D0Powered || MagiUsbIsLeavingS0(Ctx)) {
        WdfWaitLockRelease(Ctx->HwLock);
        WdfWaitLockRelease(Ctx->DiagLock);
        return;
    }
    roleVal  = (ULONG)Ctx->CurrentRole;
    toggles  = Ctx->ToggleCount;
    setRoles = Ctx->SetRoleCount;
    hwErr    = Ctx->LastHwError;
    needRole = (Ctx->DiagWriteRole && (!Ctx->LastDiagRoleValid || Ctx->LastDiagRole != roleVal)) ? TRUE : FALSE;
    needMeta = (!Ctx->LastDiagValid ||
                Ctx->LastDiagToggles != toggles ||
                Ctx->LastDiagSetRoles != setRoles ||
                Ctx->LastDiagHwErr != hwErr) ? TRUE : FALSE;
    if (!needRole && !needMeta) {
        Ctx->DiagDirty     = FALSE;
        Ctx->DiagWriteRole = FALSE;
        WdfWaitLockRelease(Ctx->HwLock);
        WdfWaitLockRelease(Ctx->DiagLock);
        return;
    }
    WdfWaitLockRelease(Ctx->HwLock);

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Ctx->Device,
            PLUGPLAY_REGKEY_DEVICE,
            KEY_SET_VALUE,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey))) {
        openOk = TRUE;
        if (needRole) {
            stRole = WdfRegistryAssignULong(hKey, &uRole, roleVal);
        }
        if (needMeta) {
            stTog = WdfRegistryAssignULong(hKey, &uToggles, toggles);
            stSet = WdfRegistryAssignULong(hKey, &uSetRoles, setRoles);
            stErr = WdfRegistryAssignULong(hKey, &uHwErr, hwErr);
        }
        WdfRegistryClose(hKey);
    }

    WdfWaitLockAcquire(Ctx->HwLock, NULL);
    if (openOk) {
        if (needRole && NT_SUCCESS(stRole)) {
            Ctx->LastDiagRoleValid = TRUE;
            Ctx->LastDiagRole      = roleVal;
            if ((ULONG)Ctx->CurrentRole == roleVal) {
                Ctx->DiagWriteRole = FALSE;
            }
        } else if (!needRole &&
                   Ctx->LastDiagRoleValid &&
                   Ctx->LastDiagRole == (ULONG)Ctx->CurrentRole) {
            Ctx->DiagWriteRole = FALSE;
        }
        if (needMeta && NT_SUCCESS(stTog) && NT_SUCCESS(stSet) && NT_SUCCESS(stErr)) {
            Ctx->LastDiagValid    = TRUE;
            Ctx->LastDiagToggles  = toggles;
            Ctx->LastDiagSetRoles = setRoles;
            Ctx->LastDiagHwErr    = hwErr;
        }
        {
            BOOLEAN stillRole = (Ctx->DiagWriteRole &&
                                 (!Ctx->LastDiagRoleValid || Ctx->LastDiagRole != (ULONG)Ctx->CurrentRole))
                                    ? TRUE
                                    : FALSE;
            BOOLEAN stillMeta = (!Ctx->LastDiagValid ||
                                 Ctx->LastDiagToggles != Ctx->ToggleCount ||
                                 Ctx->LastDiagSetRoles != Ctx->SetRoleCount ||
                                 Ctx->LastDiagHwErr != Ctx->LastHwError)
                                    ? TRUE
                                    : FALSE;
            Ctx->DiagDirty = (stillRole || stillMeta) ? TRUE : FALSE;
        }
    }
    if (!openOk ||
        (needRole && !NT_SUCCESS(stRole)) ||
        (needMeta && (!NT_SUCCESS(stTog) || !NT_SUCCESS(stSet) || !NT_SUCCESS(stErr)))) {
        ULONG shift;
        ULONGLONG delayMs;
        if (Ctx->DiagFailCount < 6u) {
            Ctx->DiagFailCount++;
        }
        shift   = (Ctx->DiagFailCount > 0u) ? (Ctx->DiagFailCount - 1u) : 0u;
        delayMs = (ULONGLONG)MAGI_DIAG_BACKOFF_BASE_MS << shift;
        if (delayMs > (ULONGLONG)MAGI_DIAG_BACKOFF_MAX_MS) {
            delayMs = (ULONGLONG)MAGI_DIAG_BACKOFF_MAX_MS;
        }
        Ctx->DiagBackoffUntilMs = MagiUsbNowMs() + delayMs;
    } else {
        Ctx->DiagFailCount      = 0u;
        Ctx->DiagBackoffUntilMs = 0ULL;
    }
    WdfWaitLockRelease(Ctx->HwLock);

    WdfWaitLockRelease(Ctx->DiagLock);
}

static VOID MagiUsbScheduleDiagFlush(_Inout_opt_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    if (!Ctx || !Ctx->DiagWorkItem || !MagiUsbIsD0Active(Ctx)) {
        return;
    }
    if (InterlockedCompareExchange(&Ctx->DiagWorkQueued, 1, 0) == 0) {
        WdfWorkItemEnqueue(Ctx->DiagWorkItem);
    }
}

_Use_decl_annotations_
static VOID MagiUsbDiagWorkItemCallback(WDFWORKITEM WorkItem)
{
    WDFDEVICE             dev = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(dev);

    if (!ctx) {
        return;
    }
    /* Clear queued latch before flushing so any concurrent dirty transition re-enqueues cleanly. */
    InterlockedExchange(&ctx->DiagWorkQueued, 0);
    MagiUsbFlushDiag(ctx);
}

static VOID MagiUsbScheduleDxWakeVerify(_Inout_opt_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    if (!Ctx || !Ctx->WakeWorkItem ||
        MagiUsbIsLeavingS0(Ctx) ||
        ReadAcquire(&Ctx->S0TimerEligible) == 0) {
        return;
    }
    if (InterlockedCompareExchange(&Ctx->WakeWorkQueued, 1, 0) == 0) {
        WdfWorkItemEnqueue(Ctx->WakeWorkItem);
    }
}

_Use_decl_annotations_
static VOID MagiUsbWakeWorkItemCallback(WDFWORKITEM WorkItem)
{
    WDFDEVICE             dev = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(dev);
    BOOLEAN               needWake = FALSE;
    NTSTATUS              st;

    if (!ctx || !ctx->HwLock) {
        return;
    }
    InterlockedExchange(&ctx->WakeWorkQueued, 0);

    if (MagiUsbIsLeavingS0(ctx) || ReadAcquire(&ctx->S0TimerEligible) == 0) {
        return;
    }

    WdfWaitLockAcquire(ctx->HwLock, NULL);
    needWake = (ctx->SxVerifyPending && !ctx->D0Powered && !ctx->InD3Final &&
                ctx->WakeStopIdleRefs == 0u)
                   ? TRUE
                   : FALSE;
    WdfWaitLockRelease(ctx->HwLock);
    if (!needWake) {
        return;
    }

    /* Non-blocking WdfDeviceStopIdle(FALSE) so WdfWorkItemFlush in ReleaseHardware can never
     * deadlock against PnP teardown. Pair STATUS_SUCCESS immediately; hold STATUS_PENDING
     * refcount until MagiUsbD0Entry clears SxVerifyPending (or ReleaseHardware drains it). */
    st = WdfDeviceStopIdle(dev, FALSE);
    if (st == STATUS_SUCCESS) {
        WdfDeviceResumeIdle(dev);
    } else if (NT_SUCCESS(st)) {
        BOOLEAN releaseNow = FALSE;
        WdfWaitLockAcquire(ctx->HwLock, NULL);
        if (ctx->SxVerifyPending && !ctx->InD3Final) {
            ctx->WakeStopIdleRefs++;
        } else {
            releaseNow = TRUE;
        }
        WdfWaitLockRelease(ctx->HwLock);
        if (releaseNow) {
            WdfDeviceResumeIdle(dev);
        }
    }
}

/* -------------------------------------------------------------------------
 * Electrically-Safe Hardware Role Sequencing (Caller MUST hold Ctx->HwLock)
 * ------------------------------------------------------------------------- */

/* Wait for own OTG boost discharge after Rk817SetOtgVbusLocked(FALSE) before asserting
 * HUSB320 SNK (Rd). Exits early (~30 ms) when VBUS reaches vSafe0V; if an external
 * source holds VBUS at 5V, waits full Type-C tSafe0V (650 ms) so own boost is guaranteed
 * off; on I2C read failure, sleeps full tSafe0V fail-safely before returning. */
_IRQL_requires_(PASSIVE_LEVEL)
static VOID MagiUsbWaitVbusDischargeForSinkLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    MAGI_VBUS_WAIT_RESULT res = MagiUsbWaitVbusSafe0VLocked(
        Ctx, MAGI_USBROLE_VBUS_DISCHARGE_MS, MAGI_USBROLE_VSAFE0V_TIMEOUT_MS);
    if (res == MAGI_VBUS_READ_ERROR) {
        MagiUsbSleepMs(MAGI_USBROLE_VSAFE0V_TIMEOUT_MS);
    }
}

static VOID MagiUsbRecordI2cFaultLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ ULONGLONG NowMs)
{
    if (Ctx->I2cFailCount < MAGI_I2C_FAIL_THRESHOLD) {
        Ctx->I2cFailCount++;
    }
    if (Ctx->I2cFailCount >= MAGI_I2C_FAIL_THRESHOLD) {
        Ctx->I2cBackoffUntilMs = NowMs + MAGI_I2C_BACKOFF_MS;
    }
}

/* USB Type-C cold-socket Host VBUS state machine (I2C0-only, NEVER touches DWC3):
 * - Keeps RK817 OTG_SWITCH OFF (vSafe0V) whenever no debounced Sink (Rd) is attached.
 * - Energizes RK817 OTG_SWITCH (0xB4=0x44) ONLY when AllowVbusOn is TRUE AND HUSB320
 *   STATUS.ATTACH==1 AND TYPE.SOURCE==1 (Attached.SRC) AND both HUSB320 VSAFE0V==1 and
 *   RK817 PLUG_IN_STS==0 are confirmed immediately prior (preventing boost-vs-charger contention).
 * - ALWAYS turns RK817 OTG_SWITCH OFF (0xB4=0x40) on Sink detach (ATTACH==0), even when a
 *   role toggle away from Host is pending or USB0 is in S0 runtime-idle Dx. */
_IRQL_requires_(PASSIVE_LEVEL)
static VOID MagiUsbServiceHostVbusLocked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ ULONGLONG NowMs,
    _In_ BOOLEAN AllowVbusOn,
    _In_ BOOLEAN AllowAutoDrp,
    _Out_ BOOLEAN * AutoSwitchToFunction)
{
    UCHAR   husbSt = 0u;
    UCHAR   husbType = 0u;
    UCHAR   pmicSt = 0u;
    BOOLEAN havePmicSt = FALSE;
    ULONG   prevErr = Ctx->LastHwError;
    BOOLEAN sinkAttached;

    *AutoSwitchToFunction = FALSE;

    if (!Husb320ReadReg8RetryLocked(Ctx, MAGI_HUSB320_REG_STATUS, &husbSt) ||
        !Husb320ReadReg8RetryLocked(Ctx, MAGI_HUSB320_REG_TYPE, &husbType)) {
        magi_usb_autodrp_reset_debounce(&Ctx->AutoDrp);
        MagiUsbRecordI2cFaultLocked(Ctx, NowMs);
        /* Fail-safe: if HUSB320 is persistently unreadable while VBUS boost is active,
         * attempt to drop OTG_SWITCH back to safe cold-socket state. */
        if (Ctx->HostVbusActive && Ctx->I2cFailCount >= MAGI_I2C_FAIL_THRESHOLD) {
            if (Rk817SetOtgVbusLocked(Ctx, FALSE)) {
                Ctx->HostVbusActive           = FALSE;
                Ctx->HostVbusDischargeUntilMs = MagiUsbNowMs() + MAGI_USBROLE_VSAFE0V_TIMEOUT_MS;
                Ctx->LastHwError             &= ~MAGI_HWERR_RK817_WRITE;
            }
        }
        if (Ctx->LastHwError != prevErr) {
            MagiUsbMarkDiagDirtyLocked(Ctx, FALSE);
        }
        return;
    }

    {
        BOOLEAN rk817Fault = FALSE;

        sinkAttached = ((husbSt & MAGI_HUSB320_STATUS_ATTACH) != 0u &&
                        (husbType & MAGI_HUSB320_TYPE_SOURCE) != 0u)
                           ? TRUE
                           : FALSE;

        if (sinkAttached && !Ctx->HostVbusActive) {
            if (AllowVbusOn) {
                if (!Rk817ReadSysStsRetryLocked(Ctx, &pmicSt)) {
                    rk817Fault = TRUE;
                    MagiUsbRecordI2cFaultLocked(Ctx, NowMs);
                } else {
                    havePmicSt = TRUE;
                    if ((husbSt & MAGI_HUSB320_STATUS_VSAFE0V) != 0u &&
                        (pmicSt & MAGI_RK817_SYS_STS_PLUG_IN) == 0u) {
                        /* Debounced Sink (Rd) present AND VBUS confirmed at vSafe0V with no external supply. */
                        Ctx->HostVbusDischargeUntilMs = 0ULL;
                        if (Rk817SetOtgVbusLocked(Ctx, TRUE)) {
                            Ctx->HostVbusActive  = TRUE;
                            Ctx->I2cQuiesced     = FALSE;
                            Ctx->LastHwError    &= ~(MAGI_HWERR_EXT_VBUS_BLOCKED | MAGI_HWERR_RK817_WRITE);
                        } else {
                            if (Rk817SetOtgVbusLocked(Ctx, FALSE)) {
                                Ctx->HostVbusActive           = FALSE;
                                Ctx->HostVbusDischargeUntilMs = MagiUsbNowMs() + MAGI_USBROLE_VSAFE0V_TIMEOUT_MS;
                            } else {
                                /* Write(TRUE) may have been ACKed before STOP timeout and rollback failed:
                                 * conservatively latch HostVbusActive=TRUE so detach/fault recovery keeps
                                 * retrying OTG_SWITCH OFF until confirmed off. */
                                Ctx->HostVbusActive = TRUE;
                                Ctx->I2cQuiesced    = FALSE;
                            }
                            rk817Fault = TRUE;
                            MagiUsbRecordI2cFaultLocked(Ctx, NowMs);
                        }
                    } else {
                        /* External 5V VBUS present on rail: refuse OTG boost to avoid back-powering. */
                        Ctx->LastHwError |= MAGI_HWERR_EXT_VBUS_BLOCKED;
                    }
                }
            }
        } else if (!sinkAttached && Ctx->HostVbusActive) {
            /* Sink detached: immediately disable 5V boost to return receptacle to cold socket (vSafe0V). */
            if (Rk817SetOtgVbusLocked(Ctx, FALSE)) {
                Ctx->HostVbusActive           = FALSE;
                Ctx->HostVbusDischargeUntilMs = MagiUsbNowMs() + MAGI_USBROLE_VSAFE0V_TIMEOUT_MS;
                Ctx->LastHwError             &= ~MAGI_HWERR_RK817_WRITE;
            } else {
                rk817Fault = TRUE;
                MagiUsbRecordI2cFaultLocked(Ctx, NowMs);
            }
        } else {
            if (sinkAttached &&
                Ctx->HostVbusActive &&
                (Ctx->LastHwError & MAGI_HWERR_RK817_WRITE) != 0u &&
                (husbSt & MAGI_HUSB320_STATUS_VSAFE0V) != 0u) {
                /* Reconcile conservative HostVbusActive=TRUE latch from an earlier double RK817
                 * write+rollback fault once I2C0 recovers and VBUS is confirmed at vSafe0V. */
                if (Rk817SetOtgVbusLocked(Ctx, FALSE)) {
                    Ctx->HostVbusActive           = FALSE;
                    Ctx->HostVbusDischargeUntilMs = MagiUsbNowMs() + MAGI_USBROLE_VSAFE0V_TIMEOUT_MS;
                    Ctx->LastHwError             &= ~MAGI_HWERR_RK817_WRITE;
                } else {
                    rk817Fault = TRUE;
                    MagiUsbRecordI2cFaultLocked(Ctx, NowMs);
                }
            } else if (!sinkAttached &&
                       (husbSt & MAGI_HUSB320_STATUS_VSAFE0V) != 0u &&
                       (Ctx->LastHwError & MAGI_HWERR_EXT_VBUS_BLOCKED) != 0u) {
                Ctx->LastHwError &= ~MAGI_HWERR_EXT_VBUS_BLOCKED;
            }
        }

        /* Auto-DRP Host -> Function detection in the same unified I2C0 poll tick so RK817
         * fault/backoff accounting stays consistent across both HUSB320 and RK817, and
         * post-shutoff VBUS discharge blanking prevents self-triggering on Sink detach. */
        if (!AllowAutoDrp || rk817Fault) {
            magi_usb_autodrp_reset_debounce(&Ctx->AutoDrp);
        } else if (Ctx->HostVbusActive) {
            (VOID)magi_usb_autodrp_update(&Ctx->AutoDrp, MAGI_USB_ROLE_HOST, true, false);
        } else {
            if (!havePmicSt) {
                if (!Rk817ReadSysStsRetryLocked(Ctx, &pmicSt)) {
                    rk817Fault = TRUE;
                    magi_usb_autodrp_reset_debounce(&Ctx->AutoDrp);
                    MagiUsbRecordI2cFaultLocked(Ctx, NowMs);
                } else {
                    havePmicSt = TRUE;
                }
            }
            if (havePmicSt) {
                BOOLEAN extVbus = ((pmicSt & MAGI_RK817_SYS_STS_PLUG_IN) != 0u) ? TRUE : FALSE;
                BOOLEAN discharging;
                if ((husbSt & MAGI_HUSB320_STATUS_VSAFE0V) != 0u && !extVbus) {
                    Ctx->HostVbusDischargeUntilMs = 0ULL;
                }
                discharging = (Ctx->HostVbusDischargeUntilMs != 0ULL &&
                               NowMs < Ctx->HostVbusDischargeUntilMs)
                                  ? TRUE
                                  : FALSE;
                if (discharging) {
                    (VOID)magi_usb_autodrp_update(&Ctx->AutoDrp, MAGI_USB_ROLE_HOST, true, extVbus ? true : false);
                } else {
                    Ctx->HostVbusDischargeUntilMs = 0ULL;
                    if (magi_usb_autodrp_update(
                            &Ctx->AutoDrp, MAGI_USB_ROLE_HOST, false, extVbus ? true : false) ==
                        MAGI_USB_ROLE_FUNCTION) {
                        *AutoSwitchToFunction = TRUE;
                    }
                }
            }
        }

        if (!rk817Fault) {
            Ctx->LastHwError      &= ~MAGI_HWERR_I2C0_FAULT;
            Ctx->I2cFailCount      = 0u;
            Ctx->I2cBackoffUntilMs = 0ULL;
        }
    }

    if (Ctx->LastHwError != prevErr) {
        MagiUsbMarkDiagDirtyLocked(Ctx, FALSE);
    }
}

/* I2C0-only cold-socket quiesce for S0->Sx / ReleaseHardware / Dx retry while !D0Powered:
 * disables RK817 5V VBUS and parks HUSB320 in SNK WITHOUT touching DWC3 MMIO (preserving
 * KMDF Dx contract and ufxsynopsys event ring state across aborted sleep). */
_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN MagiUsbQuiesceI2cOnlyLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    if (!Ctx->I2c0Base) {
        return FALSE;
    }
    Ctx->I2cQuiesced = FALSE;
    if (!Rk817SetOtgVbusLocked(Ctx, FALSE)) {
        return FALSE;
    }
    Ctx->HostVbusActive  = FALSE;
    Ctx->LastHwError    &= ~MAGI_HWERR_RK817_WRITE;
    MagiUsbWaitVbusDischargeForSinkLocked(Ctx);
    if (!Husb320SetPortRoleLocked(Ctx, FALSE)) {
        return FALSE;
    }
    Ctx->LastHwError    &= ~(MAGI_HWERR_HUSB320_WRITE | MAGI_HWERR_I2C0_FAULT | MAGI_HWERR_EXT_VBUS_BLOCKED);
    Ctx->CcNeedsRestore  = (Ctx->ReportedRole == UrsRoleHost) ? TRUE : FALSE;
    Ctx->I2cQuiesced     = TRUE;
    return TRUE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS MagiUsbQuiesceHardwareLocked(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx)
{
    BOOLEAN vbusOffOk;
    BOOLEAN dwc3Ok = TRUE;

    Ctx->HwQuiesced  = FALSE;
    Ctx->I2cQuiesced = FALSE;
    /* 1. Disable RK817 5V OTG VBUS immediately before any DWC3 halt wait. */
    vbusOffOk = Rk817SetOtgVbusLocked(Ctx, FALSE);
    if (vbusOffOk) {
        Ctx->HostVbusActive = FALSE;
    }
    /* 2. Always halt DWC3 Device mode if powered in D0 (no electrical dependency on I2C0). */
    if (Ctx->D0Powered) {
        dwc3Ok = Dwc3HaltDeviceModeIfActiveLocked(Ctx, FALSE);
    }
    /* 3. Never assert HUSB320 SNK (Rd) if RK817 OTG boost might still be ON. */
    if (!vbusOffOk) {
        return STATUS_IO_DEVICE_ERROR;
    }
    /* 4. Wait for VBUS discharge to vSafe0V (up to Type-C tSafe0V = 650 ms) before SNK/Rd. */
    MagiUsbWaitVbusDischargeForSinkLocked(Ctx);
    /* 5. Park Type-C CC controller in Sink/UFP (Rd). */
    if (!Husb320SetPortRoleLocked(Ctx, FALSE)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    Ctx->I2cQuiesced = TRUE;
    if (!dwc3Ok) {
        return STATUS_DEVICE_NOT_READY;
    }
    Ctx->LastHwError    &= ~MAGI_HWERR_ROLE_MASK;
    Ctx->CcNeedsRestore  = FALSE;
    Ctx->HwQuiesced      = TRUE;
    return STATUS_SUCCESS;
}

/* Prepare DWC3 for Host teardown/transition WITHOUT energizing 5V VBUS or asserting HUSB320 SRC
 * (used when a user-selected toggle away from Host is pending or system is leaving S0). */
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS MagiUsbApplySafeHostNoVbusLocked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ BOOLEAN AlreadyDischarged)
{
    Ctx->HwQuiesced  = FALSE;
    Ctx->I2cQuiesced = FALSE;
    if (!AlreadyDischarged) {
        if (!Rk817SetOtgVbusLocked(Ctx, FALSE)) {
            return STATUS_IO_DEVICE_ERROR;
        }
        Ctx->HostVbusActive = FALSE;
        MagiUsbWaitVbusDischargeForSinkLocked(Ctx);
    }
    if (!Husb320SetPortRoleLocked(Ctx, FALSE)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    Ctx->I2cQuiesced = TRUE;
    if (!Dwc3ConfigureHostLocked(Ctx)) {
        return STATUS_DEVICE_NOT_READY;
    }
    Ctx->LastHwError    &= ~MAGI_HWERR_ROLE_MASK;
    Ctx->CcNeedsRestore  = TRUE;
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS MagiUsbApplyRoleHardwareLocked(
    _Inout_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ URS_ROLE Role,
    _In_ BOOLEAN AlreadyDischarged)
{
    switch (Role) {
    case UrsRoleHost:
        Ctx->HwQuiesced  = FALSE;
        Ctx->I2cQuiesced = FALSE;
        /* 1. USB Type-C cold-socket rule: ensure 5V VBUS boost is OFF and discharged before
         *    HUSB320 PORTROLE=SRC enters ErrorRecovery. OTG_SWITCH is energized strictly by
         *    MagiUsbServiceHostVbusLocked once HUSB320 debounces Sink Rd (Attached.SRC) and
         *    confirms vSafe0V / no external 5V VBUS. */
        if (!AlreadyDischarged) {
            if (!Rk817SetOtgVbusLocked(Ctx, FALSE)) {
                return STATUS_IO_DEVICE_ERROR;
            }
            Ctx->HostVbusActive = FALSE;
            MagiUsbWaitVbusDischargeForSinkLocked(Ctx);
        }
        /* 2. Halt Device mode cleanly if active; set PRTCAPDIR=1 + SUSPHY=0. */
        if (!Dwc3ConfigureHostLocked(Ctx)) {
            return STATUS_DEVICE_NOT_READY;
        }
        /* 3. Switch Type-C CC controller to Source/DFP (Rp) while keeping VBUS cold (vSafe0V). */
        if (!Husb320SetPortRoleLocked(Ctx, TRUE)) {
            return STATUS_IO_DEVICE_ERROR;
        }
        Ctx->LastHwError    &= ~MAGI_HWERR_ROLE_MASK;
        Ctx->CcNeedsRestore  = FALSE;
        return STATUS_SUCCESS;

    case UrsRoleFunction:
        Ctx->HwQuiesced  = FALSE;
        Ctx->I2cQuiesced = FALSE;
        /* 1. Disable 5V VBUS first (reg 0xB4 = 0x40); abort if boost might still be ON. */
        if (!AlreadyDischarged) {
            if (!Rk817SetOtgVbusLocked(Ctx, FALSE)) {
                return STATUS_IO_DEVICE_ERROR;
            }
            Ctx->HostVbusActive = FALSE;
            /* 2. Wait for own VBUS discharge to vSafe0V (up to Type-C tSafe0V = 650 ms) before SNK/Rd. */
            MagiUsbWaitVbusDischargeForSinkLocked(Ctx);
        }
        /* 3. Switch Type-C CC controller to Sink/UFP (Rd). */
        if (!Husb320SetPortRoleLocked(Ctx, FALSE)) {
            return STATUS_IO_DEVICE_ERROR;
        }
        Ctx->I2cQuiesced = TRUE;
        /* 4. Set PRTCAPDIR=2, SUSPHY=0, DCFG.DEVSPD=0 (High-Speed 2.0). */
        if (!Dwc3ConfigureDeviceLocked(Ctx)) {
            return STATUS_DEVICE_NOT_READY;
        }
        Ctx->LastHwError    &= ~MAGI_HWERR_ROLE_MASK;
        Ctx->CcNeedsRestore  = FALSE;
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

static BOOLEAN MagiUsbDescCoversDwc3Global(_In_opt_ PIO_RESOURCE_DESCRIPTOR Desc)
{
    ULONGLONG minAddr = 0ULL;
    ULONGLONG maxAddr = 0ULL;
    ULONGLONG len;
    ULONGLONG globalEnd = MAGI_DWC3_GLOBAL_PHYS + MAGI_DWC3_GLOBAL_LEN - 1ULL;

    if (!Desc || (Desc->Type != CmResourceTypeMemory && Desc->Type != CmResourceTypeMemoryLarge)) {
        return FALSE;
    }

    len = RtlIoDecodeMemIoResource(Desc, NULL, &minAddr, &maxAddr);
    if (len < MAGI_DWC3_GLOBAL_LEN || maxAddr < minAddr || (maxAddr - minAddr) < (len - 1ULL)) {
        return FALSE;
    }

    /* Require guaranteed coverage of [MAGI_DWC3_GLOBAL_PHYS, globalEnd] for every valid
     * placement inside [minAddr, maxAddr]: highest possible start <= globalStart AND
     * lowest possible end >= globalEnd (overflow-safe). */
    if ((maxAddr - (len - 1ULL)) > MAGI_DWC3_GLOBAL_PHYS) {
        return FALSE;
    }
    if (minAddr > (MAXULONGLONG - (len - 1ULL)) || (minAddr + (len - 1ULL)) < globalEnd) {
        return FALSE;
    }
    return TRUE;
}

_Use_decl_annotations_
static NTSTATUS MagiUsbFilterResources(
    WDFDEVICE Device,
    WDFIORESREQLIST IoResourceRequirementsList,
    URSIORESLIST HostRoleResources,
    URSIORESLIST FunctionRoleResources)
{
    ULONG    listCount;
    ULONG    listIdx;
    ULONG    chosenList = MAXULONG;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(Device);

    listCount = WdfIoResourceRequirementsListGetCount(IoResourceRequirementsList);

    /* Pass 1: find the first complete logical config with primary (non-alternative)
     * descriptors covering DWC3 global MMIO + GSIV 181. */
    for (listIdx = 0u; listIdx < listCount; listIdx++) {
        WDFIORESLIST resList = WdfIoResourceRequirementsListGetIoResList(IoResourceRequirementsList, listIdx);
        ULONG        resCount;
        ULONG        resIdx;
        BOOLEAN      hasMem = FALSE;
        BOOLEAN      hasInt = FALSE;

        if (!resList) {
            continue;
        }
        resCount = WdfIoResourceListGetCount(resList);
        for (resIdx = 0u; resIdx < resCount; resIdx++) {
            PIO_RESOURCE_DESCRIPTOR desc = WdfIoResourceListGetDescriptor(resList, resIdx);
            if (!desc || (desc->Option & IO_RESOURCE_ALTERNATIVE) != 0u) {
                continue;
            }
            if (desc->Type == CmResourceTypeInterrupt) {
                hasInt = TRUE;
            } else if (MagiUsbDescCoversDwc3Global(desc)) {
                hasMem = TRUE;
            }
        }
        if (hasMem && hasInt) {
            chosenList = listIdx;
            break;
        }
    }

    if (chosenList == MAXULONG) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Pass 2 (fallible appends only): forward chosenList's matched primary descriptors and
     * any attached IO_RESOURCE_ALTERNATIVE descriptors to Host/Function child lists before
     * mutating IoResourceRequirementsList, so partial failure leaves parent requirements intact. */
    {
        WDFIORESLIST chosenResList = WdfIoResourceRequirementsListGetIoResList(IoResourceRequirementsList, chosenList);
        ULONG        resCount;
        ULONG        resIdx;
        ULONG        curPrimary = 0u; /* 0=other, 1=dwc3 mem, 2=interrupt */

        if (!chosenResList) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }

        resCount = WdfIoResourceListGetCount(chosenResList);
        for (resIdx = 0u; resIdx < resCount; resIdx++) {
            PIO_RESOURCE_DESCRIPTOR desc = WdfIoResourceListGetDescriptor(chosenResList, resIdx);
            if (!desc) {
                continue;
            }
            if ((desc->Option & IO_RESOURCE_ALTERNATIVE) == 0u) {
                if (MagiUsbDescCoversDwc3Global(desc)) {
                    curPrimary = 1u;
                } else if (desc->Type == CmResourceTypeInterrupt) {
                    curPrimary = 2u;
                } else {
                    curPrimary = 0u;
                }
            }
            if (curPrimary == 1u) {
                if (MagiUsbDescCoversDwc3Global(desc)) {
                    IO_RESOURCE_DESCRIPTOR sharedMem = *desc;
                    sharedMem.ShareDisposition = CmResourceShareShared;
                    status = UrsIoResourceListAppendDescriptor(HostRoleResources, &sharedMem);
                    if (!NT_SUCCESS(status)) {
                        return status;
                    }
                    status = UrsIoResourceListAppendDescriptor(FunctionRoleResources, &sharedMem);
                    if (!NT_SUCCESS(status)) {
                        return status;
                    }
                }
            } else if (curPrimary == 2u) {
                if (desc->Type == CmResourceTypeInterrupt) {
                    status = UrsIoResourceListAppendDescriptor(HostRoleResources, desc);
                    if (!NT_SUCCESS(status)) {
                        return status;
                    }
                    status = UrsIoResourceListAppendDescriptor(FunctionRoleResources, desc);
                    if (!NT_SUCCESS(status)) {
                        return status;
                    }
                }
            }
        }

        /* Pass 3 (infallible mutations): prune non-chosen logical configs so PnP cannot select
         * an unforwarded or empty alternative config, keep DWC3 MMIO on the parent FDO as
         * CmResourceShareShared (matching inbox urssynopsys.sys so PnP replaces exclusive ACPI
         * BootConfig with shared AllocConfig), and strip Interrupt descriptors from the parent. */
        for (listIdx = listCount; listIdx > 0u; listIdx--) {
            ULONG idx = listIdx - 1u;
            if (idx != chosenList) {
                WdfIoResourceRequirementsListRemove(IoResourceRequirementsList, idx);
            }
        }

        resCount   = WdfIoResourceListGetCount(chosenResList);
        resIdx     = 0u;
        curPrimary = 0u;
        while (resIdx < resCount) {
            PIO_RESOURCE_DESCRIPTOR desc = WdfIoResourceListGetDescriptor(chosenResList, resIdx);
            if (!desc) {
                resIdx++;
                continue;
            }
            if ((desc->Option & IO_RESOURCE_ALTERNATIVE) == 0u) {
                if (MagiUsbDescCoversDwc3Global(desc)) {
                    curPrimary = 1u;
                } else if (desc->Type == CmResourceTypeInterrupt) {
                    curPrimary = 2u;
                } else {
                    curPrimary = 0u;
                }
            }
            if (curPrimary == 1u) {
                if (!MagiUsbDescCoversDwc3Global(desc)) {
                    /* Drop non-covering or non-memory IO_RESOURCE_ALTERNATIVE under a matched
                     * DWC3 memory primary so PnP cannot select an unvalidated/exclusive alternative. */
                    WdfIoResourceListRemove(chosenResList, resIdx);
                    resCount--;
                } else {
                    if (desc->ShareDisposition != CmResourceShareShared) {
                        IO_RESOURCE_DESCRIPTOR sharedMem = *desc;
                        sharedMem.ShareDisposition = CmResourceShareShared;
                        WdfIoResourceListUpdateDescriptor(chosenResList, &sharedMem, resIdx);
                    }
                    resIdx++;
                }
            } else if (curPrimary == 2u) {
                WdfIoResourceListRemove(chosenResList, resIdx);
                resCount--;
            } else {
                resIdx++;
            }
        }
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiUsbSetRole(WDFDEVICE Device, URS_ROLE Role)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(Device);
    NTSTATUS              status;
    BOOLEAN               staleHostWhileSwitchingAway = FALSE;
    BOOLEAN               suppressHostVbus = FALSE;
    BOOLEAN               flushDiag = FALSE;

    if (!ctx || !ctx->HwLock) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Role != UrsRoleHost && Role != UrsRoleFunction && Role != UrsRoleNone) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(ctx->HwLock, NULL);
    ctx->SetRoleCount++;
    if (!ctx->D0Powered) {
        if (Role == UrsRoleNone && ctx->HwQuiesced &&
            ctx->CurrentRole == UrsRoleNone &&
            (ctx->LastHwError & MAGI_HWERR_ROLE_FAULT_MASK) == MAGI_HWERR_NONE) {
            /* Hardware is confirmed quiesced in Dx; treat UrsRoleNone as a clean no-op.
             * Preserve DesiredRole so PnP rebalance/restart never strands USB0 in UrsRoleNone. */
            ctx->ReportedRole = UrsRoleNone;
            if (!ctx->TogglePending) {
                (VOID)InterlockedIncrement(&ctx->RoleSeq);
            }
            MagiUsbMarkDiagDirtyLocked(ctx, TRUE);
            WdfWaitLockRelease(ctx->HwLock);
            return STATUS_SUCCESS;
        }
        MagiUsbMarkDiagDirtyLocked(ctx, FALSE);
        WdfWaitLockRelease(ctx->HwLock);
        return STATUS_DEVICE_NOT_READY;
    }

    /* Update DesiredRole only for concrete Host/Function roles (never overwrite DesiredRole
     * with UrsRoleNone during teardown or PnP rebalance). */
    {
        ULONGLONG nowMs       = MagiUsbNowMs();
        BOOLEAN   freshToggle = (ctx->TogglePending &&
                                 (!ctx->ToggleReported ||
                                  (nowMs >= ctx->ToggleTimestampMs &&
                                   (nowMs - ctx->ToggleTimestampMs) < MAGI_TOGGLE_PROTECT_MS)))
                                    ? TRUE
                                    : FALSE;
        if (Role == UrsRoleHost || Role == UrsRoleFunction) {
            if (!freshToggle || Role == ctx->DesiredRole) {
                if (ctx->TogglePending && ctx->ToggleWasUserVolUp && Role != ctx->DesiredRole) {
                    magi_usb_autodrp_set_user_override(
                        &ctx->AutoDrp, ctx->PrevAutoDrpUserOverride ? true : false);
                }
                ctx->DesiredRole        = Role;
                ctx->TogglePending      = FALSE;
                ctx->ToggleReported     = FALSE;
                ctx->ToggleWasUserVolUp = FALSE;
                (VOID)InterlockedIncrement(&ctx->RoleSeq);
            } else if (Role == UrsRoleHost && ctx->DesiredRole != UrsRoleHost) {
                staleHostWhileSwitchingAway = TRUE;
            }
        } else if (!freshToggle) {
            if (ctx->TogglePending) {
                if (ctx->ToggleWasUserVolUp) {
                    magi_usb_autodrp_set_user_override(
                        &ctx->AutoDrp, ctx->PrevAutoDrpUserOverride ? true : false);
                }
                if (ctx->ReportedRole == UrsRoleHost || ctx->ReportedRole == UrsRoleFunction) {
                    ctx->DesiredRole = ctx->ReportedRole;
                }
            }
            ctx->TogglePending      = FALSE;
            ctx->ToggleReported     = FALSE;
            ctx->ToggleWasUserVolUp = FALSE;
            (VOID)InterlockedIncrement(&ctx->RoleSeq);
        }
        magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
    }

    /* Never energize 5V VBUS or leave it energized for Host when a toggle away from Host is
     * in flight or the system is actively leaving S0. */
    suppressHostVbus = (Role == UrsRoleHost &&
                        (staleHostWhileSwitchingAway || MagiUsbIsLeavingS0(ctx)))
                           ? TRUE
                           : FALSE;

    if (!suppressHostVbus &&
        !ctx->HwNeedsRestore &&
        !ctx->CcNeedsRestore &&
        ctx->CurrentRole == Role &&
        (Role != UrsRoleNone || ctx->HwQuiesced) &&
        (ctx->LastHwError & MAGI_HWERR_ROLE_FAULT_MASK) == MAGI_HWERR_NONE) {
        ctx->ReportedRole = (Role == UrsRoleHost || Role == UrsRoleFunction) ? Role : UrsRoleNone;
        MagiUsbMarkDiagDirtyLocked(ctx, TRUE);
        flushDiag = (!MagiUsbIsLeavingS0(ctx)) ? TRUE : FALSE;
        WdfWaitLockRelease(ctx->HwLock);
        if (flushDiag) {
            MagiUsbScheduleDiagFlush(ctx);
        }
        return STATUS_SUCCESS;
    }

    ctx->LastHwError &= ~MAGI_HWERR_ROLE_MASK;
    if (suppressHostVbus) {
        status              = MagiUsbApplySafeHostNoVbusLocked(ctx, FALSE);
        ctx->CurrentRole    = UrsRoleNone;
        ctx->HwNeedsRestore = NT_SUCCESS(status) ? FALSE : TRUE;
        ctx->CcNeedsRestore = TRUE;
        ctx->ReportedRole   = NT_SUCCESS(status) ? UrsRoleHost : UrsRoleNone;
    } else {
        status = MagiUsbApplyRoleHardwareLocked(ctx, Role, FALSE);
        if (NT_SUCCESS(status)) {
            ctx->CurrentRole    = Role;
            ctx->HwNeedsRestore = FALSE;
            ctx->CcNeedsRestore = FALSE;
            ctx->ReportedRole   = (Role == UrsRoleHost || Role == UrsRoleFunction) ? Role : UrsRoleNone;
            if (Role == UrsRoleHost) {
                ctx->VbusPollDiv = MAGI_USBROLE_VBUS_POLL_TICKS;
            }
        } else {
            ctx->CurrentRole    = UrsRoleNone;
            ctx->HwQuiesced     = FALSE;
            ctx->HwNeedsRestore = TRUE;
            ctx->ReportedRole   = UrsRoleNone;
        }
    }

    MagiUsbMarkDiagDirtyLocked(ctx, TRUE);
    flushDiag = (!MagiUsbIsLeavingS0(ctx)) ? TRUE : FALSE;
    WdfWaitLockRelease(ctx->HwLock);
    if (flushDiag) {
        MagiUsbScheduleDiagFlush(ctx);
    }
    return status;
}

/* -------------------------------------------------------------------------
 * Passive 40 ms Volume-Up 5x Click Polling Timer
 * ------------------------------------------------------------------------- */

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN MagiUsbReportEventIfCurrent(
    _In_opt_ PMAGI_USBROLE_DEV_CTX Ctx,
    _In_ URS_HARDWARE_EVENT Event,
    _In_ LONG ExpectedSeq)
{
    BOOLEAN sent = FALSE;
    if (!Ctx || !Ctx->UrsEventLock || !Ctx->Device) {
        return FALSE;
    }
    /* Never hold HwLock or PollLock when calling this helper. UrsEventsArmed stays active
     * across S0 runtime-idle Dx so UrsReportHardwareEvent wakes USB0 to D0 on a Vol-Up 5x
     * toggle; RoleSeq prevents a stale timer event from overtaking a concurrent EvtUrsSetRole. */
    WdfWaitLockAcquire(Ctx->UrsEventLock, NULL);
    if (MagiUsbIsUrsEventsArmed(Ctx) &&
        InterlockedCompareExchange(&Ctx->RoleSeq, 0, 0) == ExpectedSeq) {
        UrsReportHardwareEvent(Ctx->Device, Event);
        InterlockedExchange(&Ctx->LastEventRole, (LONG)MagiUsbHwEventToRole(Event));
        sent = TRUE;
    }
    WdfWaitLockRelease(Ctx->UrsEventLock);
    return sent;
}

_Use_decl_annotations_
static VOID MagiUsbPollTimerCallback(WDFTIMER Timer)
{
    WDFDEVICE             dev = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(dev);
    BOOLEAN               triggered = FALSE;
    BOOLEAN               flushDiag = FALSE;
    BOOLEAN               scheduleWake = FALSE;
    URS_ROLE              nextRole = UrsRoleHost;
    LONG                  expectedSeq = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        NT_ASSERT(FALSE);
        return;
    }
    _Analysis_assume_(KeGetCurrentIrql() == PASSIVE_LEVEL);

    if (!ctx || !ctx->HwLock || !MagiUsbIsPollAllowed(ctx)) {
        return;
    }

    /* S0-scoped poll: I2C0 and SARADC remain powered across S0 runtime-idle Dx, so cold-socket
     * HUSB320 attach/detach VBUS gating and Vol-Up click detection stay active in S0 even when
     * USB0 is in runtime-idle Dx. Never touch DWC3 when !D0Powered and never flush diagnostics
     * while D0Active == 0. */
    WdfWaitLockAcquire(ctx->HwLock, NULL);
    if (!ctx->InD3Final && !MagiUsbIsLeavingS0(ctx) && MagiUsbIsPollAllowed(ctx)) {
        ULONGLONG nowMs = MagiUsbNowMs();
        ULONG     adc   = Rk3562ReadSaradcCh1Locked(ctx, nowMs);

        /* Expire stale reported TogglePending if UrsCx aborted or ignored a role switch so
         * VBUS gating and DesiredRole can never become permanently wedged. Preserve unreported
         * toggles until MagiUsbD0Entry reports them. */
        if (ctx->TogglePending &&
            ctx->ToggleReported &&
            nowMs >= ctx->ToggleTimestampMs &&
            (nowMs - ctx->ToggleTimestampMs) >= MAGI_TOGGLE_PROTECT_MS) {
            BOOLEAN failedToApply = (ctx->DesiredRole != ctx->ReportedRole) ? TRUE : FALSE;
            ctx->TogglePending    = FALSE;
            ctx->ToggleReported   = FALSE;
            if (ctx->ReportedRole == UrsRoleHost || ctx->ReportedRole == UrsRoleFunction) {
                ctx->DesiredRole = ctx->ReportedRole;
            }
            if (ctx->ToggleWasUserVolUp) {
                if (failedToApply) {
                    magi_usb_autodrp_set_user_override(
                        &ctx->AutoDrp, ctx->PrevAutoDrpUserOverride ? true : false);
                } else {
                    magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
                }
                ctx->ToggleWasUserVolUp = FALSE;
            } else {
                magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
            }
        }

        if (adc != MAGI_ADC_INVALID &&
            magi_volup_detector_update(&ctx->VolUpDetector, (uint32_t)adc, (uint64_t)nowMs)) {
            URS_ROLE baseRole = (ctx->DesiredRole == UrsRoleHost || ctx->DesiredRole == UrsRoleFunction)
                                    ? ctx->DesiredRole
                                    : ctx->CurrentRole;
            magi_usb_role_t cur;
            magi_usb_role_t next;
            if (baseRole == UrsRoleHost) {
                cur = MAGI_USB_ROLE_HOST;
            } else if (baseRole == UrsRoleFunction) {
                cur = MAGI_USB_ROLE_FUNCTION;
            } else {
                cur = MAGI_USB_ROLE_NONE;
            }
            next                   = magi_usb_role_toggle(cur);
            nextRole               = (next == MAGI_USB_ROLE_HOST) ? UrsRoleHost : UrsRoleFunction;
            BOOLEAN wasUserVolUpPending = (ctx->TogglePending && ctx->ToggleWasUserVolUp) ? TRUE : FALSE;
            ctx->DesiredRole            = nextRole;
            ctx->TogglePending          = TRUE;
            ctx->ToggleReported         = TRUE; /* Claimed for delivery; reverted if UrsReportHardwareEvent is skipped. */
            ctx->ToggleTimestampMs      = nowMs;
            expectedSeq                 = InterlockedIncrement(&ctx->RoleSeq);
            ctx->ToggleCount++;
            if (!wasUserVolUpPending) {
                ctx->PrevAutoDrpUserOverride = ctx->AutoDrp.user_override ? TRUE : FALSE;
            }
            ctx->ToggleWasUserVolUp = TRUE;
            magi_usb_autodrp_set_user_override(&ctx->AutoDrp, true);
            triggered              = TRUE;
            MagiUsbMarkDiagDirtyLocked(ctx, FALSE);
        }

        /* Deliver any unreported pending toggle once URS events are re-armed in S0 (e.g. if
         * an aborted S0 exit disarmed UrsEventsArmed between trigger and UrsReportHardwareEvent). */
        if (!triggered &&
            ctx->TogglePending &&
            !ctx->ToggleReported &&
            MagiUsbIsUrsEventsArmed(ctx) &&
            !MagiUsbIsLeavingS0(ctx)) {
            if ((ctx->DesiredRole == UrsRoleHost || ctx->DesiredRole == UrsRoleFunction) &&
                (ctx->DesiredRole != MagiUsbGetLastEventRole(ctx) ||
                 ctx->DesiredRole != ctx->ReportedRole)) {
                ctx->ToggleReported    = TRUE;
                ctx->ToggleTimestampMs = nowMs;
                expectedSeq            = InterlockedIncrement(&ctx->RoleSeq);
                nextRole               = ctx->DesiredRole;
                triggered              = TRUE;
            } else {
                BOOLEAN failedToApply = (ctx->DesiredRole != ctx->ReportedRole) ? TRUE : FALSE;
                ctx->TogglePending    = FALSE;
                if (ctx->ReportedRole == UrsRoleHost || ctx->ReportedRole == UrsRoleFunction) {
                    ctx->DesiredRole = ctx->ReportedRole;
                }
                if (ctx->ToggleWasUserVolUp) {
                    if (failedToApply) {
                        magi_usb_autodrp_set_user_override(
                            &ctx->AutoDrp, ctx->PrevAutoDrpUserOverride ? true : false);
                    } else {
                        magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
                    }
                    ctx->ToggleWasUserVolUp = FALSE;
                } else {
                    magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
                }
            }
        }

        /* Rate-limited (~120 ms with 1000 ms backoff on 3 consecutive I2C faults) Type-C
         * cold-socket Host VBUS management and detached quiesce recovery.
         * Never gate Sink-detach VBUS shutoff or failed-quiesce recovery on !TogglePending. */
        if (!triggered && ctx->I2c0Base) {
            ctx->VbusPollDiv++;
            if (ctx->VbusPollDiv >= MAGI_USBROLE_VBUS_POLL_TICKS &&
                (ctx->I2cBackoffUntilMs == 0ULL || nowMs >= ctx->I2cBackoffUntilMs)) {
                ctx->VbusPollDiv = 0u;
                if (ctx->ReportedRole == UrsRoleHost) {
                    BOOLEAN sxPendingInDx = (ctx->SxVerifyPending && !ctx->D0Powered) ? TRUE : FALSE;
                    BOOLEAN hostEventSynced = (ctx->TogglePending &&
                                               ctx->ToggleReported &&
                                               ctx->DesiredRole == UrsRoleHost &&
                                               MagiUsbGetLastEventRole(ctx) == UrsRoleHost)
                                                  ? TRUE
                                                  : FALSE;
                    BOOLEAN allowVbusOn     = (!sxPendingInDx &&
                                               (!ctx->TogglePending || hostEventSynced) &&
                                               ctx->DesiredRole == UrsRoleHost)
                                                  ? TRUE
                                                  : FALSE;
                    if (!sxPendingInDx && ctx->CcNeedsRestore && !ctx->HwNeedsRestore && !ctx->HostVbusActive) {
                        magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
                        /* Restore HUSB320 SRC over I2C0-only after an aborted S0 exit once D0
                         * state is known (never overwrites HUSB320 DRP evidence while SxVerifyPending
                         * in Dx before MagiUsbD0Entry probes DWC3/HUSB320). */
                        if (allowVbusOn) {
                            ULONG prevErr = ctx->LastHwError;
                            ctx->I2cQuiesced = FALSE;
                            if (Husb320SetPortRoleLocked(ctx, TRUE)) {
                                ctx->CurrentRole       = UrsRoleHost;
                                ctx->CcNeedsRestore    = FALSE;
                                ctx->I2cQuiesced       = FALSE;
                                ctx->I2cFailCount      = 0u;
                                ctx->I2cBackoffUntilMs = 0ULL;
                                ctx->LastHwError      &= ~(MAGI_HWERR_HUSB320_WRITE | MAGI_HWERR_I2C0_FAULT);
                                MagiUsbMarkDiagDirtyLocked(ctx, TRUE);
                            } else {
                                MagiUsbRecordI2cFaultLocked(ctx, nowMs);
                                if (ctx->LastHwError != prevErr) {
                                    MagiUsbMarkDiagDirtyLocked(ctx, FALSE);
                                }
                            }
                        }
                    } else if (!ctx->HwNeedsRestore) {
                        BOOLEAN allowAutoDrp = (!sxPendingInDx &&
                                                allowVbusOn &&
                                                !ctx->CcNeedsRestore &&
                                                MagiUsbIsUrsEventsArmed(ctx))
                                                   ? TRUE
                                                   : FALSE;
                        BOOLEAN autoToFn     = FALSE;
                        MagiUsbServiceHostVbusLocked(ctx, nowMs, allowVbusOn, allowAutoDrp, &autoToFn);
                        if (autoToFn) {
                            nextRole                = UrsRoleFunction;
                            ctx->DesiredRole        = nextRole;
                            ctx->TogglePending      = TRUE;
                            ctx->ToggleReported     = TRUE;
                            ctx->ToggleWasUserVolUp = FALSE;
                            ctx->ToggleTimestampMs  = nowMs;
                            expectedSeq             = InterlockedIncrement(&ctx->RoleSeq);
                            triggered               = TRUE;
                        }
                    } else if (ctx->HostVbusActive) {
                        magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
                        /* HwNeedsRestore == TRUE while HostVbusActive == TRUE (e.g. D0Exit
                         * VBUS-off failed transiently on I2C0): retry I2C0-only VBUS shutoff
                         * without touching DWC3 MMIO. */
                        ULONG prevErr = ctx->LastHwError;
                        if (MagiUsbQuiesceI2cOnlyLocked(ctx)) {
                            ctx->I2cFailCount      = 0u;
                            ctx->I2cBackoffUntilMs = 0ULL;
                        } else {
                            MagiUsbRecordI2cFaultLocked(ctx, nowMs);
                        }
                        if (ctx->LastHwError != prevErr) {
                            MagiUsbMarkDiagDirtyLocked(ctx, FALSE);
                        }
                    } else {
                        magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
                    }
                } else if (ctx->ReportedRole == UrsRoleFunction &&
                           ctx->CcNeedsRestore &&
                           !ctx->HwNeedsRestore &&
                           !(ctx->SxVerifyPending && !ctx->D0Powered)) {
                    magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
                    /* Retry HUSB320 SNK restore in Function mode over I2C0-only (never touches
                     * DWC3) if D0Entry hit a transient I2C fault while verifying/parking CC.
                     * When own OTG boost was never active (!HostVbusActive), skip the 650 ms
                     * tSafe0V wait so plugged-in PC 5V VBUS does not stall PollTimer/HwLock. */
                    ULONG   prevErr = ctx->LastHwError;
                    BOOLEAN ok;
                    if (ctx->HostVbusActive) {
                        ok = MagiUsbQuiesceI2cOnlyLocked(ctx);
                    } else {
                        BOOLEAN vbusOff = Rk817SetOtgVbusLocked(ctx, FALSE);
                        BOOLEAN snkOk   = vbusOff ? Husb320SetPortRoleLocked(ctx, FALSE) : FALSE;
                        ok = (vbusOff && snkOk) ? TRUE : FALSE;
                        if (ok) {
                            ctx->CcNeedsRestore = FALSE;
                            ctx->I2cQuiesced    = TRUE;
                            ctx->LastHwError   &= ~(MAGI_HWERR_HUSB320_WRITE | MAGI_HWERR_I2C0_FAULT | MAGI_HWERR_RK817_WRITE);
                        }
                    }
                    if (ok) {
                        ctx->I2cFailCount      = 0u;
                        ctx->I2cBackoffUntilMs = 0ULL;
                    } else {
                        MagiUsbRecordI2cFaultLocked(ctx, nowMs);
                    }
                    if (ctx->LastHwError != prevErr) {
                        MagiUsbMarkDiagDirtyLocked(ctx, FALSE);
                    }
                } else if (ctx->ReportedRole == UrsRoleFunction &&
                           !ctx->CcNeedsRestore &&
                           !ctx->HwNeedsRestore &&
                           !(ctx->SxVerifyPending && !ctx->D0Powered) &&
                           !ctx->TogglePending &&
                           ctx->DesiredRole == UrsRoleFunction &&
                           MagiUsbIsUrsEventsArmed(ctx)) {
                    UCHAR pmicSt  = 0u;
                    ULONG prevErr = ctx->LastHwError;
                    if (Rk817ReadSysStsRetryLocked(ctx, &pmicSt)) {
                        BOOLEAN extVbus = ((pmicSt & MAGI_RK817_SYS_STS_PLUG_IN) != 0u) ? TRUE : FALSE;
                        magi_usb_role_t autoNext = magi_usb_autodrp_update(
                            &ctx->AutoDrp, MAGI_USB_ROLE_FUNCTION, false, extVbus ? true : false);
                        ctx->I2cFailCount      = 0u;
                        ctx->I2cBackoffUntilMs = 0ULL;
                        ctx->LastHwError      &= ~MAGI_HWERR_I2C0_FAULT;
                        if (autoNext == MAGI_USB_ROLE_HOST) {
                            nextRole                = UrsRoleHost;
                            ctx->DesiredRole        = nextRole;
                            ctx->TogglePending      = TRUE;
                            ctx->ToggleReported     = TRUE;
                            ctx->ToggleWasUserVolUp = FALSE;
                            ctx->ToggleTimestampMs  = nowMs;
                            expectedSeq             = InterlockedIncrement(&ctx->RoleSeq);
                            triggered               = TRUE;
                        }
                    } else {
                        magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
                        MagiUsbRecordI2cFaultLocked(ctx, nowMs);
                    }
                    if (ctx->LastHwError != prevErr) {
                        MagiUsbMarkDiagDirtyLocked(ctx, FALSE);
                    }
                } else if (ctx->ReportedRole == UrsRoleFunction) {
                    magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
                } else if (ctx->D0Powered && ctx->ReportedRole == UrsRoleNone && !ctx->HwQuiesced) {
                    /* Retry quiesce in D0 if an earlier EvtUrsSetRole failed mid-transition
                     * so 5V VBUS cannot remain energized with no active child PDO. */
                    ULONG    prevErr = ctx->LastHwError;
                    NTSTATUS qSt     = MagiUsbQuiesceHardwareLocked(ctx);
                    if (NT_SUCCESS(qSt)) {
                        ctx->CurrentRole       = UrsRoleNone;
                        ctx->HwNeedsRestore    = FALSE;
                        ctx->CcNeedsRestore    = FALSE;
                        ctx->I2cFailCount      = 0u;
                        ctx->I2cBackoffUntilMs = 0ULL;
                        MagiUsbMarkDiagDirtyLocked(ctx, TRUE);
                    } else {
                        MagiUsbRecordI2cFaultLocked(ctx, nowMs);
                        if (ctx->LastHwError != prevErr) {
                            MagiUsbMarkDiagDirtyLocked(ctx, FALSE);
                        }
                    }
                } else if (!ctx->D0Powered &&
                           (ctx->HostVbusActive ||
                            (ctx->ReportedRole == UrsRoleNone && !ctx->HwQuiesced && !ctx->I2cQuiesced))) {
                    /* Retry I2C0-only VBUS shutoff / SNK park in S0 runtime-idle Dx without
                     * touching DWC3 MMIO if an earlier D0Exit or SetRole I2C write failed. */
                    ULONG prevErr = ctx->LastHwError;
                    if (MagiUsbQuiesceI2cOnlyLocked(ctx)) {
                        ctx->I2cFailCount      = 0u;
                        ctx->I2cBackoffUntilMs = 0ULL;
                    } else {
                        MagiUsbRecordI2cFaultLocked(ctx, nowMs);
                    }
                    if (ctx->LastHwError != prevErr) {
                        MagiUsbMarkDiagDirtyLocked(ctx, FALSE);
                    }
                }
            }
        }

        /* Retry asynchronous D0 wake-verify if SxVerifyPending remained set in Dx (e.g. if an
         * earlier WdfDeviceStopIdle(FALSE) failed transiently before KMDF exited Sx). */
        if (ctx->SxVerifyPending &&
            !ctx->D0Powered &&
            ctx->WakeStopIdleRefs == 0u &&
            (ctx->WakeRetryAfterMs == 0ULL || nowMs >= ctx->WakeRetryAfterMs)) {
            ctx->WakeRetryAfterMs = nowMs + MAGI_WAKE_RETRY_MS;
            scheduleWake          = TRUE;
        }

        /* Schedule asynchronous registry diagnostic flush only while in active S0 D0,
         * honoring exponential backoff after persistent registry failures. */
        if (ctx->D0Powered && ctx->DiagDirty && !MagiUsbIsLeavingS0(ctx) &&
            (ctx->DiagBackoffUntilMs == 0ULL || nowMs >= ctx->DiagBackoffUntilMs)) {
            flushDiag = TRUE;
        }
    }
    WdfWaitLockRelease(ctx->HwLock);

    /* Never hold HwLock across UrsReportHardwareEvent, and never run synchronous registry I/O
     * inside PollTimer (so WdfTimerStop(TRUE) in D0Exit never blocks on DiagLock/storage). */
    if (triggered) {
        if (!MagiUsbReportEventIfCurrent(ctx, MagiUsbRoleToHwEvent(nextRole), expectedSeq)) {
            WdfWaitLockAcquire(ctx->HwLock, NULL);
            if (ctx->TogglePending &&
                InterlockedCompareExchange(&ctx->RoleSeq, 0, 0) == expectedSeq) {
                ctx->ToggleReported = FALSE;
            }
            WdfWaitLockRelease(ctx->HwLock);
        }
    }
    if (scheduleWake) {
        MagiUsbScheduleDxWakeVerify(ctx);
    }
    if (flushDiag) {
        MagiUsbScheduleDiagFlush(ctx);
    }

    if (ctx->PollLock) {
        WdfWaitLockAcquire(ctx->PollLock, NULL);
        if (MagiUsbIsPollAllowed(ctx) && !MagiUsbIsLeavingS0(ctx) && ctx->PollTimer) {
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
    if (Ctx->UsbPhyGrfBase) {
        MmUnmapIoSpace((PVOID)Ctx->UsbPhyGrfBase, MAGI_USBPHY_GRF_LEN);
        Ctx->UsbPhyGrfBase = NULL;
    }
    Ctx->I2c0Ready   = FALSE;
    Ctx->SaradcReady = FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID MagiUsbStopS0PollTimer(_Inout_ PMAGI_USBROLE_DEV_CTX Ctx, _In_ BOOLEAN ClearS0Eligible)
{
    if (Ctx->PollLock) {
        WdfWaitLockAcquire(Ctx->PollLock, NULL);
        if (ClearS0Eligible) {
            InterlockedExchange(&Ctx->D0Active, 0);
            InterlockedExchange(&Ctx->S0TimerEligible, 0);
        }
        InterlockedExchange(&Ctx->UrsEventsArmed, 0);
        InterlockedExchange(&Ctx->PollAllowed, 0);
        if (Ctx->PollTimer) {
            (VOID)WdfTimerStop(Ctx->PollTimer, FALSE);
        }
        WdfWaitLockRelease(Ctx->PollLock);
    } else {
        if (ClearS0Eligible) {
            InterlockedExchange(&Ctx->D0Active, 0);
            InterlockedExchange(&Ctx->S0TimerEligible, 0);
        }
        InterlockedExchange(&Ctx->UrsEventsArmed, 0);
        InterlockedExchange(&Ctx->PollAllowed, 0);
    }

    /* Barrier against any in-flight MagiUsbReportEventIfCurrent before draining the timer callback. */
    if (Ctx->UrsEventLock) {
        WdfWaitLockAcquire(Ctx->UrsEventLock, NULL);
        WdfWaitLockRelease(Ctx->UrsEventLock);
    }

    if (Ctx->PollTimer) {
        (VOID)WdfTimerStop(Ctx->PollTimer, TRUE);
    }

    /* Close race where PowerCallback(Arg2 == 1) re-armed PollAllowed and started PollTimer
     * between releasing PollLock above and WdfTimerStop(TRUE) cancelling it. */
    if (!ClearS0Eligible && Ctx->PollLock) {
        WdfWaitLockAcquire(Ctx->PollLock, NULL);
        if (ReadAcquire(&Ctx->D0ExitInProgress) == 0 &&
            MagiUsbIsPollAllowed(Ctx) && !MagiUsbIsLeavingS0(Ctx) && Ctx->PollTimer) {
            (VOID)WdfTimerStart(Ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(MAGI_USBROLE_POLL_MS));
        }
        WdfWaitLockRelease(Ctx->PollLock);
    }
}

_Use_decl_annotations_
static NTSTATUS MagiUsbPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(Device);
    PHYSICAL_ADDRESS      phys;
    volatile UCHAR *      dwc3Base = NULL;
    volatile UCHAR *      i2c0Base = NULL;
    volatile UCHAR *      saradcBase = NULL;
    volatile UCHAR *      periCruBase = NULL;
    volatile UCHAR *      usbPhyGrfBase = NULL;
    PCALLBACK_OBJECT      cbObj = NULL;
    PVOID                 cbReg = NULL;
    OBJECT_ATTRIBUTES     cbOa;
    UNICODE_STRING        cbName;
    NTSTATUS              status;

    {
        ULONG     rawCount      = WdfCmResourceListGetCount(ResourcesRaw);
        ULONG     transCount    = WdfCmResourceListGetCount(ResourcesTranslated);
        ULONG     resIdx;
        BOOLEAN   foundDwc3Mem  = FALSE;
        ULONGLONG dwc3TransAddr = 0ULL;

        if (rawCount != transCount) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
        for (resIdx = 0u; resIdx < rawCount; resIdx++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDesc   = WdfCmResourceListGetDescriptor(ResourcesRaw, resIdx);
            PCM_PARTIAL_RESOURCE_DESCRIPTOR transDesc = WdfCmResourceListGetDescriptor(ResourcesTranslated, resIdx);
            ULONGLONG                       rawAddr   = 0ULL;
            ULONGLONG                       transAddr = 0ULL;
            ULONGLONG                       rawLen;
            ULONGLONG                       transLen;
            ULONGLONG                       off;

            if (!rawDesc || !transDesc) {
                continue;
            }
            if ((rawDesc->Type != CmResourceTypeMemory &&
                 rawDesc->Type != CmResourceTypeMemoryLarge) ||
                (transDesc->Type != CmResourceTypeMemory &&
                 transDesc->Type != CmResourceTypeMemoryLarge)) {
                continue;
            }

            rawLen   = RtlCmDecodeMemIoResource(rawDesc, &rawAddr);
            transLen = RtlCmDecodeMemIoResource(transDesc, &transAddr);
            if (rawLen < MAGI_DWC3_GLOBAL_LEN || rawLen != transLen) {
                continue;
            }

            if (rawAddr > MAGI_DWC3_GLOBAL_PHYS) {
                continue;
            }
            off = MAGI_DWC3_GLOBAL_PHYS - rawAddr;
            if (off > (rawLen - MAGI_DWC3_GLOBAL_LEN) ||
                transAddr > (MAXULONGLONG - off) ||
                (transAddr + off) > ((ULONGLONG)MAXLONGLONG - MAGI_DWC3_GLOBAL_LEN)) {
                continue;
            }
            if (((transAddr + off) & (PAGE_SIZE - 1ULL)) != 0ULL) {
                continue;
            }

            dwc3TransAddr = transAddr + off;
            foundDwc3Mem  = TRUE;
            break;
        }
        if (!foundDwc3Mem) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
        phys.QuadPart = (LONGLONG)dwc3TransAddr;
    }

    dwc3Base = (volatile UCHAR *)MmMapIoSpaceEx(
        phys, MAGI_DWC3_GLOBAL_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!dwc3Base) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    phys.QuadPart = (LONGLONG)MAGI_I2C0_PHYS;
    i2c0Base = (volatile UCHAR *)MmMapIoSpaceEx(
        phys, MAGI_I2C0_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!i2c0Base) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    phys.QuadPart = (LONGLONG)MAGI_SARADC_PHYS;
    saradcBase = (volatile UCHAR *)MmMapIoSpaceEx(
        phys, MAGI_SARADC_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!saradcBase) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    /* PERI_CRU (0xFF130000) is shared with MMC0 using matching PAGE_NOCACHE (Device-nGnRnE)
     * attributes; magiusbrole writes only hardware-atomic HIWORD_UPDATE registers for SARADC
     * (0x01B8 clock and 0x0440 bit 4 reset), never touching any MMC0 clock or reset bits. */
    phys.QuadPart = (LONGLONG)MAGI_PERI_CRU_PHYS;
    periCruBase = (volatile UCHAR *)MmMapIoSpaceEx(
        phys, MAGI_PERI_CRU_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!periCruBase) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    phys.QuadPart = (LONGLONG)MAGI_USBPHY_GRF_PHYS;
    usbPhyGrfBase = (volatile UCHAR *)MmMapIoSpaceEx(
        phys, MAGI_USBPHY_GRF_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!usbPhyGrfBase) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    /* Publish MMIO bases under HwLock BEFORE registering \Callback\PowerState. */
    WdfWaitLockAcquire(ctx->HwLock, NULL);
    ctx->Dwc3GlobalBase         = dwc3Base;
    ctx->I2c0Base               = i2c0Base;
    ctx->SaradcBase             = saradcBase;
    ctx->PeriCruBase            = periCruBase;
    ctx->UsbPhyGrfBase          = usbPhyGrfBase;
    ctx->I2c0Ready              = FALSE;
    ctx->SaradcReady            = FALSE;
    ctx->D0Powered              = FALSE;
    ctx->InD3Final              = TRUE;
    InterlockedExchange(&ctx->SystemLeavingS0, 0);
    InterlockedExchange(&ctx->D0ExitInProgress, 0);
    InterlockedExchange(&ctx->D0Active, 0);
    InterlockedExchange(&ctx->S0TimerEligible, 0);
    InterlockedExchange(&ctx->UrsEventsArmed, 0);
    InterlockedExchange(&ctx->PollAllowed, 0);
    ctx->PowerReturnDeferred    = FALSE;
    ctx->HostVbusActive           = FALSE;
    ctx->HostVbusDischargeUntilMs = 0ULL;
    ctx->ToggleWasUserVolUp       = FALSE;
    ctx->PrevAutoDrpUserOverride  = FALSE;
    ctx->I2cQuiesced            = FALSE;
    ctx->VbusPollDiv            = 0u;
    ctx->I2cFailCount           = 0u;
    ctx->I2cBackoffUntilMs      = 0ULL;
    ctx->WakeRetryAfterMs       = 0ULL;
    ctx->HwQuiesced             = FALSE;
    ctx->HwNeedsRestore         = TRUE;
    ctx->CcNeedsRestore         = FALSE;
    ctx->SxVerifyPending        = FALSE;
    ctx->WakeStopIdleRefs       = 0u;
    ctx->HasReportedInitialRole = FALSE;
    ctx->TogglePending          = FALSE;
    ctx->ToggleReported         = FALSE;
    ctx->CurrentRole            = UrsRoleNone;
    ctx->ReportedRole           = UrsRoleNone;
    InterlockedExchange(&ctx->LastEventRole, (LONG)UrsRoleNone);
    ctx->SaradcFailCount        = 0u;
    ctx->SaradcBackoffUntilMs   = 0ULL;
    ctx->DiagFailCount          = 0u;
    ctx->DiagBackoffUntilMs     = 0ULL;
    magi_volup_detector_init(&ctx->VolUpDetector);
    magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
    WdfWaitLockRelease(ctx->HwLock);

    /* Register \Callback\PowerState strictly for the PrepareHardware..ReleaseHardware window
     * so HwLock (a child of WDFDEVICE) and MMIO mappings always outlive the callback. */
    RtlInitUnicodeString(&cbName, L"\\Callback\\PowerState");
    InitializeObjectAttributes(&cbOa, &cbName, OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ExCreateCallback(&cbObj, &cbOa, FALSE, TRUE);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockAcquire(ctx->HwLock, NULL);
        MagiUsbCleanupMmio(ctx);
        WdfWaitLockRelease(ctx->HwLock);
        return status;
    }
    cbReg = ExRegisterCallback(cbObj, MagiUsbSystemPowerCallback, ctx);
    if (!cbReg) {
        ObDereferenceObject(cbObj);
        WdfWaitLockAcquire(ctx->HwLock, NULL);
        MagiUsbCleanupMmio(ctx);
        WdfWaitLockRelease(ctx->HwLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ctx->PowerCbObj = cbObj;
    ctx->PowerCbReg = cbReg;

    /* Per URS DDI contract, UrsSetHardwareEventSupport is called in PrepareHardware. */
    UrsSetHardwareEventSupport(Device, TRUE);
    return STATUS_SUCCESS;

fail:
    if (usbPhyGrfBase) {
        MmUnmapIoSpace((PVOID)usbPhyGrfBase, MAGI_USBPHY_GRF_LEN);
    }
    if (periCruBase) {
        MmUnmapIoSpace((PVOID)periCruBase, MAGI_PERI_CRU_LEN);
    }
    if (saradcBase) {
        MmUnmapIoSpace((PVOID)saradcBase, MAGI_SARADC_LEN);
    }
    if (i2c0Base) {
        MmUnmapIoSpace((PVOID)i2c0Base, MAGI_I2C0_LEN);
    }
    if (dwc3Base) {
        MmUnmapIoSpace((PVOID)dwc3Base, MAGI_DWC3_GLOBAL_LEN);
    }
    return status;
}

_Use_decl_annotations_
static NTSTATUS MagiUsbReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (ctx) {
        /* 1. Unregister \Callback\PowerState synchronously FIRST so PowerCb can never
         *    restart PollTimer or touch MMIO after teardown begins. */
        if (ctx->PowerCbReg) {
            ExUnregisterCallback(ctx->PowerCbReg);
            ctx->PowerCbReg = NULL;
        }
        if (ctx->PowerCbObj) {
            ObDereferenceObject(ctx->PowerCbObj);
            ctx->PowerCbObj = NULL;
        }

        /* 2. Stop S0 PollTimer and drain any in-flight callback BEFORE unmapping MMIO. */
        MagiUsbStopS0PollTimer(ctx, TRUE);

        /* 3. Ensure cold-socket I2C0-only VBUS/CC quiesce before unmapping MMIO (handles
         *    device remove/stop/disable directly from S0 runtime-idle Dx or failed D0Exit
         *    without touching DWC3 MMIO). */
        if (ctx->HwLock) {
            WdfWaitLockAcquire(ctx->HwLock, NULL);
            if ((!ctx->HwQuiesced ||
                 ctx->HostVbusActive ||
                 ctx->CurrentRole == UrsRoleHost ||
                 ctx->CcNeedsRestore) &&
                ctx->I2c0Base) {
                (VOID)MagiUsbQuiesceI2cOnlyLocked(ctx);
            }
            ctx->D0Powered        = FALSE;
            ctx->InD3Final        = TRUE;
            InterlockedExchange(&ctx->SystemLeavingS0, 0);
            InterlockedExchange(&ctx->D0ExitInProgress, 0);
            ctx->PowerReturnDeferred = FALSE;
            ctx->HostVbusActive   = FALSE;
            ctx->I2cQuiesced      = FALSE;
            ctx->CcNeedsRestore   = FALSE;
            ctx->SxVerifyPending  = FALSE;
            ctx->WakeRetryAfterMs = 0ULL;
            ctx->CurrentRole     = UrsRoleNone;
            ctx->ReportedRole    = UrsRoleNone;
            MagiUsbCleanupMmio(ctx);
            WdfWaitLockRelease(ctx->HwLock);
        } else {
            MagiUsbCleanupMmio(ctx);
        }

        /* 4. Drain any queued work items now that PowerCb is unregistered, PollTimer is stopped,
         *    and InD3Final==TRUE, then release any pending WdfDeviceStopIdle references. */
        if (ctx->WakeWorkItem) {
            WdfWorkItemFlush(ctx->WakeWorkItem);
        }
        if (ctx->DiagWorkItem) {
            WdfWorkItemFlush(ctx->DiagWorkItem);
        }
        {
            ULONG refsToRelease = 0u;
            if (ctx->HwLock) {
                WdfWaitLockAcquire(ctx->HwLock, NULL);
                refsToRelease         = ctx->WakeStopIdleRefs;
                ctx->WakeStopIdleRefs = 0u;
                WdfWaitLockRelease(ctx->HwLock);
            }
            while (refsToRelease > 0u) {
                WdfDeviceResumeIdle(Device);
                refsToRelease--;
            }
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiUsbD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(Device);
    NTSTATUS              hwStatus = STATUS_SUCCESS;
    BOOLEAN               needReport = FALSE;
    BOOLEAN               updateReported = FALSE;
    URS_ROLE              reportRole = UrsRoleHost;
    URS_HARDWARE_EVENT    reportEvent = UrsHardwareEventNone;
    LONG                  expectedSeq = 0;

    if (!ctx || !ctx->HwLock || !ctx->PollLock || !ctx->UrsEventLock) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    WdfWaitLockAcquire(ctx->HwLock, NULL);
    ctx->I2c0Ready            = FALSE;
    ctx->SaradcReady          = FALSE;
    ctx->SaradcFailCount      = 0u;
    ctx->SaradcBackoffUntilMs = 0ULL;
    ctx->I2cFailCount         = 0u;
    ctx->I2cBackoffUntilMs    = 0ULL;
    ctx->WakeRetryAfterMs     = 0ULL;
    ctx->VbusPollDiv          = MAGI_USBROLE_VBUS_POLL_TICKS;
    ctx->D0Powered            = TRUE;
    ctx->InD3Final            = FALSE;
    /* Do NOT clear SystemLeavingS0 here; only \Callback\PowerState(Arg2 == 1) and
     * PrepareHardware/ReleaseHardware clear it so a transient wake during S0 exit cannot
     * re-energize 5V VBUS or bypass isFullQuiesce in D0Exit.
     * Preserve VolUpDetector across pure S0 runtime-idle Dx -> D0 wakes (reset only on
     * cold start / D3Final / S3-S4 resume). */

    if (PreviousState == WdfPowerDeviceD3Final || !ctx->HasReportedInitialRole) {
        /* Cold start / D3Final rebalance: no child PDO is active yet. Honor DesiredRole
         * (default UrsRoleHost in DeviceAdd; preserved across D3Final rebalance/S4 and never
         * stranded in UrsRoleNone) and program hardware directly before reporting the matching
         * OTG ID-pin event because UrsCx with UrsSetHardwareEventSupport(TRUE) starts the
         * initial child without calling EvtUrsSetRole first. If SystemLeavingS0 is latched,
         * hold HUSB320 in SNK until S0 return. */
        URS_ROLE initRole;
        BOOLEAN  alreadyDischarged = FALSE;
        magi_volup_detector_init(&ctx->VolUpDetector);
        magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
        ctx->HostVbusDischargeUntilMs = 0ULL;
        if (!ctx->AutoDrp.user_override) {
            BOOLEAN extVbus = FALSE;
            if (ctx->I2c0Base) {
                /* Ensure own RK817 OTG boost is OFF and discharged before probing SYS_STS.PLUG_IN
                 * so leftover firmware boost can never masquerade as external PC 5V VBUS. */
                if (Rk817SetOtgVbusLocked(ctx, FALSE)) {
                    UCHAR pmicSt = 0u;
                    ctx->HostVbusActive = FALSE;
                    MagiUsbWaitVbusDischargeForSinkLocked(ctx);
                    alreadyDischarged   = TRUE;
                    if (Rk817ReadSysStsRetryLocked(ctx, &pmicSt)) {
                        extVbus = ((pmicSt & MAGI_RK817_SYS_STS_PLUG_IN) != 0u) ? TRUE : FALSE;
                    }
                }
            }
            initRole = (magi_usb_initial_role(extVbus ? true : false) == MAGI_USB_ROLE_FUNCTION)
                           ? UrsRoleFunction
                           : UrsRoleHost;
        } else {
            initRole = (ctx->DesiredRole == UrsRoleFunction) ? UrsRoleFunction : UrsRoleHost;
        }
        ctx->DesiredRole  = initRole;
        ctx->LastHwError &= ~MAGI_HWERR_ROLE_MASK;
        if (initRole == UrsRoleHost && MagiUsbIsLeavingS0(ctx)) {
            hwStatus = MagiUsbApplySafeHostNoVbusLocked(ctx, alreadyDischarged);
            if (NT_SUCCESS(hwStatus)) {
                ctx->CurrentRole            = UrsRoleNone;
                ctx->HwNeedsRestore         = FALSE;
                ctx->CcNeedsRestore         = TRUE;
                ctx->HasReportedInitialRole = TRUE;
                ctx->TogglePending          = FALSE;
                ctx->ToggleReported         = FALSE;
                ctx->ToggleWasUserVolUp     = FALSE;
                expectedSeq                 = InterlockedIncrement(&ctx->RoleSeq);
                reportRole                  = UrsRoleHost;
                reportEvent                 = MagiUsbRoleToHwEvent(UrsRoleHost);
                needReport                  = TRUE;
                updateReported              = TRUE;
            } else {
                ctx->CurrentRole    = UrsRoleNone;
                ctx->HwQuiesced     = FALSE;
                ctx->HwNeedsRestore = TRUE;
                ctx->D0Powered      = FALSE;
                if (PreviousState == WdfPowerDeviceD3Final) {
                    ctx->InD3Final = TRUE;
                }
            }
        } else {
            hwStatus = MagiUsbApplyRoleHardwareLocked(ctx, initRole, alreadyDischarged);
            if (NT_SUCCESS(hwStatus)) {
                ctx->CurrentRole            = initRole;
                ctx->HwNeedsRestore         = FALSE;
                ctx->CcNeedsRestore         = FALSE;
                ctx->HasReportedInitialRole = TRUE;
                ctx->TogglePending          = FALSE;
                ctx->ToggleReported         = FALSE;
                ctx->ToggleWasUserVolUp     = FALSE;
                expectedSeq                 = InterlockedIncrement(&ctx->RoleSeq);
                reportRole                  = initRole;
                reportEvent                 = MagiUsbRoleToHwEvent(initRole);
                needReport                  = TRUE;
                updateReported              = TRUE;
            } else {
                ctx->CurrentRole    = UrsRoleNone;
                ctx->HwQuiesced     = FALSE;
                ctx->HwNeedsRestore = TRUE;
                ctx->D0Powered      = FALSE;
                if (PreviousState == WdfPowerDeviceD3Final) {
                    ctx->InD3Final = TRUE;
                }
            }
        }
    } else {
        /* Dx resume (runtime idle D1/D2/D3 or S3/S4 sleep/hibernate resume):
         * - Detect silicon power loss across S3/S4 from runtime-idle Dx by verifying
         *   DWC3 GCTL.PRTCAPDIR (safe here because USB0 is in D0).
         * - On pure runtime idle (HwNeedsRestore == FALSE and DWC3 PRTCAPDIR intact),
         *   never touch DWC3 registers (preserving live USBXHCI/ufxsynopsys state); only
         *   restore HUSB320 SRC over I2C0 if CcNeedsRestore was set by an aborted S0 exit.
         * - On S3/S4 resume (HwNeedsRestore == TRUE or DWC3 reset), restore hardware strictly
         *   to the still-attached child PDO role (ReportedRole), holding HUSB320 in SNK if
         *   SystemLeavingS0 is latched or a toggle away from Host is pending. */
        if (ctx->ReportedRole == UrsRoleHost || ctx->ReportedRole == UrsRoleFunction) {
            BOOLEAN dwc3Reset = FALSE;
            if (!ctx->HwNeedsRestore && ctx->SxVerifyPending && ctx->Dwc3GlobalBase) {
                ULONG gctl = READ_REGISTER_ULONG((volatile ULONG *)(ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GCTL));
                ULONG prtCap = (gctl & MAGI_DWC3_GCTL_PRTCAP_MASK) >> MAGI_DWC3_GCTL_PRTCAP_SHIFT;
                ULONG wantCap = (ctx->ReportedRole == UrsRoleHost)
                                    ? MAGI_DWC3_GCTL_PRTCAP_HOST
                                    : MAGI_DWC3_GCTL_PRTCAP_DEVICE;
                if (gctl == 0xFFFFFFFFu || prtCap != wantCap ||
                    (gctl & MAGI_DWC3_GCTL_CORESOFTRESET) != 0u) {
                    dwc3Reset = TRUE;
                } else {
                    ULONG phyCfg = READ_REGISTER_ULONG(
                        (volatile ULONG *)(ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB2PHYCFG0));
                    ULONG pipeCtl = READ_REGISTER_ULONG(
                        (volatile ULONG *)(ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GUSB3PIPECTL0));
                    ULONG gfladj = READ_REGISTER_ULONG(
                        (volatile ULONG *)(ctx->Dwc3GlobalBase + MAGI_DWC3_OFF_GFLADJ));
                    if (phyCfg == 0xFFFFFFFFu || pipeCtl == 0xFFFFFFFFu || gfladj == 0xFFFFFFFFu ||
                        (phyCfg & MAGI_DWC3_GUSB2PHYCFG_PHYSOFTRST) != 0u ||
                        (pipeCtl & MAGI_DWC3_GUSB3PIPECTL_PHYSOFTRST) != 0u ||
                        (gfladj & (MAGI_DWC3_GFLADJ_30MHZ_SDBND_SEL | MAGI_DWC3_GFLADJ_30MHZ_MASK)) !=
                            (MAGI_DWC3_GFLADJ_30MHZ_SDBND_SEL | MAGI_DWC3_GFLADJ_30MHZ_DEFAULT)) {
                        dwc3Reset = TRUE;
                    } else if (ctx->ReportedRole == UrsRoleHost &&
                               ((phyCfg & (MAGI_DWC3_GUSB2PHYCFG_SUSPHY | MAGI_DWC3_GUSB2PHYCFG_ENBLSLPM)) != 0u ||
                                (pipeCtl & MAGI_DWC3_GUSB3PIPECTL_SUSPHY) != 0u)) {
                        /* Only check SUSPHY/ENBLSLPM in Host mode: in Function mode inbox
                         * ufxsynopsys.sys legitimately sets SUSPHY/ENBLSLPM across runtime Dx,
                         * so treating those bits as reset would wipe a live event ring on aborted Sx. */
                        dwc3Reset = TRUE;
                    }

                    if (!dwc3Reset) {
                        if (!ctx->UsbPhyGrfBase) {
                            dwc3Reset = TRUE;
                        } else {
                            ULONG con0 = READ_REGISTER_ULONG(
                                (volatile ULONG *)(ctx->UsbPhyGrfBase + RK3562_USB2PHY_CON0_OTG_SUS));
                            ULONG con2 = READ_REGISTER_ULONG(
                                (volatile ULONG *)(ctx->UsbPhyGrfBase + RK3562_USB2PHY_CON2_CLKOUT));
                            if (con0 == 0xFFFFFFFFu || con2 == 0xFFFFFFFFu ||
                                (con0 & RK3562_USB2PHY_OTG_SUS_MASK) != 0u ||
                                (con2 & RK3562_USB2PHY_CLKOUT_MASK) != 0u) {
                                dwc3Reset = TRUE;
                            }
                        }
                    }
                }
            }

            if (ctx->HwNeedsRestore || dwc3Reset || ctx->SxVerifyPending) {
                magi_volup_detector_init(&ctx->VolUpDetector);
                magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
                ctx->HostVbusDischargeUntilMs = 0ULL;
            }

            if (ctx->HwNeedsRestore || dwc3Reset || (ctx->SxVerifyPending && ctx->HostVbusActive)) {
                ctx->LastHwError &= ~MAGI_HWERR_ROLE_MASK;
                if (ctx->ReportedRole == UrsRoleHost &&
                    (MagiUsbIsLeavingS0(ctx) ||
                     (ctx->TogglePending && ctx->DesiredRole != UrsRoleHost))) {
                    hwStatus = MagiUsbApplySafeHostNoVbusLocked(ctx, FALSE);
                    if (NT_SUCCESS(hwStatus)) {
                        ctx->CurrentRole    = UrsRoleNone;
                        ctx->HwNeedsRestore = FALSE;
                        ctx->CcNeedsRestore = TRUE;
                    } else {
                        ctx->CurrentRole    = UrsRoleNone;
                        ctx->HwQuiesced     = FALSE;
                        ctx->HwNeedsRestore = TRUE;
                        ctx->D0Powered      = FALSE;
                    }
                } else {
                    hwStatus = MagiUsbApplyRoleHardwareLocked(ctx, ctx->ReportedRole, FALSE);
                    if (NT_SUCCESS(hwStatus)) {
                        ctx->CurrentRole    = ctx->ReportedRole;
                        ctx->HwNeedsRestore = FALSE;
                        ctx->CcNeedsRestore = FALSE;
                    } else {
                        ctx->CurrentRole    = UrsRoleNone;
                        ctx->HwQuiesced     = FALSE;
                        ctx->HwNeedsRestore = TRUE;
                        ctx->D0Powered      = FALSE;
                    }
                }
            } else if (ctx->ReportedRole == UrsRoleHost) {
                /* DWC3 intact: restore HUSB320 SRC over I2C0-only if CcNeedsRestore was set
                 * or if HUSB320 PORTROLE/CONTROL/CONTROL1 drifted across Sx (only while SxVerifyPending and
                 * !HostVbusActive, never dropping live VBUS or touching DWC3). Latch
                 * CcNeedsRestore on write failure or S0-exit/toggle suppression so PollTimer
                 * retries once allowed. */
                if (!ctx->HostVbusActive && ctx->I2c0Base) {
                    if (!MagiUsbIsLeavingS0(ctx) &&
                        !(ctx->TogglePending && ctx->DesiredRole != UrsRoleHost)) {
                        BOOLEAN needSrcWrite = ctx->CcNeedsRestore;
                        if (!needSrcWrite && ctx->SxVerifyPending) {
                            if (!Husb320VerifyConfigLocked(ctx, TRUE)) {
                                needSrcWrite = TRUE;
                            }
                        }
                        if (needSrcWrite) {
                            ctx->I2cQuiesced = FALSE;
                            if (Husb320SetPortRoleLocked(ctx, TRUE)) {
                                ctx->CurrentRole    = UrsRoleHost;
                                ctx->CcNeedsRestore = FALSE;
                                ctx->I2cQuiesced    = FALSE;
                                ctx->LastHwError   &= ~(MAGI_HWERR_HUSB320_WRITE | MAGI_HWERR_I2C0_FAULT);
                            } else {
                                ctx->CcNeedsRestore = TRUE;
                            }
                        }
                    } else if (ctx->SxVerifyPending) {
                        ctx->CcNeedsRestore = TRUE;
                    }
                }
            } else if ((ctx->SxVerifyPending || ctx->CcNeedsRestore) && ctx->I2c0Base) {
                /* Function mode with DWC3 intact after Sx: verify HUSB320 PORTROLE did not
                 * power-cycle back to DRP or drift TRY bits, re-parking in SNK over I2C0
                 * without halting DWC3; latch CcNeedsRestore on transient I2C failure. */
                BOOLEAN needSnkWrite = ctx->CcNeedsRestore;
                if (!needSnkWrite && !Husb320VerifyConfigLocked(ctx, FALSE)) {
                    needSnkWrite = TRUE;
                }
                if (needSnkWrite) {
                    BOOLEAN vbusOff = Rk817SetOtgVbusLocked(ctx, FALSE);
                    BOOLEAN snkOk   = vbusOff ? Husb320SetPortRoleLocked(ctx, FALSE) : FALSE;
                    if (vbusOff && snkOk) {
                        ctx->CcNeedsRestore = FALSE;
                        ctx->I2cQuiesced    = TRUE;
                        ctx->LastHwError   &= ~(MAGI_HWERR_HUSB320_WRITE | MAGI_HWERR_I2C0_FAULT | MAGI_HWERR_RK817_WRITE);
                    } else {
                        ctx->CcNeedsRestore = TRUE;
                        ctx->I2cQuiesced    = FALSE;
                    }
                }
            }
        } else if (ctx->HwNeedsRestore || !ctx->HwQuiesced || ctx->SxVerifyPending) {
            /* Returning with ReportedRole == UrsRoleNone and unquiesced/unknown silicon (or
             * after S3/S4 SxVerifyPending): explicitly quiesce to UrsRoleNone so VBUS cannot
             * remain energized and HUSB320/DWC3 are verified in cold-socket/halted state. */
            magi_volup_detector_init(&ctx->VolUpDetector);
            magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
            ctx->HostVbusDischargeUntilMs = 0ULL;
            ctx->LastHwError &= ~MAGI_HWERR_ROLE_MASK;
            hwStatus          = MagiUsbApplyRoleHardwareLocked(ctx, UrsRoleNone, FALSE);
            if (NT_SUCCESS(hwStatus)) {
                ctx->CurrentRole    = UrsRoleNone;
                ctx->HwNeedsRestore = FALSE;
                ctx->CcNeedsRestore = FALSE;
            } else {
                ctx->CurrentRole    = UrsRoleNone;
                ctx->HwQuiesced     = FALSE;
                ctx->HwNeedsRestore = TRUE;
                ctx->D0Powered      = FALSE;
            }
        }

        if (NT_SUCCESS(hwStatus) &&
            !MagiUsbIsLeavingS0(ctx) &&
            ctx->TogglePending &&
            !ctx->ToggleReported &&
            (ctx->DesiredRole == UrsRoleHost || ctx->DesiredRole == UrsRoleFunction) &&
            (ctx->DesiredRole != MagiUsbGetLastEventRole(ctx) ||
             ctx->DesiredRole != ctx->ReportedRole)) {
            ctx->ToggleReported    = TRUE; /* Claimed before release; reverted if delivery is skipped. */
            ctx->ToggleTimestampMs = MagiUsbNowMs();
            expectedSeq            = InterlockedIncrement(&ctx->RoleSeq);
            reportRole             = ctx->DesiredRole;
            reportEvent            = MagiUsbRoleToHwEvent(reportRole);
            needReport             = TRUE;
            updateReported         = FALSE; /* EvtUrsSetRole updates ReportedRole once UrsCx switches. */
        }
    }
    /* Clear SxVerifyPending now that DWC3/HUSB320 have been verified/restored in D0, and
     * harvest any pending WdfDeviceStopIdle references to release outside HwLock. */
    {
        ULONG refsToRelease = 0u;
        if (NT_SUCCESS(hwStatus)) {
            ctx->SxVerifyPending = FALSE;
        }
        refsToRelease         = ctx->WakeStopIdleRefs;
        ctx->WakeStopIdleRefs = 0u;
        /* Never perform synchronous registry writes inside D0Entry (avoids S3/S4/boot storage deadlock);
         * mark dirty so the first active D0 PollTimer tick schedules DiagWorkItem cleanly. */
        MagiUsbMarkDiagDirtyLocked(ctx, TRUE);
        WdfWaitLockRelease(ctx->HwLock);

        while (refsToRelease > 0u) {
            WdfDeviceResumeIdle(Device);
            refsToRelease--;
        }
    }

    if (!NT_SUCCESS(hwStatus)) {
        MagiUsbStopS0PollTimer(ctx, TRUE);
        return hwStatus;
    }

    /* Report initial/pending hardware event BEFORE enabling PollTimer to prevent event ordering
     * inversion, verifying RoleSeq under UrsEventLock so a concurrent EvtUrsSetRole is never overtaken.
     * Never report pending Vol-Up toggles (!updateReported) while SystemLeavingS0 is latched. */
    if (needReport) {
        BOOLEAN sent = FALSE;
        WdfWaitLockAcquire(ctx->UrsEventLock, NULL);
        if (InterlockedCompareExchange(&ctx->RoleSeq, 0, 0) == expectedSeq &&
            (updateReported || !MagiUsbIsLeavingS0(ctx))) {
            UrsReportHardwareEvent(Device, reportEvent);
            InterlockedExchange(&ctx->LastEventRole, (LONG)MagiUsbHwEventToRole(reportEvent));
            sent = TRUE;
        }
        WdfWaitLockRelease(ctx->UrsEventLock);

        if (sent && updateReported) {
            WdfWaitLockAcquire(ctx->HwLock, NULL);
            if (ctx->D0Powered &&
                InterlockedCompareExchange(&ctx->RoleSeq, 0, 0) == expectedSeq &&
                !ctx->TogglePending) {
                ctx->ReportedRole = reportRole;
            }
            WdfWaitLockRelease(ctx->HwLock);
        } else if (!sent && !updateReported) {
            WdfWaitLockAcquire(ctx->HwLock, NULL);
            if (ctx->TogglePending &&
                InterlockedCompareExchange(&ctx->RoleSeq, 0, 0) == expectedSeq) {
                ctx->ToggleReported = FALSE;
            }
            WdfWaitLockRelease(ctx->HwLock);
        }
    }

    WdfWaitLockAcquire(ctx->PollLock, NULL);
    InterlockedExchange(&ctx->D0Active, 1);
    InterlockedExchange(&ctx->S0TimerEligible, 1);
    if (!MagiUsbIsLeavingS0(ctx)) {
        InterlockedExchange(&ctx->UrsEventsArmed, 1);
        InterlockedExchange(&ctx->PollAllowed, 1);
        if (ctx->PollTimer) {
            (VOID)WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(MAGI_USBROLE_POLL_MS));
        }
    }
    WdfWaitLockRelease(ctx->PollLock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS MagiUsbD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx(Device);

    if (ctx) {
        POWER_ACTION sysAction = WdfDeviceGetSystemPowerAction(Device);
        BOOLEAN      enteredLeavingS0;
        BOOLEAN      isSystemOrFinalExit;
        BOOLEAN      needDetachedQuiesce;

        /* Atomically clear D0Active, sample SystemLeavingS0, and latch D0ExitInProgress
         * under PollLock so PowerCallback(Arg2 == 1) cannot race between sampling
         * SystemLeavingS0 and quiescing hardware. */
        if (ctx->PollLock) {
            WdfWaitLockAcquire(ctx->PollLock, NULL);
            InterlockedExchange(&ctx->D0Active, 0);
            enteredLeavingS0 = MagiUsbIsLeavingS0(ctx);
            InterlockedExchange(&ctx->D0ExitInProgress, 1);
            WdfWaitLockRelease(ctx->PollLock);
        } else {
            InterlockedExchange(&ctx->D0Active, 0);
            enteredLeavingS0 = MagiUsbIsLeavingS0(ctx);
            InterlockedExchange(&ctx->D0ExitInProgress, 1);
        }

        if (ctx->HwLock) {
            WdfWaitLockAcquire(ctx->HwLock, NULL);
        }
        /* Re-sample SystemLeavingS0 under HwLock to close the gap between PollLock and HwLock:
         * PowerCallback(Arg2 == 0) writes SystemLeavingS0 = 1 (full barrier) before acquiring
         * HwLock, while D0Exit writes D0Powered = FALSE under HwLock, guaranteeing at least one
         * thread performs full VBUS/CC quiesce and sets SxVerifyPending = TRUE on S0->Sx. */
        if (MagiUsbIsLeavingS0(ctx)) {
            enteredLeavingS0 = TRUE;
        }
        isSystemOrFinalExit = (TargetState == WdfPowerDeviceD3Final ||
                               (sysAction != PowerActionNone && sysAction != PowerActionDisplayOff) ||
                               enteredLeavingS0)
                                  ? TRUE
                                  : FALSE;
        needDetachedQuiesce = (ctx->ReportedRole == UrsRoleNone && !ctx->HwQuiesced)
                                  ? TRUE
                                  : FALSE;
        if (!isSystemOrFinalExit) {
            /* S0 runtime-idle Dx: if no child PDO is attached and hardware is unquiesced
             * (e.g. after a transient SetRole error), quiesce while still in D0. Keep S0
             * PollTimer, UrsEventsArmed, and S0TimerEligible active so cold-socket VBUS
             * monitoring, Dx I2C0 VBUS-shutoff retries, and Vol-Up 5x recovery stay alive. */
            BOOLEAN deferredReturn = FALSE;
            BOOLEAN wakeAfterDefer = FALSE;
            if (needDetachedQuiesce && (ctx->Dwc3GlobalBase || ctx->I2c0Base)) {
                NTSTATUS qSt;
                ctx->LastHwError &= ~MAGI_HWERR_ROLE_MASK;
                qSt                 = MagiUsbQuiesceHardwareLocked(ctx);
                ctx->CurrentRole    = UrsRoleNone;
                ctx->HwNeedsRestore = NT_SUCCESS(qSt) ? FALSE : TRUE;
                ctx->CcNeedsRestore = FALSE;
            }
            ctx->D0Powered = FALSE;
            MagiUsbMarkDiagDirtyLocked(ctx, TRUE);
            if (ctx->HwLock) {
                WdfWaitLockRelease(ctx->HwLock);
            }
            if (ctx->PollLock) {
                WdfWaitLockAcquire(ctx->PollLock, NULL);
                deferredReturn           = ctx->PowerReturnDeferred;
                ctx->PowerReturnDeferred = FALSE;
                InterlockedExchange(&ctx->D0ExitInProgress, 0);
                if (deferredReturn &&
                    ReadAcquire(&ctx->S0TimerEligible) != 0 &&
                    !MagiUsbIsLeavingS0(ctx)) {
                    InterlockedExchange(&ctx->UrsEventsArmed, 1);
                    InterlockedExchange(&ctx->PollAllowed, 1);
                    if (ctx->PollTimer) {
                        (VOID)WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(MAGI_USBROLE_POLL_MS));
                    }
                    wakeAfterDefer = TRUE;
                }
                WdfWaitLockRelease(ctx->PollLock);
            } else {
                ctx->PowerReturnDeferred = FALSE;
                InterlockedExchange(&ctx->D0ExitInProgress, 0);
            }
            if (wakeAfterDefer) {
                if (ctx->HwLock) {
                    WdfWaitLockAcquire(ctx->HwLock, NULL);
                    ctx->VbusPollDiv = MAGI_USBROLE_VBUS_POLL_TICKS;
                    if (ctx->SxVerifyPending && !ctx->D0Powered && !ctx->InD3Final &&
                        ctx->WakeStopIdleRefs == 0u) {
                        ctx->WakeRetryAfterMs = MagiUsbNowMs() + MAGI_WAKE_RETRY_MS;
                    } else {
                        wakeAfterDefer = FALSE;
                    }
                    WdfWaitLockRelease(ctx->HwLock);
                }
                if (wakeAfterDefer) {
                    MagiUsbScheduleDxWakeVerify(ctx);
                }
            }
            return STATUS_SUCCESS;
        }
        if (ctx->HwLock) {
            WdfWaitLockRelease(ctx->HwLock);
        }

        MagiUsbStopS0PollTimer(ctx, (TargetState == WdfPowerDeviceD3Final) ? TRUE : FALSE);

        if (ctx->HwLock) {
            WdfWaitLockAcquire(ctx->HwLock, NULL);
        }
        if ((ctx->D0Powered || !ctx->HwQuiesced) && (ctx->Dwc3GlobalBase || ctx->I2c0Base)) {
            ctx->LastHwError &= ~MAGI_HWERR_ROLE_MASK;
            (VOID)MagiUsbQuiesceHardwareLocked(ctx);
        }
        ctx->CurrentRole    = UrsRoleNone;
        ctx->HwNeedsRestore = TRUE;
        ctx->CcNeedsRestore = FALSE;
        if (TargetState == WdfPowerDeviceD3Final) {
            ctx->InD3Final              = TRUE;
            ctx->SxVerifyPending        = FALSE;
            ctx->ReportedRole           = UrsRoleNone;
            InterlockedExchange(&ctx->LastEventRole, (LONG)UrsRoleNone);
            ctx->HasReportedInitialRole = FALSE;
            ctx->TogglePending          = FALSE;
            ctx->ToggleReported         = FALSE;
        } else {
            ctx->SxVerifyPending = TRUE;
        }
        ctx->D0Powered                = FALSE;
        ctx->I2c0Ready                = FALSE;
        ctx->SaradcReady              = FALSE;
        ctx->HostVbusDischargeUntilMs = 0ULL;
        if (TargetState == WdfPowerDeviceD3Final) {
            ctx->ToggleWasUserVolUp = FALSE;
        } else if (ctx->TogglePending && !ctx->ToggleWasUserVolUp) {
            ctx->TogglePending  = FALSE;
            ctx->ToggleReported = FALSE;
            if (ctx->ReportedRole == UrsRoleHost || ctx->ReportedRole == UrsRoleFunction) {
                ctx->DesiredRole = ctx->ReportedRole;
            }
        }
        magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
        /* Preserve DesiredRole across runtime Dx, S3/S4 sleep, and D3Final rebalance.
         * Never perform synchronous registry writes or flush DiagWorkItem during D0Exit. */
        MagiUsbMarkDiagDirtyLocked(ctx, TRUE);
        if (ctx->HwLock) {
            WdfWaitLockRelease(ctx->HwLock);
        }

        /* Release D0ExitInProgress under PollLock and consume any PowerCallback(Arg2 == 1)
         * handoff that arrived during D0Exit quiescing (including vetoed sleep / aborted Sx).
         * Re-arm S0 polling now that D0Powered == FALSE and SxVerifyPending == TRUE, and
         * schedule WakeWorkItem so USB0 is never stranded in Dx. */
        {
            BOOLEAN wakeAfterAbort = FALSE;
            BOOLEAN deferred       = FALSE;
            if (ctx->PollLock) {
                WdfWaitLockAcquire(ctx->PollLock, NULL);
                deferred                 = ctx->PowerReturnDeferred;
                ctx->PowerReturnDeferred = FALSE;
                InterlockedExchange(&ctx->D0ExitInProgress, 0);
                if (TargetState != WdfPowerDeviceD3Final &&
                    ReadAcquire(&ctx->S0TimerEligible) != 0 &&
                    !MagiUsbIsLeavingS0(ctx) &&
                    (deferred || enteredLeavingS0 ||
                     sysAction == PowerActionSleep ||
                     sysAction == PowerActionHibernate ||
                     sysAction == PowerActionWarmEject)) {
                    InterlockedExchange(&ctx->UrsEventsArmed, 1);
                    InterlockedExchange(&ctx->PollAllowed, 1);
                    if (ctx->PollTimer) {
                        (VOID)WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(MAGI_USBROLE_POLL_MS));
                    }
                    wakeAfterAbort = TRUE;
                }
                WdfWaitLockRelease(ctx->PollLock);
            } else {
                ctx->PowerReturnDeferred = FALSE;
                InterlockedExchange(&ctx->D0ExitInProgress, 0);
            }
            if (wakeAfterAbort) {
                if (ctx->HwLock) {
                    WdfWaitLockAcquire(ctx->HwLock, NULL);
                    ctx->VbusPollDiv = MAGI_USBROLE_VBUS_POLL_TICKS;
                    if (ctx->SxVerifyPending && !ctx->D0Powered && !ctx->InD3Final &&
                        ctx->WakeStopIdleRefs == 0u) {
                        ctx->WakeRetryAfterMs = MagiUsbNowMs() + MAGI_WAKE_RETRY_MS;
                    } else {
                        wakeAfterAbort = FALSE;
                    }
                    WdfWaitLockRelease(ctx->HwLock);
                }
                if (wakeAfterAbort) {
                    MagiUsbScheduleDxWakeVerify(ctx);
                }
            }
        }
    }
    return STATUS_SUCCESS;
}

/* \Callback\PowerState handler (guaranteed PASSIVE_LEVEL; registered strictly across
 * PrepareHardware..ReleaseHardware so HwLock, PollLock, and MMIO mappings always outlive it):
 * - Arg2 == 0 (leaving S0): atomically latches SystemLeavingS0, synchronously stops S0
 *   PollTimer + disarms URS events outside HwLock, and if USB0 is already in runtime-idle Dx
 *   (not D3Final), performs I2C0-only VBUS/CC quiesce (never touching DWC3 MMIO in Dx).
 * - Arg2 == 1 (returning to S0 / aborted sleep): clears SystemLeavingS0 without any
 *   synchronous sleep or I2C I/O; if USB0 remained S0-eligible (in D0 or S0 runtime-idle Dx),
 *   re-arms UrsEventsArmed and restarts S0 PollTimer so HUSB320 SRC / cold-socket VBUS and
 *   Vol-Up 5x polling resume cleanly. */
_Use_decl_annotations_
static VOID MagiUsbSystemPowerCallback(
    PVOID CallbackContext,
    PVOID Argument1,
    PVOID Argument2)
{
    PMAGI_USBROLE_DEV_CTX ctx = (PMAGI_USBROLE_DEV_CTX)CallbackContext;

    if (!ctx || !ctx->HwLock || (ULONG_PTR)Argument1 != (ULONG_PTR)PO_CB_SYSTEM_STATE_LOCK) {
        return;
    }

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        NT_ASSERT(FALSE);
        return;
    }
    _Analysis_assume_(KeGetCurrentIrql() == PASSIVE_LEVEL);

    if ((ULONG_PTR)Argument2 == 0u) {
        if (ctx->PollLock) {
            WdfWaitLockAcquire(ctx->PollLock, NULL);
            ctx->PowerReturnDeferred = FALSE;
            InterlockedExchange(&ctx->SystemLeavingS0, 1);
            WdfWaitLockRelease(ctx->PollLock);
        } else {
            ctx->PowerReturnDeferred = FALSE;
            InterlockedExchange(&ctx->SystemLeavingS0, 1);
        }
        MagiUsbStopS0PollTimer(ctx, FALSE);

        WdfWaitLockAcquire(ctx->HwLock, NULL);
        magi_usb_autodrp_reset_debounce(&ctx->AutoDrp);
        if (ctx->TogglePending && !ctx->ToggleWasUserVolUp) {
            ctx->TogglePending  = FALSE;
            ctx->ToggleReported = FALSE;
            if (ctx->ReportedRole == UrsRoleHost || ctx->ReportedRole == UrsRoleFunction) {
                ctx->DesiredRole = ctx->ReportedRole;
            }
        }
        if (!ctx->D0Powered && !ctx->InD3Final && ctx->I2c0Base) {
            if (!ctx->I2cQuiesced || ctx->HostVbusActive) {
                if (MagiUsbQuiesceI2cOnlyLocked(ctx)) {
                    ctx->HostVbusDischargeUntilMs = 0ULL;
                } else {
                    ctx->HwNeedsRestore = TRUE;
                }
            } else {
                ctx->HostVbusDischargeUntilMs = 0ULL;
            }
            ctx->SxVerifyPending = TRUE;
            ctx->I2c0Ready       = FALSE;
            ctx->SaradcReady     = FALSE;
            MagiUsbMarkDiagDirtyLocked(ctx, FALSE);
        }
        WdfWaitLockRelease(ctx->HwLock);
    } else if ((ULONG_PTR)Argument2 == 1u) {
        BOOLEAN needDxWake       = FALSE;
        BOOLEAN deferredToD0Exit = FALSE;

        if (ctx->PollLock) {
            WdfWaitLockAcquire(ctx->PollLock, NULL);
            InterlockedExchange(&ctx->SystemLeavingS0, 0);
            if (ReadAcquire(&ctx->D0ExitInProgress) != 0) {
                /* MagiUsbD0Exit is actively quiescing hardware; defer PollTimer re-arm and
                 * WakeWorkItem scheduling to D0Exit so neither races with D0Exit unwind. */
                ctx->PowerReturnDeferred = TRUE;
                deferredToD0Exit         = TRUE;
            } else if (ReadAcquire(&ctx->S0TimerEligible) != 0) {
                InterlockedExchange(&ctx->UrsEventsArmed, 1);
                InterlockedExchange(&ctx->PollAllowed, 1);
                if (ctx->PollTimer) {
                    (VOID)WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(MAGI_USBROLE_POLL_MS));
                }
            }
            WdfWaitLockRelease(ctx->PollLock);
        } else {
            InterlockedExchange(&ctx->SystemLeavingS0, 0);
        }

        if (!deferredToD0Exit) {
            WdfWaitLockAcquire(ctx->HwLock, NULL);
            ctx->VbusPollDiv = MAGI_USBROLE_VBUS_POLL_TICKS;
            if (ctx->SxVerifyPending && !ctx->D0Powered && !ctx->InD3Final && ctx->WakeStopIdleRefs == 0u) {
                needDxWake            = TRUE;
                ctx->WakeRetryAfterMs = MagiUsbNowMs() + MAGI_WAKE_RETRY_MS;
            }
            WdfWaitLockRelease(ctx->HwLock);

            /* If USB0 remained in Dx across S0->Sx->S0 (aborted sleep or S3/S4 resume), request
             * a brief KMDF D0 transition asynchronously so MagiUsbD0Entry probes/restores DWC3
             * and HUSB320 in D0 before restoring HUSB320 SRC and cold-socket VBUS. */
            if (needDxWake) {
                MagiUsbScheduleDxWakeVerify(ctx);
            }
        }
    }
}

_Use_decl_annotations_
static VOID MagiUsbDeviceCleanup(WDFOBJECT DeviceObject)
{
    PMAGI_USBROLE_DEV_CTX ctx = MagiUsbRoleGetCtx((WDFDEVICE)DeviceObject);
    if (!ctx) {
        return;
    }
    if (ctx->WaitTimer) {
        (VOID)ExDeleteTimer(ctx->WaitTimer, TRUE, FALSE, NULL);
        ctx->WaitTimer = NULL;
    }
}

_Use_decl_annotations_
static NTSTATUS MagiUsbDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attrs;
    WDF_TIMER_CONFIG             tcfg;
    WDF_WORKITEM_CONFIG          wiCfg;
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
    ctx->Device       = device;
    ctx->CurrentRole  = UrsRoleNone;
    ctx->DesiredRole  = UrsRoleHost;
    ctx->ReportedRole = UrsRoleNone;
    InterlockedExchange(&ctx->LastEventRole, (LONG)UrsRoleNone);
    magi_volup_detector_init(&ctx->VolUpDetector);
    magi_usb_autodrp_init(&ctx->AutoDrp);

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->PollLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->UrsEventLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->DiagLock);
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

    WDF_WORKITEM_CONFIG_INIT(&wiCfg, MagiUsbDiagWorkItemCallback);
    wiCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWorkItemCreate(&wiCfg, &attrs, &ctx->DiagWorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_WORKITEM_CONFIG_INIT(&wiCfg, MagiUsbWakeWorkItemCallback);
    wiCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWorkItemCreate(&wiCfg, &attrs, &ctx->WakeWorkItem);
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

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&cfg, MagiUsbDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
