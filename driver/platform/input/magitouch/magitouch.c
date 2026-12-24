/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room ARM64 KMDF 1.33 + VHF Multi-Touch HID Driver (magitouch.sys) for
 * Silead GSL3673 on Rockchip RK3562 I2C2 (0xFFA10000 @ addr 0x40, GPIO0_B7 RST,
 * GPIO0_C3 IRQ, ACPI\RKCP3673).
 */

#include <ntddk.h>
#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata"
#include <wdf.h>
#include <vhf.h>

#include "magitouch_hid.h"

#define MAGI_TOUCH_POOL_TAG          ((ULONG)'HGTM')
#define MAGI_TOUCH_POLL_ACTIVE_MS    10u
#define MAGI_TOUCH_POLL_IDLE_MS      25u
#define MAGI_TOUCH_POLL_BACKOFF_MS   250u
#define MAGI_TOUCH_RETRY_DELAY_MS    2000u
#define MAGI_TOUCH_ERR_BACKOFF_LIM   5u
#define MAGI_TOUCH_ERR_RECOVER_LIM   13u
#define MAGI_TOUCH_MAX_RETRIES       3u
#define MAGI_TOUCH_MAX_ESD_RELOADS   6u
#define MAGI_TOUCH_ESD_HEALTHY_DECAY 4u
#define MAGI_TOUCH_ESD_POLL_TICKS    100u
#define MAGI_I2C_TIMEOUT_100NS       150000ULL /* 15 ms wall-clock deadline */
#define MAGI_I2C_STOP_TIMEOUT_100NS  50000ULL  /*  5 ms wall-clock deadline */

typedef struct _MAGI_TOUCH_DEV_CTX {
    WDFDEVICE            Device;
    VHFHANDLE            VhfHandle;
    BOOLEAN              VhfStarted;
    WDFTIMER             PollTimer;
    WDFWAITLOCK          PollLock;  /* Guards D0Active transitions and timer/workitem arming. */
    WDFWAITLOCK          I2cLock;   /* Serializes I2C2 MMIO, I2cWaitTimer, FwBuf, and FirmwareLoaded. */
    WDFWORKITEM          FwWorkItem;
    PEX_TIMER            I2cWaitTimer;
    volatile UCHAR *     I2cBase;
    SIZE_T               I2cLen;
    ULONG                I2cConTuning;
    volatile UCHAR *     CruBase;
    volatile UCHAR *     Gpio0Base;
    volatile UCHAR *     Gpio0IocBase;
    BOOLEAN              IsRk3562Hw;
    BOOLEAN              FwCached;
    gsl_fw_entry_t *     FwBuf;
    SIZE_T               FwEntryCount;
    BOOLEAN              FirmwareLoaded;
    volatile LONG        D0Active;
    ULONG                ConsecutiveErrors;
    ULONG                RetryCount;
    ULONG                EsdReloadCount;
    ULONG                HealthyEsdChecks;
    ULONG                PollsSinceEsdCheck;
    BOOLEAN              LastDiagValid;
    ULONG                LastDiagStatus;
    ULONG                LastDiagFwDone;
    ULONG                LastDiagB0;
    ULONG                TouchSubmits;
    ULONG                VhfLastErr;
    BOOLEAN              TouchDiagLogged;
    ULONG                LastLoggedVhfErr;
    magi_touch_tracker_t Tracker;
} MAGI_TOUCH_DEV_CTX, *PMAGI_TOUCH_DEV_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MAGI_TOUCH_DEV_CTX, MagiTouchGetCtx)

static BOOLEAN MagiTouchIsD0Active(_In_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    return (Ctx && ReadAcquire(&Ctx->D0Active) != 0) ? TRUE : FALSE;
}

static USHORT MagiTouchNowScanTime100Us(VOID)
{
    ULONG64 qpc = 0ULL;
    return (USHORT)((KeQueryInterruptTimePrecise(&qpc) / 1000ULL) & 0xFFFFULL);
}

static BOOLEAN MagiTouchSleepMsCancelable(_In_ PMAGI_TOUCH_DEV_CTX Ctx, _In_ ULONG Millis)
{
    ULONG rem = Millis;
    while (rem > 0u) {
        ULONG step = (rem > 10u) ? 10u : rem;
        LARGE_INTEGER delay;
        if (!MagiTouchIsD0Active(Ctx)) {
            return FALSE;
        }
        delay.QuadPart = -((LONGLONG)step * 10000LL);
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
        rem -= step;
    }
    return MagiTouchIsD0Active(Ctx);
}

/* Caller MUST hold Ctx->I2cLock (serialized access to single shared EX_TIMER_NOTIFICATION). */
static VOID MagiTouchWaitShortUsLocked(_In_ PMAGI_TOUCH_DEV_CTX Ctx, _In_ ULONG Micros)
{
    LONGLONG due;
    if (!Ctx || !Ctx->I2cWaitTimer || Micros == 0u) {
        return;
    }
    due = -((LONGLONG)Micros * 10LL);
    (VOID)ExSetTimer(Ctx->I2cWaitTimer, due, 0LL, NULL);
    (VOID)KeWaitForSingleObject(Ctx->I2cWaitTimer, Executive, KernelMode, FALSE, NULL);
}

static VOID RkGpio0SetOutput(_In_ PMAGI_TOUCH_DEV_CTX Ctx, _In_ ULONG Pin, _In_ BOOLEAN High)
{
    ULONG drOff;
    ULONG ddrOff;
    ULONG bit;
    ULONG mask;

    if (!Ctx->IsRk3562Hw || !Ctx->Gpio0Base || Pin >= 32u) {
        return;
    }
    drOff  = (Pin < 16u) ? RK_GPIO_SWPORT_DR_L : RK_GPIO_SWPORT_DR_H;
    ddrOff = (Pin < 16u) ? RK_GPIO_SWPORT_DDR_L : RK_GPIO_SWPORT_DDR_H;
    bit    = 1u << (Pin & 15u);
    mask   = bit << 16;

    /* Program target output level and direction BEFORE switching IOMUX to avoid transient pin glitch. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0Base + drOff), mask | (High ? bit : 0u));
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0Base + ddrOff), mask | bit);
    if (Pin == GSL3673_RST_PIN && Ctx->Gpio0IocBase) {
        /* Guarantee GPIO0_B7 (bits [15:12]) is muxed to GPIO0 even on early failure / D0Exit paths. */
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0IocBase + RK3562_GPIO0B_IOMUX_SEL_H), 0xF0000000u);
    }
}

static VOID RkGpio0SetInput(_In_ PMAGI_TOUCH_DEV_CTX Ctx, _In_ ULONG Pin)
{
    ULONG ddrOff;
    ULONG bit;
    ULONG mask;

    if (!Ctx->IsRk3562Hw || !Ctx->Gpio0Base || Pin >= 32u) {
        return;
    }
    ddrOff = (Pin < 16u) ? RK_GPIO_SWPORT_DDR_L : RK_GPIO_SWPORT_DDR_H;
    bit    = 1u << (Pin & 15u);
    mask   = bit << 16;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0Base + ddrOff), mask);
}

