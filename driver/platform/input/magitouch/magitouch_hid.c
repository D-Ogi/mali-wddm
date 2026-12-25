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
      0x09, 0x47,     /*   Usage (Confidence) */ \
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
      0x65, 0x11,     /*   Unit (SI Lin: Distance cm) */ \
      0x55, 0x0E,     /*   Unit Exponent (-2 => 0.1 mm) */ \
      0x09, 0x30,     /*   Usage (X) */ \
      0x15, 0x00,     /*   Logical Minimum (0) */ \
      0x26, 0x1F, 0x03, /* Logical Maximum (799) */ \
      0x35, 0x00,     /*   Physical Minimum (0) */ \
      0x46, 0x4A, 0x05, /* Physical Maximum (1354 => 135.4 mm) */ \
      0x75, 0x10,     /*   Report Size (16) */ \
      0x95, 0x01,     /*   Report Count (1) */ \
      0x81, 0x02,     /*   Input (Data,Var,Abs) */ \
      0x09, 0x31,     /*   Usage (Y) */ \
      0x26, 0xFF, 0x04, /* Logical Maximum (1279) */ \
      0x46, 0x77, 0x08, /* Physical Maximum (2167 => 216.7 mm) */ \
      0x81, 0x02,     /*   Input (Data,Var,Abs) */ \
      0x35, 0x00,     /*   Physical Minimum (0) - reset */ \
      0x45, 0x00,     /*   Physical Maximum (0) - reset */ \
      0x65, 0x00,     /*   Unit (None) - reset */ \
      0x55, 0x00,     /*   Unit Exponent (0) - reset */ \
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
    if (count > MAGI_TOUCH_MAX_CONTACTS ||
        (raw[1] == 0xFFu && raw[2] == 0xFFu && raw[3] == 0xFFu)) {
        /* Reject corrupt / all-ones (0xFF) bus-fault packets without mutating tracker state. */
        return false;
    }

    {
        uint16_t raw_x[MAGI_TOUCH_MAX_CONTACTS];
        uint16_t raw_y[MAGI_TOUCH_MAX_CONTACTS];
        uint8_t  raw_id[MAGI_TOUCH_MAX_CONTACTS];
        bool     has_hw_id   = false;
        bool     has_zero_id = false;

        for (i = 0u; i < count; i++) {
            /* GSL3673 packet layout starting at byte 4 (4 bytes per finger) on DOOGEE U10
             * (verified live against portrait 800x1280 VOP2 scanout and GSL3673 14x26 matrix):
             *   [0..1]: raw X[11:0] (0..895 = 14*64, scaled to 0..799 and inverted along panel X)
             *   [2..3]: raw Y[11:0] (0..1663 = 26*64, scaled to 0..1279, non-inverted) | (id << 12)
             * Screen coords: sx = 799 - clamp(x * 800 / 896, 799), sy = clamp(y * 1280 / 1664, 1279). */
            const uint8_t * p = &raw[4u + (i * 4u)];
            uint16_t x;
            uint16_t yw;
            uint16_t y;
            uint8_t  id;

            /* Reject partial-chunk all-0xFF bus fault in an individual finger slot. */
            if (p[0] == 0xFFu && p[1] == 0xFFu && p[2] == 0xFFu && p[3] == 0xFFu) {
                return false;
            }
            x  = (uint16_t)(((uint16_t)p[0] | ((uint16_t)p[1] << 8)) & 0x0FFFu);
            yw = (uint16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
            y  = (uint16_t)(yw & 0x0FFFu);
            id = (uint8_t)((yw >> 12) & 0x0Fu);

            x = (uint16_t)(((uint32_t)x * (MAGI_TOUCH_MAX_X + 1u)) / MAGI_TOUCH_RAW_MAX_X);
            y = (uint16_t)(((uint32_t)y * (MAGI_TOUCH_MAX_Y + 1u)) / MAGI_TOUCH_RAW_MAX_Y);
            if (x > MAGI_TOUCH_MAX_X) x = MAGI_TOUCH_MAX_X;
            if (y > MAGI_TOUCH_MAX_Y) y = MAGI_TOUCH_MAX_Y;
            raw_x[i]  = (uint16_t)(MAGI_TOUCH_MAX_X - x);
            raw_y[i]  = y;
            raw_id[i] = id;

            if (id == 0u) {
                has_zero_id = true;
            } else {
                has_hw_id = true;
            }
        }

        /* Reject mixed corrupt packets that combine hardware IDs with zeroed IDs. */
        if (has_hw_id && has_zero_id) {
            return false;
        }

        if (!has_zero_id) {
            /* Hardware-assigned 1-based finger IDs (1..15 -> contact_id 0..14). */
            for (i = 0u; i < count; i++) {
                uint8_t cid = (uint8_t)(raw_id[i] - 1u);
                bool    dup = false;

                for (j = 0u; j < cur_count; j++) {
                    if (cur[j].contact_id == cid) {
                        dup = true;
                        break;
                    }
                }
                if (dup) {
                    continue;
                }

                cur[cur_count].flags      = MAGI_TOUCH_FLAG_ACTIVE;
                cur[cur_count].contact_id = cid;
                cur[cur_count].x          = raw_x[i];
                cur[cur_count].y          = raw_y[i];
                cur_count++;
            }
        } else {
            /* GSL_NOID firmware (DOOGEE U10 gsl3673_u10.fw reports id == 0 for every finger):
             * match active contacts to tracker->prev[] by greedy minimum squared distance,
             * then assign fresh contact IDs (avoiding any ID still in prev[] to prevent
             * release/active contact_id collisions inside the same HID report). */
            bool     pt_matched[MAGI_TOUCH_MAX_CONTACTS];
            bool     prev_used[MAGI_TOUCH_MAX_CONTACTS];
            uint8_t  pt_cid[MAGI_TOUCH_MAX_CONTACTS];
            uint16_t reserved_ids = 0u;

            memset(pt_matched, 0, sizeof(pt_matched));
            memset(prev_used, 0, sizeof(prev_used));
            memset(pt_cid, 0, sizeof(pt_cid));

            if (tracker) {
                for (j = 0u; j < MAGI_TOUCH_MAX_CONTACTS; j++) {
                    if (tracker->prev[j].valid && tracker->prev[j].contact_id <= MAGI_TOUCH_MAX_CONTACT_ID) {
                        reserved_ids |= (uint16_t)(1u << tracker->prev[j].contact_id);
                    }
                }

                for (;;) {
                    uint32_t best_dist = MAGI_TOUCH_NN_MAX_DIST_SQ + 1u;
                    uint8_t  best_i    = MAGI_TOUCH_MAX_CONTACTS;
                    uint8_t  best_p    = MAGI_TOUCH_MAX_CONTACTS;

                    for (i = 0u; i < count; i++) {
                        if (pt_matched[i]) {
                            continue;
                        }
                        for (j = 0u; j < MAGI_TOUCH_MAX_CONTACTS; j++) {
                            uint32_t dx;
                            uint32_t dy;
                            uint32_t dist_sq;
                            if (prev_used[j] || !tracker->prev[j].valid) {
                                continue;
                            }
                            dx = (raw_x[i] >= tracker->prev[j].x)
                                     ? (uint32_t)(raw_x[i] - tracker->prev[j].x)
                                     : (uint32_t)(tracker->prev[j].x - raw_x[i]);
                            dy = (raw_y[i] >= tracker->prev[j].y)
                                     ? (uint32_t)(raw_y[i] - tracker->prev[j].y)
                                     : (uint32_t)(tracker->prev[j].y - raw_y[i]);
                            dist_sq = dx * dx + dy * dy;
                            if (dist_sq < best_dist) {
                                best_dist = dist_sq;
                                best_i    = i;
                                best_p    = j;
                            }
                        }
                    }

                    if (best_i >= count || best_p >= MAGI_TOUCH_MAX_CONTACTS) {
                        break;
                    }
                    pt_matched[best_i] = true;
                    prev_used[best_p]  = true;
                    pt_cid[best_i]     = tracker->prev[best_p].contact_id;
                }
            }

            for (i = 0u; i < count; i++) {
                uint8_t cid;
                if (pt_matched[i]) {
                    cid = pt_cid[i];
                } else {
                    uint8_t cand = 0u;
                    bool    found = false;
                    for (cand = 0u; cand <= MAGI_TOUCH_MAX_CONTACT_ID; cand++) {
                        if ((reserved_ids & (uint16_t)(1u << cand)) == 0u) {
                            reserved_ids |= (uint16_t)(1u << cand);
                            cid   = cand;
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        /* All 16 IDs are reserved by simultaneous release+down saturation; skip until next frame. */
                        continue;
                    }
                }

                cur[cur_count].flags      = MAGI_TOUCH_FLAG_ACTIVE;
                cur[cur_count].contact_id = cid;
                cur[cur_count].x          = raw_x[i];
                cur[cur_count].y          = raw_y[i];
                cur_count++;
            }
        }
    }

    /* Pass 1: Emit explicit lift-off entries (Tip=0, Confidence=1) FIRST for any previously
     * active contacts absent from cur[].
     * Pass 2: Emit all STILL-ACTIVE contacts (present in tracker->prev) next. Because
     * lifted + still_active == prev_count <= MAGI_TOUCH_MAX_CONTACTS, no already-active contact
     * can ever be evicted without a lift-off report even when new fingers appear earlier in raw[].
     * Pass 3: Emit brand-new contacts into any remaining slots up to MAGI_TOUCH_MAX_CONTACTS. */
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
            if (!still_active && total_count < MAGI_TOUCH_MAX_CONTACTS) {
                out_report->contacts[total_count].flags      = MAGI_TOUCH_FLAG_RELEASE;
                out_report->contacts[total_count].contact_id = tracker->prev[i].contact_id;
                out_report->contacts[total_count].x          = tracker->prev[i].x;
                out_report->contacts[total_count].y          = tracker->prev[i].y;
                total_count++;
            }
        }

        /* Pass 2: Still-active contacts (preserving original tracking across saturation). */
        for (i = 0u; i < cur_count && total_count < MAGI_TOUCH_MAX_CONTACTS; i++) {
            bool was_active = false;
            for (j = 0u; j < MAGI_TOUCH_MAX_CONTACTS; j++) {
                if (tracker->prev[j].valid && tracker->prev[j].contact_id == cur[i].contact_id) {
                    was_active = true;
                    break;
                }
            }
            if (!was_active) {
                continue;
            }
            out_report->contacts[total_count++] = cur[i];
            if (next_idx < MAGI_TOUCH_MAX_CONTACTS) {
                next_tracker.prev[next_idx].valid      = true;
                next_tracker.prev[next_idx].contact_id = cur[i].contact_id;
                next_tracker.prev[next_idx].x          = cur[i].x;
                next_tracker.prev[next_idx].y          = cur[i].y;
                next_idx++;
            }
        }

        /* Pass 3: Brand-new contacts into remaining slots. */
        for (i = 0u; i < cur_count && total_count < MAGI_TOUCH_MAX_CONTACTS; i++) {
            bool was_active = false;
            for (j = 0u; j < MAGI_TOUCH_MAX_CONTACTS; j++) {
                if (tracker->prev[j].valid && tracker->prev[j].contact_id == cur[i].contact_id) {
                    was_active = true;
                    break;
                }
            }
            if (was_active) {
                continue;
            }
            out_report->contacts[total_count++] = cur[i];
            if (next_idx < MAGI_TOUCH_MAX_CONTACTS) {
                next_tracker.prev[next_idx].valid      = true;
                next_tracker.prev[next_idx].contact_id = cur[i].contact_id;
                next_tracker.prev[next_idx].x          = cur[i].x;
                next_tracker.prev[next_idx].y          = cur[i].y;
                next_idx++;
            }
        }
        *tracker = next_tracker;
    } else {
        for (i = 0u; i < cur_count && total_count < MAGI_TOUCH_MAX_CONTACTS; i++) {
            out_report->contacts[total_count++] = cur[i];
        }
    }

    out_report->contact_count = total_count;
    return true;
}

