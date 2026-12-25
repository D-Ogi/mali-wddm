/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room hardware register definitions and pure-C Volume-Up 5-click
 * role-switch gesture state machine for RK3562 (DOOGEE U10) USB DRD.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Synopsys DWC3 USB DRD controller (ACPI\RKCP0D10, USB0).
 * Full BAR is 0xFE500000 (4 MB); magiusbrole maps the 4 KB page at 0xFE50C000
 * and accesses strictly DWC3 global/device registers at +0x110..+0x70C
 * (abs 0xC110..0xC70C), never touching xHCI operational registers below 0xC100. */
#define MAGI_DWC3_GLOBAL_PHYS        0xFE50C000ULL
#define MAGI_DWC3_GLOBAL_LEN         0x00001000u

/* Offsets relative to MAGI_DWC3_GLOBAL_PHYS (0xFE50C000). */
#define MAGI_DWC3_OFF_GCTL           0x0110u /* abs +0xC110 */
#define MAGI_DWC3_OFF_GSTS           0x0118u /* abs +0xC118 */
#define MAGI_DWC3_OFF_GUSB2PHYCFG0   0x0200u /* abs +0xC200 */
#define MAGI_DWC3_OFF_GUSB3PIPECTL0  0x02C0u /* abs +0xC2C0 */
#define MAGI_DWC3_OFF_GFLADJ         0x0630u /* abs +0xC630 */
#define MAGI_DWC3_OFF_GEVNTADRLO0    0x0400u /* abs +0xC400 */
#define MAGI_DWC3_OFF_GEVNTADRHI0    0x0404u /* abs +0xC404 */
#define MAGI_DWC3_OFF_GEVNTSIZ0      0x0408u /* abs +0xC408 */
#define MAGI_DWC3_OFF_GEVNTCOUNT0    0x040Cu /* abs +0xC40C */
#define MAGI_DWC3_OFF_DCFG           0x0700u /* abs +0xC700 */
#define MAGI_DWC3_OFF_DCTL           0x0704u /* abs +0xC704 */
#define MAGI_DWC3_OFF_DEVTEN         0x0708u /* abs +0xC708 */
#define MAGI_DWC3_OFF_DSTS           0x070Cu /* abs +0xC70C */

/* DWC3 bitfield constants. */
#define MAGI_DWC3_GCTL_DSBLCLKGTNG   (1u << 0)
#define MAGI_DWC3_GCTL_SCALEDOWN_MASK (0x3u << 4)
#define MAGI_DWC3_GCTL_CORESOFTRESET (1u << 11)
#define MAGI_DWC3_GCTL_PRTCAP_SHIFT  12u
#define MAGI_DWC3_GCTL_PRTCAP_MASK   (0x3u << MAGI_DWC3_GCTL_PRTCAP_SHIFT)
#define MAGI_DWC3_GCTL_PRTCAP_HOST   1u
#define MAGI_DWC3_GCTL_PRTCAP_DEVICE 2u
#define MAGI_DWC3_GCTL_PRTCAP_OTG    3u
#define MAGI_DWC3_GCTL_U2RSTECN      (1u << 16)
#define MAGI_DWC3_GSTS_CURMOD_MASK   0x3u
#define MAGI_DWC3_GSTS_CURMOD_DEVICE 0u
#define MAGI_DWC3_GUSB2PHYCFG_PHYIF           (1u << 3)
#define MAGI_DWC3_GUSB2PHYCFG_SUSPHY          (1u << 6)
#define MAGI_DWC3_GUSB2PHYCFG_ENBLSLPM        (1u << 8)
#define MAGI_DWC3_GUSB2PHYCFG_USBTRDTIM_MASK  (0xFu << 10)
#define MAGI_DWC3_GUSB2PHYCFG_USBTRDTIM_SHIFT 10u
#define MAGI_DWC3_GUSB2PHYCFG_USBTRDTIM_16BIT 5u
#define MAGI_DWC3_GUSB2PHYCFG_USBTRDTIM_8BIT  9u
#define MAGI_DWC3_GUSB2PHYCFG_PHYSOFTRST      (1u << 31)
#define MAGI_DWC3_GUSB3PIPECTL_SUSPHY         (1u << 17)
#define MAGI_DWC3_GUSB3PIPECTL_DISRXDETINP3   (1u << 28)
#define MAGI_DWC3_GUSB3PIPECTL_PHYSOFTRST     (1u << 31)
#define MAGI_DWC3_GFLADJ_30MHZ_MASK           0x3Fu
#define MAGI_DWC3_GFLADJ_30MHZ_SDBND_SEL      (1u << 7)
#define MAGI_DWC3_GFLADJ_30MHZ_DEFAULT        0x20u