static BOOLEAN RkGpio0ReadPin(_In_ PMAGI_TOUCH_DEV_CTX Ctx, _In_ ULONG Pin)
{
    ULONG ext;
    if (!Ctx->IsRk3562Hw || !Ctx->Gpio0Base || Pin >= 32u) {
        return TRUE;
    }
    ext = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0Base + RK_GPIO_EXT_PORT));
    if (ext == 0xFFFFFFFFu) {
        return TRUE;
    }
    return ((ext & (1u << Pin)) != 0u) ? TRUE : FALSE;
}

/* Open-drain 9-SCL-clock GPIO recovery for a wedged I2C2 bus where a slave holds SDA low.
 * Strictly emulates open-drain (drive LOW via Output=0, release HIGH via Input) so we never
 * contend push-pull HIGH against a slave pulling SDA/SCL LOW. Uses high-res timer waits (zero >50 us stall). */
static VOID Rk3562RecoverI2c2BusLocked(_In_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    ULONG clk;

    if (!Ctx->IsRk3562Hw || !Ctx->Gpio0Base || !Ctx->Gpio0IocBase) {
        return;
    }

    /* Release both pins to input (open-drain idle HIGH via board pull-ups) before muxing to GPIO. */
    RkGpio0SetInput(Ctx, GSL3673_SCL_PIN);
    RkGpio0SetInput(Ctx, GSL3673_SDA_PIN);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0IocBase + RK3562_GPIO0B_IOMUX_SEL_H), 0x0FF00000u);
    MagiTouchWaitShortUsLocked(Ctx, 10u);

    for (clk = 0u; clk < 9u; clk++) {
        if (RkGpio0ReadPin(Ctx, GSL3673_SDA_PIN)) {
            break;
        }
        RkGpio0SetOutput(Ctx, GSL3673_SCL_PIN, FALSE);
        MagiTouchWaitShortUsLocked(Ctx, 10u);
        RkGpio0SetInput(Ctx, GSL3673_SCL_PIN);
        MagiTouchWaitShortUsLocked(Ctx, 10u);
    }

    /* Synthesize open-drain STOP with proper t_HD;DAT delay between SCL LOW and SDA LOW. */
    RkGpio0SetOutput(Ctx, GSL3673_SCL_PIN, FALSE);
    MagiTouchWaitShortUsLocked(Ctx, 10u);
    RkGpio0SetOutput(Ctx, GSL3673_SDA_PIN, FALSE);
    MagiTouchWaitShortUsLocked(Ctx, 10u);
    RkGpio0SetInput(Ctx, GSL3673_SCL_PIN);
    MagiTouchWaitShortUsLocked(Ctx, 10u);
    RkGpio0SetInput(Ctx, GSL3673_SDA_PIN);
    MagiTouchWaitShortUsLocked(Ctx, 10u);

    /* Restore I2C2M0 mux (B5=1, B6=1). */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0IocBase + RK3562_GPIO0B_IOMUX_SEL_H), 0x0FF00110u);
}

typedef enum _RK_I2C_WAIT_STATUS {
    RK_I2C_WAIT_OK = 0,
    RK_I2C_WAIT_NAK,
    RK_I2C_WAIT_TIMEOUT,
    RK_I2C_WAIT_FAULT
} RK_I2C_WAIT_STATUS;

static RK_I2C_WAIT_STATUS RkI2cWaitIpdLocked(_In_ PMAGI_TOUCH_DEV_CTX Ctx, _In_ ULONG Mask)
{
    ULONG     i;
    BOOLEAN   checkNak = (Mask != (1u << 5)) ? TRUE : FALSE;
    ULONG64   qpc = 0ULL;
    ULONGLONG start100ns;
    ULONGLONG limit100ns = (Mask == (1u << 5)) ? MAGI_I2C_STOP_TIMEOUT_100NS : MAGI_I2C_TIMEOUT_100NS;

    /* Check immediately (0 us stall), then up to 3 * 10 us = 30 us (<= 50 us WDK limit), re-checking after last stall. */
    for (i = 0u; i <= 3u; i++) {
        ULONG ipd = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD));
        if (ipd == 0xFFFFFFFFu) {
            return RK_I2C_WAIT_FAULT;
        }
        if (checkNak && (ipd & (1u << 6)) != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), RK_I2C_IPD_ALL);
            return RK_I2C_WAIT_NAK;
        }
        if ((ipd & Mask) == Mask) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), Mask);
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
        MagiTouchWaitShortUsLocked(Ctx, 200u);
        ipd = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD));
        if (ipd == 0xFFFFFFFFu) {
            return RK_I2C_WAIT_FAULT;
        }
        if (checkNak && (ipd & (1u << 6)) != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), RK_I2C_IPD_ALL);
            return RK_I2C_WAIT_NAK;
        }
        if ((ipd & Mask) == Mask) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), Mask);
            return RK_I2C_WAIT_OK;
        }
    }

    /* Final post-deadline status check so thread preemption never triggers a false timeout. */
    {
        ULONG ipd = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD));
        if (ipd == 0xFFFFFFFFu) {
            return RK_I2C_WAIT_FAULT;
        }
        if (checkNak && (ipd & (1u << 6)) != 0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), RK_I2C_IPD_ALL);
            return RK_I2C_WAIT_NAK;
        }
        if ((ipd & Mask) == Mask) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), Mask);
            return RK_I2C_WAIT_OK;
        }
    }
    return RK_I2C_WAIT_TIMEOUT;
}

static BOOLEAN RkI2cIssueStopLocked(_In_ PMAGI_TOUCH_DEV_CTX Ctx, _In_ BOOLEAN ForceBusRecover)
{
    RK_I2C_WAIT_STATUS st;
    ULONG              ipdPre = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD));
    if (ipdPre == 0xFFFFFFFFu) {
        /* Unclocked / bus-faulted controller: abort without bit-banging GPIO recovery. */
        return FALSE;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), RK_I2C_IPD_ALL);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), Ctx->I2cConTuning | 0x00000011u);
    st = RkI2cWaitIpdLocked(Ctx, 1u << 5);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), Ctx->I2cConTuning);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), RK_I2C_IPD_ALL);
    if ((ForceBusRecover || st == RK_I2C_WAIT_TIMEOUT) &&
        st != RK_I2C_WAIT_FAULT &&
        READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD)) != 0xFFFFFFFFu) {
        Rk3562RecoverI2c2BusLocked(Ctx);
    }
    return (st == RK_I2C_WAIT_OK) ? TRUE : FALSE;
}

