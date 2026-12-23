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
      0x65, 0x00,       /* Unit (None) - reset global Unit before Contact Count */
      0x55, 0x00,       /* Unit Exponent (0) - reset global Unit Exponent */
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

bool magi_touch_parse_gsl_packet(
    const uint8_t raw[44],
    uint16_t scan_time_100us,
    magi_touch_tracker_t * tracker,
    magi_hid_touch_report_t * out_report)
{
    uint8_t count;
    uint8_t cur_count = 0u;
    uint8_t total_count = 0u;
    uint8_t next_idx = 0u;
    uint8_t i;
    uint8_t j;
    magi_hid_contact_t   cur[MAGI_TOUCH_MAX_CONTACTS];
    magi_touch_tracker_t next_tracker;

    if (!raw || !out_report) {
        return false;
    }

    memset(out_report, 0, sizeof(*out_report));
    memset(cur, 0, sizeof(cur));
    memset(&next_tracker, 0, sizeof(next_tracker));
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
        uint8_t  cid = (id > 0u) ? (uint8_t)(id - 1u) : i;
        bool     dup = false;

        if (x > MAGI_TOUCH_MAX_X) x = MAGI_TOUCH_MAX_X;
        if (y > MAGI_TOUCH_MAX_Y) y = MAGI_TOUCH_MAX_Y;

        for (j = 0u; j < cur_count; j++) {
            if (cur[j].contact_id == cid) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }

        cur[cur_count].flags      = 0x03u; /* Tip Switch | In Range */
        cur[cur_count].contact_id = cid;
        cur[cur_count].x          = x;
        cur[cur_count].y          = y;
        cur_count++;
    }

    /* Emit explicit lift-off entries (TipSwitch=0, InRange=0) FIRST so lifting contacts
     * are never dropped even when 10 fingers are active and a new contact lands simultaneously. */
    if (tracker) {
        for (i = 0u; i < MAGI_TOUCH_MAX_CONTACTS; i++) {
            bool still_active = false;
            if (!tracker->prev[i].valid) {
                continue;
            }
            for (j = 0u; j < cur_count; j++) {
                if (cur[j].contact_id == tracker->prev[i].contact_id) {
                    still_active = true;
                    break;
                }
            }
            if (!still_active) {
                if (total_count < MAGI_TOUCH_MAX_CONTACTS) {
                    out_report->contacts[total_count].flags      = 0x00u; /* Tip=0, InRange=0 (release) */
                    out_report->contacts[total_count].contact_id = tracker->prev[i].contact_id;
                    out_report->contacts[total_count].x          = tracker->prev[i].x;
                    out_report->contacts[total_count].y          = tracker->prev[i].y;
                    total_count++;
                } else if (next_idx < MAGI_TOUCH_MAX_CONTACTS) {
                    /* Defensive retention: never forget an un-emitted release. */
                    next_tracker.prev[next_idx++] = tracker->prev[i];
                }
            }
        }
    }

    /* Emit active contacts in remaining slots; record only emitted active contacts in next_tracker
     * so any deferred new finger lands cleanly on the next scan frame without losing releases. */
    for (i = 0u; i < cur_count && total_count < MAGI_TOUCH_MAX_CONTACTS; i++) {
        out_report->contacts[total_count++] = cur[i];
        if (tracker && next_idx < MAGI_TOUCH_MAX_CONTACTS) {
            next_tracker.prev[next_idx].valid      = true;
            next_tracker.prev[next_idx].contact_id = cur[i].contact_id;
            next_tracker.prev[next_idx].x          = cur[i].x;
            next_tracker.prev[next_idx].y          = cur[i].y;
            next_idx++;
        }
    }

    if (tracker) {
        *tracker = next_tracker;
    }

    out_report->contact_count = total_count;
    return true;
}

bool magi_touch_decode_gsl_packet(
    const uint8_t raw[44],
    uint16_t scan_time_100us,
    magi_hid_touch_report_t * out_report)
{
    return magi_touch_parse_gsl_packet(raw, scan_time_100us, NULL, out_report);
}