/* RK3562 USB2PHY GRF (0xFF090000, 4 KB, HIWORD_UPDATE upper-16-bit write-mask). */
#define MAGI_USBPHY_GRF_PHYS             0xFF090000ULL
#define MAGI_USBPHY_GRF_LEN              0x00001000u
#define RK3562_USB2PHY_CON0_OTG_SUS      0x0100u     /* [8:0] OTG phy_sus (0=UTMI active, 0x1d1=suspend) */
#define RK3562_USB2PHY_OTG_SUS_MASK      0x01FFu
#define RK3562_USB2PHY_OTG_RESUME_VAL    0x01FF0000u /* HIWORD mask 0x01FF, value 0x0000 */
#define RK3562_USB2PHY_CON2_CLKOUT       0x0108u     /* [4] clkout_ctl (0=480MHz ON, 1=OFF) */
#define RK3562_USB2PHY_CLKOUT_MASK       0x0010u
#define RK3562_USB2PHY_CLKOUT_ENABLE_VAL 0x00100000u /* HIWORD mask 0x0010, value 0x0000 */
#define MAGI_DWC3_GEVNTSIZ_INTMASK   (1u << 31)
#define MAGI_DWC3_GEVNTCOUNT_MASK    ((1u << 31) | 0xFFFFu)
#define MAGI_DWC3_DCFG_DEVSPD_MASK   0x7u
#define MAGI_DWC3_DCFG_DEVSPD_HS     0u
#define MAGI_DWC3_DCTL_RUN_STOP      (1u << 31)
#define MAGI_DWC3_DCTL_CSFTRST       (1u << 30)
#define MAGI_DWC3_DCTL_KEEP_CONNECT  (1u << 19)
#define MAGI_DWC3_DCTL_ULSTCHNG_MASK (0xFu << 5)
#define MAGI_DWC3_DSTS_DEVCTRLHLT    (1u << 22)

/* RK3562 I2C0 (rockchip,rk3399-i2c v1 @ 0xFF200000, already clocked/muxed by U-Boot). */
#define MAGI_I2C0_PHYS               0xFF200000ULL
#define MAGI_I2C0_LEN                0x00001000u
#define RK_I2C_CON                   0x0000u
#define RK_I2C_CLKDIV                0x0004u
#define RK_I2C_MRXADDR               0x0008u
#define RK_I2C_MRXRADDR              0x000Cu
#define RK_I2C_MTXCNT                0x0010u
#define RK_I2C_MRXCNT                0x0014u
#define RK_I2C_IEN                   0x0018u
#define RK_I2C_IPD                   0x001Cu
#define RK_I2C_IPD_ALL               0x007Fu
#define RK_I2C_TXDATA_BASE           0x0100u
#define RK_I2C_RXDATA_BASE           0x0200u
#define RK_I2C_CON_TUNING_MASK       0x0000F700u
#define RK_I2C0_CLKDIV_FALLBACK      0x003F003Fu

/* RK817 PMIC on I2C0 (7-bit address 0x20).
 * HARD SAFETY RULE: NEVER write any RK817 register other than 0xB4 with
 * 0x44 (OTG_SWITCH ON) or 0x40 (OTG_SWITCH OFF). Register 0xF0 is read-only. */