static BOOLEAN RkI2cWriteBytesLocked(
    _In_ PMAGI_TOUCH_DEV_CTX Ctx,
    _In_ UCHAR Addr7,
    _In_ UCHAR Reg,
    _In_reads_opt_(Len) const UCHAR * Data,
    _In_ ULONG Len)
{
    ULONG              txBuf[8];
    UCHAR *            bytes = (UCHAR *)txBuf;
    ULONG              total;
    ULONG              words;
    ULONG              i;
    RK_I2C_WAIT_STATUS st;

    if (!Ctx->I2cBase || Len > 30u || (Len > 0u && !Data)) {
        return FALSE;
    }

    total = 2u + Len;
    RtlZeroMemory(txBuf, sizeof(txBuf));
    bytes[0] = (UCHAR)(Addr7 << 1);
    bytes[1] = Reg;
    if (Len > 0u) {
        RtlCopyMemory(bytes + 2, Data, Len);
    }

    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), RK_I2C_IPD_ALL);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), Ctx->I2cConTuning | 0x00000049u);
    st = RkI2cWaitIpdLocked(Ctx, 1u << 4);
    if (st != RK_I2C_WAIT_OK) {
        (VOID)RkI2cIssueStopLocked(Ctx, (st == RK_I2C_WAIT_TIMEOUT) ? TRUE : FALSE);
        return FALSE;
    }

    words = (total + 3u) / 4u;
    for (i = 0u; i < words; i++) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_TXDATA_BASE + i * 4u), txBuf[i]);
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), Ctx->I2cConTuning | 0x00000041u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_MTXCNT), total);
    st = RkI2cWaitIpdLocked(Ctx, 1u << 2);
    if (st != RK_I2C_WAIT_OK) {
        (VOID)RkI2cIssueStopLocked(Ctx, (st == RK_I2C_WAIT_TIMEOUT) ? TRUE : FALSE);
        return FALSE;
    }

    return RkI2cIssueStopLocked(Ctx, FALSE);
}

static BOOLEAN RkI2cReadBytesLocked(
    _In_ PMAGI_TOUCH_DEV_CTX Ctx,
    _In_ UCHAR Addr7,
    _In_ UCHAR Reg,
    _Out_writes_(Len) UCHAR * Out,
    _In_ ULONG Len)
{
    ULONG rxBuf[8];
    ULONG off = 0u;

    if (!Ctx->I2cBase || !Out || Len == 0u || Len > 64u) {
        return FALSE;
    }

    /* Single-transaction Rockchip I2C read (supports >32 B via MODE_TRX + MODE_RX without STOP). */
    while (off < Len) {
        ULONG              chunk = ((Len - off) > 32u) ? 32u : (Len - off);
        BOOLEAN            last  = ((off + chunk) == Len) ? TRUE : FALSE;
        ULONG              conBase;
        ULONG              words;
        ULONG              i;
        RK_I2C_WAIT_STATUS st;

        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), RK_I2C_IPD_ALL);
        if (off == 0u) {
            conBase = Ctx->I2cConTuning | 0x00000043u | (last ? 0x00000020u : 0u);
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), conBase | 0x00000008u);
            st = RkI2cWaitIpdLocked(Ctx, 1u << 4);
            if (st != RK_I2C_WAIT_OK) {
                (VOID)RkI2cIssueStopLocked(Ctx, (st == RK_I2C_WAIT_TIMEOUT) ? TRUE : FALSE);
                return FALSE;
            }
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_MRXADDR), (1u << 24) | ((ULONG)Addr7 << 1));
            WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_MRXRADDR), (1u << 24) | (ULONG)Reg);
        } else {
            conBase = Ctx->I2cConTuning | 0x00000045u | (last ? 0x00000020u : 0u);
        }

        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), conBase);
        WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_MRXCNT), chunk);
        st = RkI2cWaitIpdLocked(Ctx, 1u << 3);
        if (st != RK_I2C_WAIT_OK) {
            (VOID)RkI2cIssueStopLocked(Ctx, (st == RK_I2C_WAIT_TIMEOUT) ? TRUE : FALSE);
            return FALSE;
        }

        words = (chunk + 3u) / 4u;
        for (i = 0u; i < words; i++) {
            rxBuf[i] = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_RXDATA_BASE + i * 4u));
        }
        RtlCopyMemory(Out + off, rxBuf, chunk);
        off += chunk;
    }

    return RkI2cIssueStopLocked(Ctx, FALSE);
}

static VOID MagiTouchRecordDiagLocked(
    _Inout_ PMAGI_TOUCH_DEV_CTX Ctx,
    _In_ ULONG InitStatus,
    _In_ ULONG FwCount,
    _In_ ULONG B0Magic)
{
    WDFKEY hKey = NULL;
    DECLARE_CONST_UNICODE_STRING(uStatus, L"InitStatus");
    DECLARE_CONST_UNICODE_STRING(uCount, L"FwEntries");
    DECLARE_CONST_UNICODE_STRING(uMagic, L"B0Magic");

    if (!Ctx || !Ctx->Device) {
        return;
    }
    /* Avoid unnecessary SYSTEM registry hive writes when diagnostic state has not changed. */
    if (Ctx->LastDiagValid &&
        Ctx->LastDiagStatus == InitStatus &&
        Ctx->LastDiagFwDone == FwCount &&
        Ctx->LastDiagB0 == B0Magic) {
        return;
    }
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Ctx->Device,
            PLUGPLAY_REGKEY_DEVICE,
            KEY_SET_VALUE,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey))) {
        NTSTATUS st1 = WdfRegistryAssignULong(hKey, &uStatus, InitStatus);
        NTSTATUS st2 = WdfRegistryAssignULong(hKey, &uCount, FwCount);
        NTSTATUS st3 = WdfRegistryAssignULong(hKey, &uMagic, B0Magic);
        WdfRegistryClose(hKey);
        if (NT_SUCCESS(st1) && NT_SUCCESS(st2) && NT_SUCCESS(st3)) {
            Ctx->LastDiagValid  = TRUE;
            Ctx->LastDiagStatus = InitStatus;
            Ctx->LastDiagFwDone = FwCount;
            Ctx->LastDiagB0     = B0Magic;
        }
    }
}

static VOID MagiTouchRecordSubmitDiagLocked(_Inout_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    WDFKEY  hKey = NULL;
    BOOLEAN needWrite;
    DECLARE_CONST_UNICODE_STRING(uSubmits, L"TouchSubmits");
    DECLARE_CONST_UNICODE_STRING(uVhfErr, L"VhfLastErr");

    if (!Ctx || !Ctx->Device) {
        return;
    }
    /* Write once on first successful touch report or when VhfLastErr changes (zero periodic churn). */
    needWrite = ((!Ctx->TouchDiagLogged && Ctx->TouchSubmits > 0u) ||
                 (Ctx->VhfLastErr != Ctx->LastLoggedVhfErr)) ? TRUE : FALSE;
    if (!needWrite) {
        return;
    }
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Ctx->Device,
            PLUGPLAY_REGKEY_DEVICE,
            KEY_SET_VALUE,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey))) {
        NTSTATUS st1 = WdfRegistryAssignULong(hKey, &uSubmits, Ctx->TouchSubmits);
        NTSTATUS st2 = WdfRegistryAssignULong(hKey, &uVhfErr, Ctx->VhfLastErr);
        WdfRegistryClose(hKey);
        if (NT_SUCCESS(st1) && NT_SUCCESS(st2)) {
            if (Ctx->TouchSubmits > 0u) {
                Ctx->TouchDiagLogged = TRUE;
            }
            Ctx->LastLoggedVhfErr = Ctx->VhfLastErr;
        }
    }
}

