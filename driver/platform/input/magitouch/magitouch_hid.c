/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Pure-C11 Windows 11 10-Finger Parallel Multi-Touch HID Report Descriptor
 * and Silead GSL3673 0x80 coordinate packet decoder (host unit-testable).
 */
#include "magitouch_hid.h"

#include <string.h>

#define MAGI_CONTACT_COLLECTION \
    0x09, 0x22,       /* Usage (Finger) */ \
    0xA1, 0x02,       /* Collection (Logical) */ \
      0x09, 0x42,     /*   Usage (Tip Switch) */ \
      0x09, 0x32,     /*   Usage (In Range) */ \
      0x15, 0x00,     /*   Logical Minimum (0) */ \
      0x25, 0x01,     /*   Logical Maximum (1) */ \
      0x75, 0x01,     /*   Report Size (1) */ \
      0x95, 0x02,     /*   Report Count (2) */ \
      0x81, 0x02,     /*   Input (Data,Var,Abs) */ \
      0x75, 0x06,     /*   Report Size (6) padding */ \
      0x95, 0x01,     /*   Report Count (1) */ \
      0x81, 0x03,     /*   Input (Const,Var,Abs) */ \
      0x75, 0x08,     /*   Report Size (8) */ \
      0x09, 0x51,     /*   Usage (Contact Identifier) */ \
      0x25, 0x0F,     /*   Logical Maximum (15) */ \
      0x95, 0x01,     /*   Report Count (1) */ \
      0x81, 0x02,     /*   Input (Data,Var,Abs) */ \
      0x05, 0x01,     /*   Usage Page (Generic Desktop) */ \
      0x09, 0x30,     /*   Usage (X) */ \
      0x15, 0x00,     /*   Logical Minimum (0) */ \
      0x26, 0x1F, 0x03, /* Logical Maximum (799) */ \
      0x75, 0x10,     /*   Report Size (16) */ \
      0x95, 0x01,     /*   Report Count (1) */ \
      0x81, 0x02,     /*   Input (Data,Var,Abs) */ \
      0x09, 0x31,     /*   Usage (Y) */ \
      0x26, 0xFF, 0x04, /* Logical Maximum (1279) */ \
      0x81, 0x02,     /*   Input (Data,Var,Abs) */ \
      0x05, 0x0D,     /*   Usage Page (Digitizers) */ \
    0xC0              /* End Collection */

const uint8_t g_MagiTouchHidReportDesc[] = {
    0x05, 0x0D,       /* Usage Page (Digitizers) */
    0x09, 0x04,       /* Usage (Touch Screen) */
    0xA1, 0x01,       /* Collection (Application) */
      0x85, MAGI_TOUCH_REPORT_ID, /* Report ID (1) */
      MAGI_CONTACT_COLLECTION,
      MAGI_CONTACT_COLLECTION,
      MAGI_CONTACT_COLLECTION,
      MAGI_CONTACT_COLLECTION,
      MAGI_CONTACT_COLLECTION,
      MAGI_CONTACT_COLLECTION,
      MAGI_CONTACT_COLLECTION,
      MAGI_CONTACT_COLLECTION,
      MAGI_CONTACT_COLLECTION,
      MAGI_CONTACT_COLLECTION,
      0x05, 0x0D,       /* Usage Page (Digitizers) */
      0x09, 0x56,       /* Usage (Scan Time) */
      0x66, 0x01, 0x10, /* Unit (SI Lin: Time 10^-4 s) */
      0x55, 0x0C,       /* Unit Exponent (-4) */
      0x15, 0x00,       /* Logical Minimum (0) */
      0x27, 0xFF, 0xFF, 0x00, 0x00, /* Logical Maximum (65535) */
      0x75, 0x10,       /* Report Size (16) */
      0x95, 0x01,       /* Report Count (1) */
      0x81, 0x02,       /* Input (Data,Var,Abs) */
      0x09, 0x54,       /* Usage (Contact Count) */
      0x25, 0x0A,       /* Logical Maximum (10) */
      0x75, 0x08,       /* Report Size (8) */
      0x95, 0x01,       /* Report Count (1) */
      0x81, 0x02,       /* Input (Data,Var,Abs) */
      0x85, MAGI_TOUCH_FEATURE_MAX_ID, /* Feature Report ID (2) */
      0x09, 0x55,       /* Usage (Contact Count Maximum) */
      0x25, 0x0A,       /* Logical Maximum (10) */
      0x75, 0x08,       /* Report Size (8) */
      0x95, 0x01,       /* Report Count (1) */
      0xB1, 0x02,       /* Feature (Data,Var,Abs) */
    0xC0              /* End Collection */
};

const uint32_t g_MagiTouchHidReportDescLen = (uint32_t)sizeof(g_MagiTouchHidReportDesc);

bool magi_touch_decode_gsl_packet(
    const uint8_t raw[44],
    uint16_t scan_time_100us,
    magi_hid_touch_report_t * out_report)
{
    uint8_t count;
    uint8_t i;

    if (!raw || !out_report) {
        return false;
    }

    memset(out_report, 0, sizeof(*out_report));
    out_report->report_id = MAGI_TOUCH_REPORT_ID;
    out_report->scan_time = scan_time_100us;

    count = raw[0];
    if (count > MAGI_TOUCH_MAX_CONTACTS) {
        count = MAGI_TOUCH_MAX_CONTACTS;
    }

    for (i = 0u; i < count; i++) {
        /* GSL3673 packet layout starting at byte 4 (4 bytes per finger):
         *   [0..1]: Y[11:0] (little-endian)
         *   [2..3]: X[11:0] | (finger_id[3:0] << 12) */
        const uint8_t * p = &raw[4u + (i * 4u)];
        uint16_t y  = (uint16_t)(((uint16_t)p[0] | ((uint16_t)p[1] << 8)) & 0x0FFFu);
        uint16_t xw = (uint16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
        uint16_t x  = (uint16_t)(xw & 0x0FFFu);
        uint8_t  id = (uint8_t)((xw >> 12) & 0x0Fu);

        if (x > MAGI_TOUCH_MAX_X) x = MAGI_TOUCH_MAX_X;
        if (y > MAGI_TOUCH_MAX_Y) y = MAGI_TOUCH_MAX_Y;

        out_report->contacts[i].flags      = 0x03u; /* Tip Switch | In Range */
        out_report->contacts[i].contact_id = (id > 0u) ? (uint8_t)(id - 1u) : i;
        out_report->contacts[i].x          = x;
        out_report->contacts[i].y          = y;
    }

    out_report->contact_count = count;
    return true;
}