#define MAGI_RK817_I2C_ADDR          0x20u
#define MAGI_RK817_REG_POWER_EN3     0xB4u
#define MAGI_RK817_OTG_SWITCH_ON     0x44u /* BIT6 write-mask | BIT2 OTG_SWITCH=1 */
#define MAGI_RK817_OTG_SWITCH_OFF    0x40u /* BIT6 write-mask | BIT2 OTG_SWITCH=0 */
#define MAGI_RK817_REG_SYS_STS       0xF0u /* Read-only System Status register */
#define MAGI_RK817_SYS_STS_PLUG_IN   0x40u /* BIT6: external VBUS / charger present */

/* HUSB320 Type-C CC controller on I2C0 (7-bit address 0x21). */
#define MAGI_HUSB320_I2C_ADDR            0x21u
#define MAGI_HUSB320_REG_PORTROLE        0x03u
#define MAGI_HUSB320_PORTROLE_MASK       0x37u /* Mutable role bits: [5:4] TRY + [2:0] DRP/SNK/SRC */
#define MAGI_HUSB320_PORTROLE_SRC        0x01u /* Host / Source / DFP (Rp pull-up) */
#define MAGI_HUSB320_PORTROLE_SNK        0x02u /* Device / Sink / UFP (Rd pull-down) */
#define MAGI_HUSB320_REG_CONTROL         0x04u /* CONTROL: [2:1] HOST_CUR, [0] INT_MASK */
#define MAGI_HUSB320_CTRL_HOST_CUR_MASK  0x06u /* [2:1]: 00=rsvd, 01=80uA, 10=180uA(1.5A), 11=330uA */
#define MAGI_HUSB320_CTRL_HOST_CUR_1500  0x04u /* 10b = 1.5 A Rp (DOOGEE U10 dfp_power=2) */
#define MAGI_HUSB320_CTRL_INT_MASK       0x01u /* [0]: 1 = mask all INT_N interrupts (polled mode) */
#define MAGI_HUSB320_CTRL_CFG_MASK       (MAGI_HUSB320_CTRL_HOST_CUR_MASK | MAGI_HUSB320_CTRL_INT_MASK)
#define MAGI_HUSB320_CTRL_CFG_VALUE      (MAGI_HUSB320_CTRL_HOST_CUR_1500 | MAGI_HUSB320_CTRL_INT_MASK)
#define MAGI_HUSB320_REG_CONTROL1        0x05u /* CONTROL1: [4] AUTO_SNK_EN, [3] ENABLE, [2:0] TCCDEB */
#define MAGI_HUSB320_CTRL1_AUTO_SNK_EN   0x10u /* [4]: 0 = disable weak-VDD auto-sink override */
#define MAGI_HUSB320_CTRL1_ENABLE        0x08u /* [3]: 1 = enable I2C mode (0 = I2CDisable POR default) */
#define MAGI_HUSB320_CTRL1_CFG_MASK      (MAGI_HUSB320_CTRL1_AUTO_SNK_EN | MAGI_HUSB320_CTRL1_ENABLE)
#define MAGI_HUSB320_CTRL1_CFG_VALUE     MAGI_HUSB320_CTRL1_ENABLE
#define MAGI_HUSB320_REG_STATUS          0x11u /* Read-only STATUS register */
#define MAGI_HUSB320_STATUS_ATTACH       0x01u /* BIT0: 1 = attached state, 0 = unattached */
#define MAGI_HUSB320_STATUS_VSAFE0V      0x40u /* BIT6: 1 = VBUS at vSafe0V, 0 = not vSafe0V */
#define MAGI_HUSB320_REG_TYPE            0x13u /* Read-only TYPE register */
#define MAGI_HUSB320_TYPE_SOURCE         0x08u /* BIT3: 1 = Attached.SRC (debounced Sink Rd) */

/* RK3562 SARADC v2 (0xFF730000) and PERI_CRU (0xFF130000). */
#define MAGI_SARADC_PHYS             0xFF730000ULL
#define MAGI_SARADC_LEN              0x00001000u
#define MAGI_PERI_CRU_PHYS           0xFF130000ULL
#define MAGI_PERI_CRU_LEN            0x00001000u