/* RK3562 ACPI DSDT exposes I2C2 (0xFFA10000) directly; CRU GATE_CON19 (0xFF10034C) and
 * IOC_GRF GPIO0 (0xFF080000) are pre-mapped once in PrepareHardware and use atomic write-masked writes. */
static BOOLEAN Rk3562EnableI2c2ClockAndPinsLocked(_In_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    if (!Ctx->IsRk3562Hw) {
        return TRUE;
    }
    if (!Ctx->CruBase || !Ctx->Gpio0IocBase) {
        return FALSE;
    }

    /* Ungate pclk_i2c2 (bit 1), clk_i2c parent (bit 5), and clk_i2c2 (bit 7) in CRU GATE_CON19 (0xFF10034C). */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->CruBase + RK3562_CRU_GATE_CON19), RK3562_CRU_I2C2_UNGATE);

    /* Configure IRQ pin GPIO0_C3 as input BEFORE switching its IOMUX to GPIO0 so it never contends
     * with GSL3673's INT driver. Mux B5/B6 to I2C2M0 (1) here; B7 (RST) IOMUX is switched to GPIO0
     * inside RkGpio0SetOutput() only AFTER DR/DDR are programmed. */
    RkGpio0SetInput(Ctx, GSL3673_IRQ_PIN);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0IocBase + RK3562_GPIO0C_IOMUX_SEL_L), 0xF0000000u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpio0IocBase + RK3562_GPIO0B_IOMUX_SEL_H), 0x0FF00110u);
    return TRUE;
}

static VOID MagiTouchEmitAllLiftOffLocked(_Inout_ PMAGI_TOUCH_DEV_CTX Ctx, _In_ BOOLEAN ForceClear)
{
    magi_touch_tracker_t    nextTracker;
    magi_hid_touch_report_t report;
    HID_XFER_PACKET         pkt;

    if (!Ctx) {
        return;
    }
    if (!Ctx->VhfHandle || !Ctx->VhfStarted) {
        RtlZeroMemory(&Ctx->Tracker, sizeof(Ctx->Tracker));
        return;
    }

    nextTracker = Ctx->Tracker;
    if (magi_touch_release_all(MagiTouchNowScanTime100Us(), &nextTracker, &report)) {
        pkt.reportBuffer    = (PUCHAR)&report;
        pkt.reportBufferLen = sizeof(report);
        pkt.reportId        = MAGI_TOUCH_REPORT_ID;
        if (NT_SUCCESS(VhfReadReportSubmit(Ctx->VhfHandle, &pkt)) || ForceClear) {
            Ctx->Tracker = nextTracker;
        }
    } else {
        Ctx->Tracker = nextTracker;
    }
}

/* Load, validate, and cache vendor GSL3673 firmware once in PagedPool (called only from passive work item). */
static ULONG GslEnsureFirmwareCachedLocked(_Inout_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    UNICODE_STRING            fwPath;
    OBJECT_ATTRIBUTES         oa;
    IO_STATUS_BLOCK           iosb;
    HANDLE                    hFile = NULL;
    FILE_STANDARD_INFORMATION fsi;
    gsl_fw_entry_t *          buf = NULL;
    NTSTATUS                  status;
    SIZE_T                    len;
    SIZE_T                    count;
    SIZE_T                    i;

    if (Ctx->FwCached && Ctx->FwBuf && Ctx->FwEntryCount > 0u) {
        return 0u;
    }

    /* Vendor GSL3673 firmware blob is staged outside git in \SystemRoot\System32\drivers\MagiFw. */
    RtlInitUnicodeString(&fwPath, L"\\SystemRoot\\System32\\drivers\\MagiFw\\gsl3673_u10.fw");
    InitializeObjectAttributes(&oa, &fwPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    status = ZwCreateFile(
        &hFile,
        GENERIC_READ | SYNCHRONIZE,
        &oa,
        &iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
        NULL,
        0u);
    if (!NT_SUCCESS(status)) {
        return 10u;
    }

    status = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(status)) {
        ZwClose(hFile);
        return 11u;
    }

    if (fsi.EndOfFile.QuadPart < (LONGLONG)sizeof(gsl_fw_entry_t) ||
        fsi.EndOfFile.QuadPart > (256LL * 1024LL) ||
        ((ULONGLONG)fsi.EndOfFile.QuadPart % sizeof(gsl_fw_entry_t)) != 0ULL) {
        ZwClose(hFile);
        return 12u;
    }

    len = (SIZE_T)fsi.EndOfFile.QuadPart;
    buf = (gsl_fw_entry_t *)ExAllocatePool2(POOL_FLAG_PAGED, len, MAGI_TOUCH_POOL_TAG);
    if (!buf) {
        ZwClose(hFile);
        return 13u;
    }

    status = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, buf, (ULONG)len, NULL, NULL);
    ZwClose(hFile);
    if (!NT_SUCCESS(status) || iosb.Information != len) {
        ExFreePoolWithTag(buf, MAGI_TOUCH_POOL_TAG);
        return 14u;
    }

    count = len / sizeof(gsl_fw_entry_t);
    for (i = 0u; i < count; i++) {
        /* Reject offsets whose 4-byte write would cross 0x7F->0x80 SRAM boundary or wrap past 0xFF. */
        if ((buf[i].offset > 0x7Cu && buf[i].offset < 0x80u) || buf[i].offset > 0xFCu) {
            ExFreePoolWithTag(buf, MAGI_TOUCH_POOL_TAG);
            return 15u;
        }
    }

    Ctx->FwBuf        = buf;
    Ctx->FwEntryCount = count;
    Ctx->FwCached     = TRUE;
    return 0u;
}

static BOOLEAN GslResetChipLocked(_Inout_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    UCHAR cmd;
    UCHAR zeros4[4] = { 0u, 0u, 0u, 0u };

    cmd = 0x88u;
    if (!RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, GSL_REG_STATUS, &cmd, 1u) ||
        !MagiTouchSleepMsCancelable(Ctx, 10u)) {
        return FALSE;
    }
    cmd = 0x04u;
    if (!RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, 0xE4u, &cmd, 1u) ||
        !MagiTouchSleepMsCancelable(Ctx, 10u)) {
        return FALSE;
    }
    if (!RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, GSL_REG_POWER, zeros4, 4u) ||
        !MagiTouchSleepMsCancelable(Ctx, 10u)) {
        return FALSE;
    }
    return TRUE;
}

/* Silead GSL3673 startup_chip sequence verified on DOOGEE U10 (incar_ts.ko):
 * release MCU reset (0xE0 = 0x00), wait 10 ms, then issue the 5x internal page
 * 0x01FE0000 / reg 0x78 = 0x80000005 scan-enable kick (5 ms each) + 50 ms settle. */
