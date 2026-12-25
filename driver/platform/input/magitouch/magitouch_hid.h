/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room Silead GSL3673 (800x1280) I2C multi-touch decoder and Windows 11
 * Precision Multi-Touch HID Report Descriptor + Input Report builder.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define MAGI_TOUCH_MAX_CONTACTS   10u
#define MAGI_TOUCH_MAX_CONTACT_ID 15u
#define MAGI_TOUCH_MAX_X          799u
#define MAGI_TOUCH_MAX_Y          1279u
/* DOOGEE U10 GSL3673 raw sensor matrix: 14 drive ch * 64 = 896, 26 sense ch * 64 = 1664. */
#define MAGI_TOUCH_RAW_MAX_X      896u
#define MAGI_TOUCH_RAW_MAX_Y      1664u
/* Max squared pixel travel per frame (~240 px in 10 ms) for GSL_NOID nearest-neighbor ID matching. */
#define MAGI_TOUCH_NN_MAX_DIST_SQ (240u * 240u)
#define MAGI_TOUCH_REPORT_ID      0x01u
#define MAGI_TOUCH_FEATURE_MAX_ID 0x02u

/* RK3562 I2C2 (rockchip,rk3399-i2c v1 @ 0xFFA10000) register offsets. */
#define RK_I2C_CON                0x0000u
#define RK_I2C_CLKDIV             0x0004u
#define RK_I2C_MRXADDR            0x0008u
#define RK_I2C_MRXRADDR           0x000Cu
#define RK_I2C_MTXCNT             0x0010u
#define RK_I2C_MRXCNT             0x0014u
#define RK_I2C_IEN                0x0018u
#define RK_I2C_IPD                0x001Cu
#define RK_I2C_IPD_ALL            0x007Fu /* W1C bits [6:0] per rk3399-i2c v1; bit 7 reserved */
#define RK_I2C_TXDATA_BASE        0x0100u
#define RK_I2C_RXDATA_BASE        0x0200u

/* RK3562 GPIO0 (rockchip,gpio-bank v2 @ 0xFF260000), CRU (0xFF100000), and PMU/GPIO0 IOC (0xFF080000). */
#define RK_GPIO0_BASE             0xFF260000ULL
#define RK_GPIO_SWPORT_DR_L       0x0000u
#define RK_GPIO_SWPORT_DR_H       0x0004u
#define RK_GPIO_SWPORT_DDR_L      0x0008u
#define RK_GPIO_SWPORT_DDR_H      0x000Cu
#define RK_GPIO_EXT_PORT          0x0070u

/* Verified from DOOGEE U10 rk-kernel.dtb (/i2c@ffa10000, /pinctrl/i2c2/i2c2m0-xfer) and clk-rk3562.ko:
 *   CRU GATE_CON19 (0xFF10034C): bit 1 = pclk_i2c2, bit 5 = clk_i2c (parent), bit 7 = clk_i2c2 (write-masked 0 = ungate).
 *   IOC_GRF GPIO0 bank (0xFF060000 + 0x20000 = 0xFF080000):
 *     GPIO0B_IOMUX_SEL_H (+0x000C): B5=1 (I2C2M0_SCL), B6=1 (I2C2M0_SDA), B7=0 (RST GPIO) -> 0xFFF00110.
 *     GPIO0C_IOMUX_SEL_L (+0x0010): C3=0 (IRQ GPIO) -> 0xF0000000.
 *   Asymmetric Fast-Mode divider (DIVH=27, DIVL=35):
 *     @ 200 MHz: f_SCL = 390.6 KHz <= 400 KHz, t_LOW = 1.44 us >= 1.30 us, t_HIGH = 1.12 us >= 0.60 us. */
#define RK3562_CRU_PHYS           0xFF100000ULL
#define RK3562_CRU_GATE_CON19     0x034Cu
#define RK3562_CRU_I2C2_UNGATE    0x00A20000u
#define RK3562_GPIO0_IOC_PHYS     0xFF080000ULL
#define RK3562_GPIO0B_IOMUX_SEL_H 0x000Cu
#define RK3562_GPIO0C_IOMUX_SEL_L 0x0010u
#define RK3562_I2C2_CLKDIV_SAFE   0x001B0023u