bool magi_touch_release_all(
    uint16_t scan_time_100us,
    magi_touch_tracker_t * tracker,
    magi_hid_touch_report_t * out_report)
{
    uint8_t i;
    uint8_t total = 0u;

    if (!tracker || !out_report) {
        return false;
    }

    memset(out_report, 0, sizeof(*out_report));
    out_report->report_id = MAGI_TOUCH_REPORT_ID;
    out_report->scan_time = scan_time_100us;

    for (i = 0u; i < MAGI_TOUCH_MAX_CONTACTS; i++) {
        if (!tracker->prev[i].valid) {
            continue;
        }
        out_report->contacts[total].flags      = MAGI_TOUCH_FLAG_RELEASE;
        out_report->contacts[total].contact_id = tracker->prev[i].contact_id;
        out_report->contacts[total].x          = tracker->prev[i].x;
        out_report->contacts[total].y          = tracker->prev[i].y;
        total++;
    }

    memset(tracker, 0, sizeof(*tracker));
    out_report->contact_count = total;
    return (total > 0u);
}

uint32_t magi_touch_fw_coalesce_run(
    const gsl_fw_entry_t * entries,
    uint32_t count,
    uint32_t start_idx)
{
    uint32_t start_reg;
    uint32_t n_run = 1u;

    if (!entries || start_idx >= count) {
        return 0u;
    }

    start_reg = entries[start_idx].offset;
    /* Coalesce ONLY 4-byte-aligned entries inside Silead's 128-byte SRAM window (0x00..0x7C). */
    if (start_reg <= 0x7Cu && (start_reg & 3u) == 0u) {
        while (n_run < 7u && n_run < (count - start_idx)) {
            uint32_t next_off = entries[start_idx + n_run].offset;
            if (next_off > 0x7Cu || next_off != (start_reg + n_run * 4u)) {
                break;
            }
            n_run++;
        }
    }
    return n_run;
}

bool magi_touch_decode_gsl_packet(
    const uint8_t raw[44],
    uint16_t scan_time_100us,
    magi_hid_touch_report_t * out_report)
{
    return magi_touch_parse_gsl_packet(raw, scan_time_100us, NULL, out_report);
}