static BOOLEAN GslStartupChipLocked(_Inout_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    static const UCHAR pageWake[4] = { 0x00u, 0x00u, 0xFEu, 0x01u };
    static const UCHAR scanKick[4] = { 0x05u, 0x00u, 0x00u, 0x80u };
    UCHAR cmd = 0x00u;
    ULONG kick;

    if (!RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, GSL_REG_STATUS, &cmd, 1u) ||
        !MagiTouchSleepMsCancelable(Ctx, 10u)) {
        return FALSE;
    }
    for (kick = 0u; kick < 5u; kick++) {
        if (!RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, 0xF0u, pageWake, 4u) ||
            !RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, 0x78u, scanKick, 4u) ||
            !MagiTouchSleepMsCancelable(Ctx, 5u)) {
            return FALSE;
        }
    }
    return MagiTouchSleepMsCancelable(Ctx, 50u);
}

static VOID GslDownloadFirmwareLocked(_Inout_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    UCHAR   cmd;
    UCHAR   b0Buf[4]  = { 0u, 0u, 0u, 0u };
    ULONG   diagStatus;
    ULONG   fwDone  = 0u;
    ULONG   b0Magic = 0u;
    ULONG   rawCon;
    BOOLEAN fwOk    = TRUE;
    SIZE_T  i;

    Ctx->FirmwareLoaded = FALSE;

    if (!MagiTouchIsD0Active(Ctx) || !Ctx->I2cBase) {
        return;
    }

    diagStatus = GslEnsureFirmwareCachedLocked(Ctx);
    if (diagStatus != 0u) {
        fwOk = FALSE;
        goto finish;
    }

    if (!Rk3562EnableI2c2ClockAndPinsLocked(Ctx)) {
        diagStatus = 7u;
        fwOk = FALSE;
        goto finish;
    }

    /* Hardware reset pulse on GPIO0_B7 (pin 15). */
    RkGpio0SetOutput(Ctx, GSL3673_RST_PIN, FALSE);
    if (!MagiTouchSleepMsCancelable(Ctx, 20u)) {
        return;
    }
    RkGpio0SetOutput(Ctx, GSL3673_RST_PIN, TRUE);
    if (!MagiTouchSleepMsCancelable(Ctx, 20u)) {
        RkGpio0SetOutput(Ctx, GSL3673_RST_PIN, FALSE);
        return;
    }

    /* Detect unclocked / bus-faulted I2C2 immediately before issuing any transfers. */
    rawCon = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON));
    if (rawCon == 0xFFFFFFFFu) {
        diagStatus = 8u;
        fwOk = FALSE;
        goto finish;
    }
    /* Preserve rk3399-i2c v1 tuning fields SDA_CFG[10:8], STA_CFG[13:12], STO_CFG[15:14] (masking reserved bit 11). */
    Ctx->I2cConTuning = rawCon & 0x0000F700u;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CON), Ctx->I2cConTuning);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IEN), 0u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_IPD), RK_I2C_IPD_ALL);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->I2cBase + RK_I2C_CLKDIV), RK3562_I2C2_CLKDIV_SAFE);

    /* Silead GSL3673 clear_reg sequence (matches DOOGEE U10 incar_ts: 0xE0=0x88, 0x80=0x03, 0xE4=0x04, 0xE0=0x00). */
    diagStatus = 2u;
    cmd = 0x88u;
    fwOk = RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, GSL_REG_STATUS, &cmd, 1u);
    if (fwOk && MagiTouchSleepMsCancelable(Ctx, 20u)) {
        cmd = 0x03u;
        fwOk = RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, 0x80u, &cmd, 1u);
    } else {
        fwOk = FALSE;
    }
    if (fwOk && MagiTouchSleepMsCancelable(Ctx, 5u)) {
        cmd = 0x04u;
        fwOk = RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, 0xE4u, &cmd, 1u);
    } else {
        fwOk = FALSE;
    }
    if (fwOk && MagiTouchSleepMsCancelable(Ctx, 5u)) {
        cmd = 0x00u;
        fwOk = RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, GSL_REG_STATUS, &cmd, 1u);
    } else {
        fwOk = FALSE;
    }

    /* Silead GSL3673 pre-download reset_chip sequence. */
    if (fwOk && MagiTouchSleepMsCancelable(Ctx, 20u)) {
        diagStatus = 3u;
        fwOk = GslResetChipLocked(Ctx);
    } else {
        fwOk = FALSE;
    }

    /* Download cached {offset, val} firmware entries, coalescing up to 7 contiguous 4-byte writes
     * (28 B <= 30 B I2C TX FIFO limit) per transaction for ~7x faster download (< 0.5 s). */
    if (fwOk) {
        diagStatus = 4u;
        i = 0u;
        while (i < Ctx->FwEntryCount) {
            UCHAR  startReg;
            UCHAR  burst[28];
            ULONG  nRun = 1u;
            ULONG  k;

            if (!MagiTouchIsD0Active(Ctx)) {
                fwOk = FALSE;
                break;
            }
            startReg = (UCHAR)Ctx->FwBuf[i].offset;
            nRun     = magi_touch_fw_coalesce_run(Ctx->FwBuf, (uint32_t)Ctx->FwEntryCount, (uint32_t)i);
            if (nRun == 0u || nRun > 7u) {
                fwOk = FALSE;
                break;
            }
            for (k = 0u; k < nRun; k++) {
                ULONG v = Ctx->FwBuf[i + k].val;
                burst[k * 4u + 0u] = (UCHAR)(v & 0xFFu);
                burst[k * 4u + 1u] = (UCHAR)((v >> 8) & 0xFFu);
                burst[k * 4u + 2u] = (UCHAR)((v >> 16) & 0xFFu);
                burst[k * 4u + 3u] = (UCHAR)((v >> 24) & 0xFFu);
            }
            if (!RkI2cWriteBytesLocked(Ctx, GSL3673_I2C_ADDR, startReg, burst, nRun * 4u)) {
                fwOk = FALSE;
                break;
            }
            i     += nRun;
            fwDone = (ULONG)i;
        }
    }

    /* Silead GSL3673 post-download startup_chip -> reset_chip -> startup_chip calibration
     * sequence (matches DOOGEE U10 incar_ts init_chip), followed by 0xB0 == 0x5A5A5A5A verify. */
    if (fwOk && MagiTouchIsD0Active(Ctx)) {
        diagStatus = 5u;
        fwOk = GslStartupChipLocked(Ctx) &&
               GslResetChipLocked(Ctx) &&
               GslStartupChipLocked(Ctx);
    } else {
        fwOk = FALSE;
    }
    if (fwOk) {
        ULONG attempt;
        diagStatus = 6u;
        for (attempt = 0u; attempt < 5u; attempt++) {
            if (!MagiTouchSleepMsCancelable(Ctx, 30u)) {
                break;
            }
            if (RkI2cReadBytesLocked(Ctx, GSL3673_I2C_ADDR, GSL_REG_CHECK, b0Buf, 4u)) {
                b0Magic = (ULONG)b0Buf[0] |
                          ((ULONG)b0Buf[1] << 8) |
                          ((ULONG)b0Buf[2] << 16) |
                          ((ULONG)b0Buf[3] << 24);
                if (b0Magic == GSL_RUNNING_MAGIC) {
                    Ctx->FirmwareLoaded     = TRUE;
                    Ctx->ConsecutiveErrors  = 0u;
                    Ctx->RetryCount         = 0u;
                    Ctx->PollsSinceEsdCheck = 0u;
                    diagStatus = 0u;
                    break;
                }
            }
        }
    }