#define GSL3673_I2C_ADDR          0x40u
#define GSL3673_SCL_PIN           13u /* GPIO0_B5 */
#define GSL3673_SDA_PIN           14u /* GPIO0_B6 */
#define GSL3673_RST_PIN           15u /* GPIO0_B7 */
#define GSL3673_IRQ_PIN           19u /* GPIO0_C3 */

/* Silead GSL3673 control registers. */
#define GSL_REG_DATA              0x80u
#define GSL_REG_CHECK             0xB0u
#define GSL_REG_POWER             0xBCu
#define GSL_REG_STATUS            0xE0u
#define GSL_RUNNING_MAGIC         0x5A5A5A5Au

/* HID contact flag bits (matches MAGI_CONTACT_COLLECTION: Tip=bit0, Confidence=bit1;
 * In Range is omitted per Microsoft Windows Touchscreen HID spec for non-hovering panels). */
#define MAGI_TOUCH_FLAG_ACTIVE    0x03u
#define MAGI_TOUCH_FLAG_RELEASE   0x02u

#pragma pack(push, 1)
typedef struct magi_hid_contact {
    uint8_t  flags;      /* bit 0 = Tip Switch, bit 1 = Confidence */
    uint8_t  contact_id; /* 0..15 (HW IDs 1..15 -> 0..14; GSL_NOID -> 0..15; HID Logical Max 15) */
    uint16_t x;          /* 0..799 */
    uint16_t y;          /* 0..1279 */
} magi_hid_contact_t;

typedef struct magi_hid_touch_report {
    uint8_t            report_id; /* MAGI_TOUCH_REPORT_ID (1) */
    magi_hid_contact_t contacts[MAGI_TOUCH_MAX_CONTACTS];
    uint16_t           scan_time; /* 100 us units */
    uint8_t            contact_count;
} magi_hid_touch_report_t;
#pragma pack(pop)

typedef char magi_hid_touch_report_size_check[(sizeof(magi_hid_touch_report_t) == 64u) ? 1 : -1];

/* Runtime firmware entry: 8-byte pair { reg_offset, val32 } matching standard Silead .fw format. */
typedef struct gsl_fw_entry {
    uint32_t offset;
    uint32_t val;
} gsl_fw_entry_t;

/* Tracked active touch contact state across consecutive frames for lift-off synthesis. */
typedef struct magi_touch_tracked_contact {
    bool     valid;
    uint8_t  contact_id;
    uint16_t x;
    uint16_t y;
} magi_touch_tracked_contact_t;

typedef struct magi_touch_tracker {
    magi_touch_tracked_contact_t prev[MAGI_TOUCH_MAX_CONTACTS];
} magi_touch_tracker_t;

extern const uint8_t  g_MagiTouchHidReportDesc[];
extern const uint32_t g_MagiTouchHidReportDescLen;

/* Decode a raw 44-byte GSL3673 packet and emit explicit release entries (MAGI_TOUCH_FLAG_RELEASE)
 * for any previously active contacts absent from the current packet. */
bool magi_touch_parse_gsl_packet(
    const uint8_t raw[44],
    uint16_t scan_time_100us,
    magi_touch_tracker_t * tracker,
    magi_hid_touch_report_t * out_report);

/* Emit explicit lift-off entries (MAGI_TOUCH_FLAG_RELEASE) for all currently active tracked contacts
 * and clear the tracker. Returns true if out_report has >= 1 release entry to submit. */
bool magi_touch_release_all(
    uint16_t scan_time_100us,
    magi_touch_tracker_t * tracker,
    magi_hid_touch_report_t * out_report);

/* Compute how many consecutive firmware entries starting at start_idx can be safely
 * coalesced into a single <= 28-byte I2C burst (strictly 4-byte-aligned entries inside
 * Silead's 128-byte paged SRAM window 0x00..0x7C; never crosses 0x7F->0x80 or control regs). */
uint32_t magi_touch_fw_coalesce_run(
    const gsl_fw_entry_t * entries,
    uint32_t count,
    uint32_t start_idx);

/* Stateless convenience wrapper (no cross-frame lift-off tracking). */
bool magi_touch_decode_gsl_packet(
    const uint8_t raw[44],
    uint16_t scan_time_100us,
    magi_hid_touch_report_t * out_report);