#define RK3562_PERI_CRU_CLK_SARADC   0x01B8u
#define RK3562_PERI_CRU_CLK_1MHZ     0x0FFF0017u
#define RK3562_PERI_CRU_SRST_SARADC  0x0440u
#define RK3562_PERI_CRU_SRST_ASSERT  0x00100010u
#define RK3562_PERI_CRU_SRST_RELEASE 0x00100000u

#define RK3562_SARADC_CONV_CON       0x0000u
#define RK3562_SARADC_T_PD_SOC       0x0004u
#define RK3562_SARADC_T_DAS_SOC      0x000Cu
#define RK3562_SARADC_END_INT_EN     0x0104u
#define RK3562_SARADC_END_INT_ST     0x0110u
#define RK3562_SARADC_DATA1          0x0124u
#define RK3562_SARADC_START_CH1      0x003F0031u
#define RK3562_SARADC_STOP_CH1       0x00300000u
#define RK3562_SARADC_INT_UNMASK     0x00010001u
#define RK3562_SARADC_INT_MASK       0x00010000u

/* Verified DOOGEE U10 SARADC Ch1 thresholds (10-bit 0..1023). */
#define MAGI_ADC_MAX_VALID           1023u
#define MAGI_ADC_VOLUP_MAX           250u
#define MAGI_ADC_VOLDOWN_MIN         550u
#define MAGI_ADC_VOLDOWN_MAX         850u
#define MAGI_ADC_KEYUP_MIN           900u
#define MAGI_ADC_INVALID             0xFFFFu

/* Volume-Up 5x quick-click role-switch detector timing parameters. */
#define MAGI_VOLUP_CLICKS_REQUIRED   5u
#define MAGI_VOLUP_WINDOW_MS         3500u
#define MAGI_VOLUP_MAX_HOLD_MS       1500u
#define MAGI_VOLUP_COOLDOWN_MS       1500u

typedef enum magi_usb_role {
    MAGI_USB_ROLE_NONE     = 0,
    MAGI_USB_ROLE_HOST     = 1,
    MAGI_USB_ROLE_FUNCTION = 2
} magi_usb_role_t;

typedef struct magi_volup_detector {
    uint32_t click_count;
    uint64_t window_start_ms;
    uint64_t press_start_ms;
    uint64_t cooldown_until_ms;
    bool     pressed;
    bool     wait_release_after_reject;
    bool     in_cooldown;
    bool     held_during_cooldown;
} magi_volup_detector_t;

void magi_volup_detector_init(magi_volup_detector_t * det);

/* Feed one SARADC Ch1 sample at monotonic timestamp now_ms.
 * Returns true strictly once when 5 quick press+release Vol Up cycles complete
 * within MAGI_VOLUP_WINDOW_MS, then enters MAGI_VOLUP_COOLDOWN_MS cooldown. */
bool magi_volup_detector_update(
    magi_volup_detector_t * det,
    uint32_t adc_raw,
    uint64_t now_ms);

/* Alternate between Host and Function roles (None defaults to Host). */
magi_usb_role_t magi_usb_role_toggle(magi_usb_role_t current_role);

/* Auto-DRP debounce threshold: 3 consecutive ~120 ms I2C0 polls (~360 ms). */
#define MAGI_AUTODRP_DEBOUNCE_TICKS  3u

typedef struct magi_usb_autodrp_state {
    uint8_t consecutive_matches;
    bool    user_override;
} magi_usb_autodrp_state_t;

magi_usb_role_t magi_usb_initial_role(bool external_vbus_present);
void magi_usb_autodrp_init(magi_usb_autodrp_state_t * state);
void magi_usb_autodrp_reset_debounce(magi_usb_autodrp_state_t * state);
void magi_usb_autodrp_set_user_override(magi_usb_autodrp_state_t * state, bool override_active);
magi_usb_role_t magi_usb_autodrp_update(
    magi_usb_autodrp_state_t * state,
    magi_usb_role_t current_role,
    bool host_vbus_active,
    bool external_vbus_present);