finish:
    if (!Ctx->FirmwareLoaded) {
        /* Leave touch IC in low-power reset and account EVERY failure path against MAGI_TOUCH_MAX_RETRIES. */
        RkGpio0SetOutput(Ctx, GSL3673_RST_PIN, FALSE);
        if (MagiTouchIsD0Active(Ctx)) {
            Ctx->RetryCount++;
        }
    }

    if (MagiTouchIsD0Active(Ctx)) {
        MagiTouchRecordDiagLocked(Ctx, diagStatus, fwDone, b0Magic);
    }
}

static VOID MagiTouchFwWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE           dev = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PMAGI_TOUCH_DEV_CTX ctx = MagiTouchGetCtx(dev);
    BOOLEAN             shouldPoll = FALSE;
    BOOLEAN             exhausted  = FALSE;
    ULONG               nextMs     = MAGI_TOUCH_RETRY_DELAY_MS;

    if (!ctx || !ctx->I2cLock || !MagiTouchIsD0Active(ctx)) {
        return;
    }

    WdfWaitLockAcquire(ctx->I2cLock, NULL);
    if (MagiTouchIsD0Active(ctx) && !ctx->FirmwareLoaded) {
        GslDownloadFirmwareLocked(ctx);
    }
    if (ctx->FirmwareLoaded) {
        shouldPoll = TRUE;
        nextMs     = MAGI_TOUCH_POLL_IDLE_MS;
    } else if (ctx->RetryCount < MAGI_TOUCH_MAX_RETRIES) {
        /* Single direct 2 s timer delay before next retry (zero dummy 250 ms polling ticks). */
        shouldPoll = TRUE;
        nextMs     = MAGI_TOUCH_RETRY_DELAY_MS;
    } else if (MagiTouchIsD0Active(ctx)) {
        exhausted = TRUE;
    }
    WdfWaitLockRelease(ctx->I2cLock);

    if (exhausted && MagiTouchIsD0Active(ctx)) {
        WdfDeviceSetFailed(ctx->Device, WdfDeviceFailedNoRestart);
        return;
    }

    /* Never nest PollLock inside I2cLock. Arm PollTimer only while D0Active == 1 and retries remain. */
    if (shouldPoll && ctx->PollLock) {
        WdfWaitLockAcquire(ctx->PollLock, NULL);
        if (MagiTouchIsD0Active(ctx) && ctx->PollTimer) {
            (VOID)WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(nextMs));
        }
        WdfWaitLockRelease(ctx->PollLock);
    }
}

static VOID MagiTouchGetFeature(
    _In_ PVOID VhfClientContext,
    _In_ VHFOPERATIONHANDLE VhfOperationHandle,
    _In_opt_ PVOID VhfOperationContext,
    _In_ PHID_XFER_PACKET HidTransferPacket)
{
    UNREFERENCED_PARAMETER(VhfClientContext);
    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket &&
        HidTransferPacket->reportBuffer != NULL &&
        HidTransferPacket->reportId == MAGI_TOUCH_FEATURE_MAX_ID &&
        HidTransferPacket->reportBufferLen >= 2u) {
        if (HidTransferPacket->reportBufferLen > 2u) {
            RtlZeroMemory(HidTransferPacket->reportBuffer + 2, HidTransferPacket->reportBufferLen - 2u);
        }
        HidTransferPacket->reportBuffer[0]  = MAGI_TOUCH_FEATURE_MAX_ID;
        HidTransferPacket->reportBuffer[1]  = (UCHAR)MAGI_TOUCH_MAX_CONTACTS;
        HidTransferPacket->reportBufferLen  = 2u;
        VhfAsyncOperationComplete(VhfOperationHandle, STATUS_SUCCESS);
        return;
    }

    VhfAsyncOperationComplete(VhfOperationHandle, STATUS_INVALID_DEVICE_REQUEST);
}

