/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room Silead GSL3673 (800x1280) I2C multi-touch decoder and Windows 11
 * Precision Multi-Touch HID Report Descriptor + Input Report builder.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define MAGI_TOUCH_MAX_CONTACTS   10u
#define MAGI_TOUCH_MAX_X          799u
#define MAGI_TOUCH_MAX_Y          1279u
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
#define RK_I2C_TXDATA_BASE        0x0100u
#define RK_I2C_RXDATA_BASE        0x0200u

/* RK3562 GPIO0 (rockchip,gpio-bank v2 @ 0xFF260000) register offsets. */
#define RK_GPIO0_BASE             0xFF260000ULL
#define RK_GPIO_SWPORT_DR_L       0x0000u
#define RK_GPIO_SWPORT_DR_H       0x0004u
#define RK_GPIO_SWPORT_DDR_L      0x0008u
#define RK_GPIO_SWPORT_DDR_H      0x000Cu
#define RK_GPIO_EXT_PORT          0x0070u

#define GSL3673_I2C_ADDR          0x40u
#define GSL3673_RST_PIN           15u /* GPIO0_B7 */
#define GSL3673_IRQ_PIN           19u /* GPIO0_C3 */

/* Silead GSL3673 control registers. */
#define GSL_REG_DATA              0x80u
#define GSL_REG_STATUS            0xE0u
#define GSL_REG_PAGE              0xF0u

#pragma pack(push, 1)
typedef struct magi_hid_contact {
    uint8_t  flags;      /* bit 0 = Tip Switch, bit 1 = In Range */
    uint8_t  contact_id; /* 0..9 */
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

/* Decode a raw 44-byte GSL3673 packet and emit explicit release entries (flags=0x00)
 * for any previously active contacts absent from the current packet. */
bool magi_touch_parse_gsl_packet(
    const uint8_t raw[44],
    uint16_t scan_time_100us,
    magi_touch_tracker_t * tracker,
    magi_hid_touch_report_t * out_report);

/* Stateless convenience wrapper (no cross-frame lift-off tracking). */
bool magi_touch_decode_gsl_packet(
    const uint8_t raw[44],
    uint16_t scan_time_100us,
    magi_hid_touch_report_t * out_report);