static VOID MagiTouchPollTimer(_In_ WDFTIMER Timer)
{
    WDFDEVICE               dev = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PMAGI_TOUCH_DEV_CTX     ctx = MagiTouchGetCtx(dev);
    UCHAR                   raw[44];
    magi_touch_tracker_t    nextTracker;
    magi_hid_touch_report_t report;
    HID_XFER_PACKET         pkt;
    ULONG                   nextMs = MAGI_TOUCH_POLL_IDLE_MS;
    BOOLEAN                 frameOk = FALSE;
    BOOLEAN                 needReload = FALSE;
    BOOLEAN                 shouldRearm = TRUE;
    BOOLEAN                 exhausted = FALSE;

    if (!ctx || !ctx->I2cLock || !ctx->VhfHandle || !ctx->VhfStarted || !ctx->I2cBase || !MagiTouchIsD0Active(ctx)) {
        return;
    }

    WdfWaitLockAcquire(ctx->I2cLock, NULL);
    if (!MagiTouchIsD0Active(ctx)) {
        WdfWaitLockRelease(ctx->I2cLock);
        return;
    }

    /* Direct retry trigger when armed by FwWorkItem after MAGI_TOUCH_RETRY_DELAY_MS. */
    if (!ctx->FirmwareLoaded) {
        if (ctx->RetryCount < MAGI_TOUCH_MAX_RETRIES) {
            needReload  = TRUE;
            shouldRearm = FALSE;
        } else {
            shouldRearm = FALSE;
            exhausted   = TRUE;
        }
        WdfWaitLockRelease(ctx->I2cLock);
        goto dispatch;
    }

    /* Periodic ESD liveness check BEFORE submitting 0x80 touch data so ESD-corrupted packets
     * can never synthesize a phantom tap before reload. */
    if (ctx->PollsSinceEsdCheck < MAGI_TOUCH_ESD_POLL_TICKS) {
        ctx->PollsSinceEsdCheck++;
    }
    if (ctx->PollsSinceEsdCheck >= MAGI_TOUCH_ESD_POLL_TICKS) {
        UCHAR b0Buf[4] = { 0u, 0u, 0u, 0u };
        ULONG b0Magic  = 0u;
        if (!RkI2cReadBytesLocked(ctx, GSL3673_I2C_ADDR, GSL_REG_CHECK, b0Buf, 4u)) {
            goto read_failed;
        }
        ctx->PollsSinceEsdCheck = 0u;
        b0Magic = (ULONG)b0Buf[0] |
                  ((ULONG)b0Buf[1] << 8) |
                  ((ULONG)b0Buf[2] << 16) |
                  ((ULONG)b0Buf[3] << 24);
        if (b0Magic != GSL_RUNNING_MAGIC) {
            ctx->HealthyEsdChecks = 0u;
            MagiTouchEmitAllLiftOffLocked(ctx, TRUE);
            ctx->FirmwareLoaded = FALSE;
            if (ctx->RetryCount < MAGI_TOUCH_MAX_RETRIES &&
                ctx->EsdReloadCount < MAGI_TOUCH_MAX_ESD_RELOADS) {
                ctx->EsdReloadCount++;
                needReload  = TRUE;
                shouldRearm = FALSE;
            } else {
                shouldRearm = FALSE;
                exhausted   = TRUE;
            }
            WdfWaitLockRelease(ctx->I2cLock);
            goto dispatch;
        } else if (ctx->EsdReloadCount > 0u) {
            /* Decay EsdReloadCount after sustained healthy operation while keeping rapid flapping capped. */
            ctx->HealthyEsdChecks++;
            if (ctx->HealthyEsdChecks >= MAGI_TOUCH_ESD_HEALTHY_DECAY) {
                ctx->HealthyEsdChecks = 0u;
                ctx->EsdReloadCount--;
            }
        }
    }

    if (RkI2cReadBytesLocked(ctx, GSL3673_I2C_ADDR, GSL_REG_DATA, raw, sizeof(raw))) {
        nextTracker = ctx->Tracker;
        if (magi_touch_parse_gsl_packet(raw, MagiTouchNowScanTime100Us(), &nextTracker, &report)) {
            frameOk = TRUE;
            ctx->ConsecutiveErrors = 0u;
            if (report.contact_count > 0u) {
                NTSTATUS vhfSt;
                nextMs              = MAGI_TOUCH_POLL_ACTIVE_MS;
                pkt.reportBuffer    = (PUCHAR)&report;
                pkt.reportBufferLen = sizeof(report);
                pkt.reportId        = MAGI_TOUCH_REPORT_ID;
                vhfSt               = VhfReadReportSubmit(ctx->VhfHandle, &pkt);
                if (NT_SUCCESS(vhfSt)) {
                    ctx->Tracker = nextTracker;
                    ctx->TouchSubmits++;
                    ctx->VhfLastErr = 0u;
                } else {
                    ctx->VhfLastErr = (ULONG)vhfSt;
                }
                MagiTouchRecordSubmitDiagLocked(ctx);
            } else {
                ctx->Tracker = nextTracker;
                nextMs       = MAGI_TOUCH_POLL_IDLE_MS;
            }
        }
    }

read_failed:
    if (!frameOk) {
        ctx->ConsecutiveErrors++;
        if (ctx->ConsecutiveErrors >= MAGI_TOUCH_ERR_BACKOFF_LIM) {
            MagiTouchEmitAllLiftOffLocked(ctx, FALSE);
            nextMs = MAGI_TOUCH_POLL_BACKOFF_MS;
        }
        if (ctx->ConsecutiveErrors >= MAGI_TOUCH_ERR_RECOVER_LIM) {
            MagiTouchEmitAllLiftOffLocked(ctx, TRUE);
            ctx->FirmwareLoaded    = FALSE;
            ctx->HealthyEsdChecks  = 0u;
            ctx->ConsecutiveErrors = MAGI_TOUCH_ERR_BACKOFF_LIM;
            if (ctx->RetryCount < MAGI_TOUCH_MAX_RETRIES &&
                ctx->EsdReloadCount < MAGI_TOUCH_MAX_ESD_RELOADS) {
                ctx->EsdReloadCount++;
                needReload  = TRUE;
                shouldRearm = FALSE;
            } else {
                shouldRearm = FALSE;
                exhausted   = TRUE;
            }
        }
    }
    WdfWaitLockRelease(ctx->I2cLock);

dispatch:
    if (exhausted && MagiTouchIsD0Active(ctx)) {
        WdfDeviceSetFailed(ctx->Device, WdfDeviceFailedNoRestart);
        return;
    }

    /* Guard BOTH WdfWorkItemEnqueue and WdfTimerStart under PollLock against D0Exit/ReleaseHardware. */
    if (ctx->PollLock) {
        WdfWaitLockAcquire(ctx->PollLock, NULL);
        if (MagiTouchIsD0Active(ctx)) {
            if (needReload && ctx->FwWorkItem) {
                WdfWorkItemEnqueue(ctx->FwWorkItem);
            } else if (shouldRearm) {
                (VOID)WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(nextMs));
            }
        }
        WdfWaitLockRelease(ctx->PollLock);
    }
}

static VOID MagiTouchCleanupMmio(_Inout_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    if (Ctx->I2cBase) {
        MmUnmapIoSpace((PVOID)Ctx->I2cBase, Ctx->I2cLen);
        Ctx->I2cBase = NULL;
    }
    Ctx->I2cLen = 0u;
    if (Ctx->CruBase) {
        MmUnmapIoSpace((PVOID)Ctx->CruBase, 0x1000u);
        Ctx->CruBase = NULL;
    }
    if (Ctx->Gpio0Base) {
        MmUnmapIoSpace((PVOID)Ctx->Gpio0Base, 0x1000u);
        Ctx->Gpio0Base = NULL;
    }
    if (Ctx->Gpio0IocBase) {
        MmUnmapIoSpace((PVOID)Ctx->Gpio0IocBase, 0x1000u);
        Ctx->Gpio0IocBase = NULL;
    }
    Ctx->IsRk3562Hw         = FALSE;
    Ctx->FirmwareLoaded     = FALSE;
    Ctx->ConsecutiveErrors  = 0u;
    Ctx->RetryCount         = 0u;
    Ctx->EsdReloadCount     = 0u;
    Ctx->HealthyEsdChecks   = 0u;
    Ctx->PollsSinceEsdCheck = 0u;
    RtlZeroMemory(&Ctx->Tracker, sizeof(Ctx->Tracker));
}

static NTSTATUS MagiTouchPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_TOUCH_DEV_CTX ctx = MagiTouchGetCtx(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG i;
    NTSTATUS status;
    PHYSICAL_ADDRESS phys;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    /* Prefer exact RK3562 I2C2 BAR (0xFFA10000) across multi-descriptor _CRS layouts,
     * falling back to the first 4-byte-aligned >= 0x220 memory descriptor if absent. */
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR chosen = NULL;
        for (i = 0u; i < count; i++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
            if (desc &&
                desc->Type == CmResourceTypeMemory &&
                desc->u.Memory.Length >= 0x220u &&
                (desc->u.Memory.Start.QuadPart & 3LL) == 0LL) {
                if (desc->u.Memory.Start.QuadPart == 0xFFA10000LL) {
                    chosen = desc;
                    break;
                }
                if (!chosen) {
                    chosen = desc;
                }
            }
        }
        if (chosen) {
            ctx->I2cBase = (volatile UCHAR *)MmMapIoSpaceEx(
                chosen->u.Memory.Start,
                chosen->u.Memory.Length,
                PAGE_READWRITE | PAGE_NOCACHE);
            ctx->I2cLen     = ctx->I2cBase ? chosen->u.Memory.Length : 0u;
            ctx->IsRk3562Hw = (ctx->I2cBase != NULL && chosen->u.Memory.Start.QuadPart == 0xFFA10000LL) ? TRUE : FALSE;
        }
    }

    if (!ctx->I2cBase) {
        MagiTouchCleanupMmio(ctx);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (ctx->IsRk3562Hw) {
        phys.QuadPart = (LONGLONG)RK3562_CRU_PHYS;
        ctx->CruBase = (volatile UCHAR *)MmMapIoSpaceEx(phys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        if (!ctx->CruBase) {
            MagiTouchCleanupMmio(ctx);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        phys.QuadPart = (LONGLONG)RK_GPIO0_BASE;
        ctx->Gpio0Base = (volatile UCHAR *)MmMapIoSpaceEx(phys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        if (!ctx->Gpio0Base) {
            MagiTouchCleanupMmio(ctx);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        phys.QuadPart = (LONGLONG)RK3562_GPIO0_IOC_PHYS;
        ctx->Gpio0IocBase = (volatile UCHAR *)MmMapIoSpaceEx(phys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        if (!ctx->Gpio0IocBase) {
            MagiTouchCleanupMmio(ctx);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    if (!ctx->VhfStarted && ctx->VhfHandle) {
        status = VhfStart(ctx->VhfHandle);
        if (!NT_SUCCESS(status)) {
            MagiTouchCleanupMmio(ctx);
            return status;
        }
        ctx->VhfStarted = TRUE;
    }

    return STATUS_SUCCESS;
}

static VOID MagiTouchStopAsyncWorkers(_Inout_ PMAGI_TOUCH_DEV_CTX Ctx)
{
    /* Publish D0Active=0 and cancel pending timer under PollLock FIRST so neither callback can re-arm the other. */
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

    /* Drain PollTimer synchronously BEFORE flushing FwWorkItem so no late timer tick can enqueue FwWorkItem. */
    if (Ctx->PollTimer) {
        WdfTimerStop(Ctx->PollTimer, TRUE);
    }
    if (Ctx->FwWorkItem) {
        WdfWorkItemFlush(Ctx->FwWorkItem);
    }
}

static NTSTATUS MagiTouchReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PMAGI_TOUCH_DEV_CTX ctx = MagiTouchGetCtx(Device);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    MagiTouchStopAsyncWorkers(ctx);
    MagiTouchCleanupMmio(ctx);
    return STATUS_SUCCESS;
}

static NTSTATUS MagiTouchD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PMAGI_TOUCH_DEV_CTX ctx = MagiTouchGetCtx(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    if (ctx && ctx->I2cBase && ctx->I2cLock && ctx->PollLock) {
        WdfWaitLockAcquire(ctx->I2cLock, NULL);
        ctx->ConsecutiveErrors  = 0u;
        ctx->RetryCount         = 0u;
        ctx->EsdReloadCount     = 0u;
        ctx->HealthyEsdChecks   = 0u;
        ctx->PollsSinceEsdCheck = 0u;
        RtlZeroMemory(&ctx->Tracker, sizeof(ctx->Tracker));
        WdfWaitLockRelease(ctx->I2cLock);

        WdfWaitLockAcquire(ctx->PollLock, NULL);
        InterlockedExchange(&ctx->D0Active, 1);
        /* Offload firmware load/download off synchronous D0Entry to avoid S3/S4/boot storage deadlock. */
        if (ctx->FwWorkItem) {
            WdfWorkItemEnqueue(ctx->FwWorkItem);
        }
        WdfWaitLockRelease(ctx->PollLock);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MagiTouchD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PMAGI_TOUCH_DEV_CTX ctx = MagiTouchGetCtx(Device);
    UNREFERENCED_PARAMETER(TargetState);

    if (ctx) {
        MagiTouchStopAsyncWorkers(ctx);

        if (ctx->I2cLock) {
            WdfWaitLockAcquire(ctx->I2cLock, NULL);
        }
        /* Release any active touches in Windows HID and unconditionally clear Tracker before reset. */
        MagiTouchEmitAllLiftOffLocked(ctx, TRUE);
        RtlZeroMemory(&ctx->Tracker, sizeof(ctx->Tracker));
        RkGpio0SetOutput(ctx, GSL3673_RST_PIN, FALSE);
        ctx->FirmwareLoaded     = FALSE;
        ctx->ConsecutiveErrors  = 0u;
        ctx->PollsSinceEsdCheck = 0u;
        if (ctx->I2cLock) {
            WdfWaitLockRelease(ctx->I2cLock);
        }
    }
    return STATUS_SUCCESS;
}

static VOID MagiTouchDeviceCleanup(_In_ WDFOBJECT DeviceObject)
{
    PMAGI_TOUCH_DEV_CTX ctx = MagiTouchGetCtx((WDFDEVICE)DeviceObject);
    if (!ctx) {
        return;
    }
    if (ctx->VhfHandle) {
        VhfDelete(ctx->VhfHandle, TRUE);
        ctx->VhfHandle  = NULL;
        ctx->VhfStarted = FALSE;
    }
    if (ctx->I2cWaitTimer) {
        (VOID)ExDeleteTimer(ctx->I2cWaitTimer, TRUE, TRUE, NULL);
        ctx->I2cWaitTimer = NULL;
    }
    if (ctx->FwBuf) {
        ExFreePoolWithTag(ctx->FwBuf, MAGI_TOUCH_POOL_TAG);
        ctx->FwBuf        = NULL;
        ctx->FwEntryCount = 0u;
        ctx->FwCached     = FALSE;
    }
}

static NTSTATUS MagiTouchDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attrs;
    WDF_TIMER_CONFIG             tcfg;
    WDF_WORKITEM_CONFIG          wcfg;
    VHF_CONFIG                   vhfCfg;
    WDFDEVICE                    device;
    PMAGI_TOUCH_DEV_CTX          ctx;
    NTSTATUS                     status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = MagiTouchPrepareHardware;
    pnp.EvtDeviceReleaseHardware = MagiTouchReleaseHardware;
    pnp.EvtDeviceD0Entry         = MagiTouchD0Entry;
    pnp.EvtDeviceD0Exit          = MagiTouchD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, MAGI_TOUCH_DEV_CTX);
    attrs.EvtCleanupCallback = MagiTouchDeviceCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = MagiTouchGetCtx(device);
    ctx->Device = device;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->PollLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->I2cLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT(&tcfg, MagiTouchPollTimer);
    tcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&tcfg, &attrs, &ctx->PollTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_WORKITEM_CONFIG_INIT(&wcfg, MagiTouchFwWorkItem);
    wcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWorkItemCreate(&wcfg, &attrs, &ctx->FwWorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx->I2cWaitTimer = ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION | EX_TIMER_NOTIFICATION);
    if (!ctx->I2cWaitTimer) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Create VHF handle in EvtDriverDeviceAdd; deleted cleanly in EvtDeviceCleanupCallback. */
    VHF_CONFIG_INIT(
        &vhfCfg,
        WdfDeviceWdmGetDeviceObject(device),
        (USHORT)g_MagiTouchHidReportDescLen,
        (PUCHAR)g_MagiTouchHidReportDesc);
    vhfCfg.VendorID                       = 0x2808u; /* Silead */
    vhfCfg.ProductID                      = 0x3673u; /* GSL3673 */
    vhfCfg.VersionNumber                  = 0x0100u;
    vhfCfg.VhfClientContext               = ctx;
    vhfCfg.EvtVhfAsyncOperationGetFeature = MagiTouchGetFeature;

    status = VhfCreate(&vhfCfg, &ctx->VhfHandle);
    return status;
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&cfg, MagiTouchDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
