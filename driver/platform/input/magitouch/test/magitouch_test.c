/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../magitouch_hid.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__);                 \
            return 1;                                                                         \
        }                                                                                     \
    } while (0)

static void set_finger(uint8_t raw[44], uint8_t slot, uint8_t fid, uint16_t x, uint16_t y)
{
    raw[4u + slot * 4u + 0u] = (uint8_t)(x & 0xFFu);
    raw[4u + slot * 4u + 1u] = (uint8_t)((x >> 8) & 0x0Fu);
    raw[4u + slot * 4u + 2u] = (uint8_t)(y & 0xFFu);
    raw[4u + slot * 4u + 3u] = (uint8_t)(((y >> 8) & 0x0Fu) | ((fid & 0x0Fu) << 4));
}

static int32_t hid_sign_extend(uint32_t val, uint32_t sz)
{
    if (sz == 1u) {
        return (int32_t)(int8_t)(val & 0xFFu);
    }
    if (sz == 2u) {
        return (int32_t)(int16_t)(val & 0xFFFFu);
    }
    if (sz == 4u) {
        return (int32_t)val;
    }
    return 0;
}

/* HID Report Descriptor parser verifying long-item rejection, collection nesting, Global resets, and report sizes. */
static int verify_hid_descriptor(void)
{
    uint32_t i = 0u;
    int      depth = 0;
    uint32_t report_size = 0u;
    uint32_t report_count = 0u;
    uint32_t cur_report_id = 0u;
    uint32_t cur_usage_page = 0u;
    uint32_t local_usages[4] = { 0u, 0u, 0u, 0u };
    uint32_t local_usage_count = 0u;
    int32_t  cur_log_min = 0;
    int32_t  cur_log_max = 0;
    uint32_t cur_unit = 0u;
    uint32_t cur_unit_exp = 0u;
    int32_t  cur_phys_min = 0;
    int32_t  cur_phys_max = 0;
    uint32_t input_bits_r1 = 0u;
    uint32_t feature_bits_r2 = 0u;
    uint32_t end_collections = 0u;
    uint32_t seen_tip_conf = 0u, seen_pad = 0u, seen_x = 0u, seen_y = 0u, seen_cid = 0u, seen_scan = 0u, seen_cc = 0u, seen_cmax = 0u;

    while (i < g_MagiTouchHidReportDescLen) {
        uint8_t  hdr = g_MagiTouchHidReportDesc[i++];
        uint8_t  sz_code;
        uint32_t sz;
        uint8_t  type;
        uint8_t  tag;
        uint32_t val = 0u;
        uint32_t k;

        /* Reject unexpected HID long items (0xFE). */
        CHECK(hdr != 0xFEu);

        sz_code = hdr & 0x03u;
        sz      = (sz_code == 3u) ? 4u : sz_code;
        type    = (hdr >> 2) & 0x03u;
        tag     = (hdr >> 4) & 0x0Fu;

        CHECK(i + sz <= g_MagiTouchHidReportDescLen);
        for (k = 0u; k < sz; k++) {
            val |= ((uint32_t)g_MagiTouchHidReportDesc[i++]) << (k * 8u);
        }

        if (type == 0u) { /* Main */
            if (tag == 0xAu) {
                depth++;
                CHECK(depth <= 2);
                if (depth == 1) {
                    CHECK(val == 0x01u && cur_usage_page == 0x0Du && local_usage_count == 1u && local_usages[0] == 0x04u);
                } else {
                    CHECK(val == 0x02u && cur_usage_page == 0x0Du && local_usage_count == 1u && local_usages[0] == 0x22u);
                }
            } else if (tag == 0xCu) {
                depth--;
                CHECK(depth >= 0);
                end_collections++;
                /* After every Finger Logical Collection or Application Collection closes, globals + Usage Page must be reset. */
                CHECK(cur_usage_page == 0x0Du);
                CHECK(cur_unit == 0u && cur_unit_exp == 0u && cur_phys_min == 0 && cur_phys_max == 0);
            } else if (tag == 0x8u) { /* Input */
                CHECK(cur_report_id == MAGI_TOUCH_REPORT_ID);
                input_bits_r1 += report_size * report_count;
                if (cur_usage_page == 0x0Du && local_usage_count == 2u &&
                    local_usages[0] == 0x42u && local_usages[1] == 0x47u) {
                    CHECK(val == 0x02u && report_size == 1u && report_count == 2u);
                    CHECK(cur_log_min == 0 && cur_log_max == 1);
                    seen_tip_conf++;
                } else if (local_usage_count == 0u) {
                    CHECK(val == 0x03u && report_size == 6u && report_count == 1u);
                    seen_pad++;
                } else if (cur_usage_page == 0x01u && local_usage_count == 1u && local_usages[0] == 0x30u) {
                    CHECK(val == 0x02u && report_size == 16u && report_count == 1u);
                    CHECK(cur_log_min == 0 && cur_log_max == (int32_t)MAGI_TOUCH_MAX_X);
                    CHECK(cur_unit == 0x11u && cur_unit_exp == 0x0Eu && cur_phys_min == 0 && cur_phys_max == 1354);
                    seen_x++;
                } else if (cur_usage_page == 0x01u && local_usage_count == 1u && local_usages[0] == 0x31u) {
                    CHECK(val == 0x02u && report_size == 16u && report_count == 1u);
                    CHECK(cur_log_min == 0 && cur_log_max == (int32_t)MAGI_TOUCH_MAX_Y);
                    CHECK(cur_unit == 0x11u && cur_unit_exp == 0x0Eu && cur_phys_min == 0 && cur_phys_max == 2167);
                    seen_y++;
                } else if (cur_usage_page == 0x0Du && local_usage_count == 1u && local_usages[0] == 0x51u) {
                    CHECK(val == 0x02u && report_size == 8u && report_count == 1u);
                    CHECK(cur_log_min == 0 && cur_log_max == 15);
                    seen_cid++;
                } else if (cur_usage_page == 0x0Du && local_usage_count == 1u && local_usages[0] == 0x56u) {
                    CHECK(val == 0x02u && report_size == 16u && report_count == 1u);
                    CHECK(cur_log_min == 0 && cur_log_max == 65535);
                    CHECK(cur_unit == 0x1001u && cur_unit_exp == 0x0Cu);
                    seen_scan++;
                } else if (cur_usage_page == 0x0Du && local_usage_count == 1u && local_usages[0] == 0x54u) {
                    CHECK(val == 0x02u && report_size == 8u && report_count == 1u);
                    CHECK(cur_log_min == 0 && cur_log_max == (int32_t)MAGI_TOUCH_MAX_CONTACTS);
                    CHECK(cur_unit == 0u && cur_unit_exp == 0u);
                    seen_cc++;
                } else {
                    CHECK(0);
                }
            } else if (tag == 0xBu) { /* Feature */
                CHECK(cur_report_id == MAGI_TOUCH_FEATURE_MAX_ID);
                feature_bits_r2 += report_size * report_count;
                CHECK(cur_usage_page == 0x0Du && local_usage_count == 1u && local_usages[0] == 0x55u);
                CHECK(val == 0x02u && report_size == 8u && report_count == 1u);
                CHECK(cur_log_min == 0 && cur_log_max == (int32_t)MAGI_TOUCH_MAX_CONTACTS);
                CHECK(cur_unit == 0u && cur_unit_exp == 0u);
                seen_cmax++;
            } else {
                CHECK(0);
            }
            /* Per USB HID 1.11 Sec 6.2.2.8, Local items reset after every Main item. */
            local_usage_count = 0u;
        } else if (type == 1u) { /* Global */
            if (tag == 0x0u) {
                cur_usage_page = val;
            } else if (tag == 0x1u) {
                cur_log_min = hid_sign_extend(val, sz);
            } else if (tag == 0x2u) {
                cur_log_max = hid_sign_extend(val, sz);
            } else if (tag == 0x7u) {
                report_size = val;
            } else if (tag == 0x9u) {
                report_count = val;
            } else if (tag == 0x8u) {
                cur_report_id = val;
            } else if (tag == 0x6u) {
                cur_unit = val;
            } else if (tag == 0x5u) {
                cur_unit_exp = val;
            } else if (tag == 0x3u) {
                cur_phys_min = hid_sign_extend(val, sz);
            } else if (tag == 0x4u) {
                cur_phys_max = hid_sign_extend(val, sz);
            } else {
                CHECK(0);
            }
        } else if (type == 2u) { /* Local */
            if (tag == 0x0u) {
                CHECK(local_usage_count < 4u);
                local_usages[local_usage_count++] = val;
            } else {
                CHECK(0);
            }
        } else {
            CHECK(0);
        }
    }

    CHECK(depth == 0 && end_collections == 11u);
    CHECK(seen_tip_conf == 10u && seen_pad == 10u && seen_x == 10u && seen_y == 10u && seen_cid == 10u && seen_scan == 1u && seen_cc == 1u && seen_cmax == 1u);
    CHECK(cur_usage_page == 0x0Du && cur_unit == 0u && cur_unit_exp == 0u && cur_phys_min == 0 && cur_phys_max == 0);
    /* Report ID 1: 1 byte report_id + 63 bytes payload = 64 bytes total (504 payload bits). */
    CHECK(input_bits_r1 == (sizeof(magi_hid_touch_report_t) - 1u) * 8u);
    /* Report ID 2: 1 byte report_id + 1 byte Contact Count Maximum = 2 bytes total (8 payload bits). */
    CHECK(feature_bits_r2 == 8u);
    return 0;
}

int main(void)
{
    uint8_t raw[44];
    magi_hid_touch_report_t rep;
    magi_touch_tracker_t tracker;
    uint8_t k;

    CHECK(g_MagiTouchHidReportDescLen > 200u);
    CHECK(sizeof(magi_hid_touch_report_t) == 64u);
    CHECK(verify_hid_descriptor() == 0);
    memset(&tracker, 0, sizeof(tracker));

    /* NULL argument guards. */
    CHECK(!magi_touch_parse_gsl_packet(NULL, 0u, &tracker, &rep));
    CHECK(!magi_touch_parse_gsl_packet(raw, 0u, &tracker, NULL));
    CHECK(!magi_touch_release_all(0u, NULL, &rep));
    CHECK(!magi_touch_release_all(0u, &tracker, NULL));

    /* Coordinate boundary checks (14x26 matrix: 896x1664 -> 800x1280):
     * raw (0, 0) -> (799, 0), raw (895, 1663) -> (0, 1279), midpoint (448, 832) -> (399, 640),
     * and non-zero upper nibble bits [15:12] in p[1] masked cleanly by & 0x0FFFu. */
    memset(raw, 0, sizeof(raw));
    raw[0] = 3u;
    set_finger(raw, 0u, 1u, 0u, 0u);
    set_finger(raw, 1u, 2u, MAGI_TOUCH_RAW_MAX_X - 1u, MAGI_TOUCH_RAW_MAX_Y - 1u);
    set_finger(raw, 2u, 3u, 448u, 832u);
    raw[4u + 2u * 4u + 1u] |= 0xA0u; /* non-zero upper nibble in X high byte (p[1] bits [15:12]) */
    CHECK(magi_touch_parse_gsl_packet(raw, 1000u, &tracker, &rep));
    CHECK(rep.contact_count == 3u);
    CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[0].contact_id == 0u);
    CHECK(rep.contacts[0].x == MAGI_TOUCH_MAX_X && rep.contacts[0].y == 0u);
    CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id == 1u);
    CHECK(rep.contacts[1].x == 0u && rep.contacts[1].y == MAGI_TOUCH_MAX_Y);
    CHECK(rep.contacts[2].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[2].contact_id == 2u);
    CHECK(rep.contacts[2].x == (MAGI_TOUCH_MAX_X - 400u) && rep.contacts[2].y == 640u);
    CHECK(magi_touch_release_all(1010u, &tracker, &rep));
    CHECK(rep.contact_count == 3u);

    /* Exact clamping threshold (896, 1664) and max 12-bit (4095, 4095) with valid fid=1..2:
     * verifies no uint32_t overflow / uint16_t truncation before clamp to (799, 1279) -> (0, 1279). */
    memset(raw, 0, sizeof(raw));
    raw[0] = 2u;
    set_finger(raw, 0u, 1u, MAGI_TOUCH_RAW_MAX_X, MAGI_TOUCH_RAW_MAX_Y);
    set_finger(raw, 1u, 2u, 0x0FFFu, 0x0FFFu);
    CHECK(magi_touch_parse_gsl_packet(raw, 1020u, &tracker, &rep));
    CHECK(rep.contact_count == 2u);
    CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[0].contact_id == 0u);
    CHECK(rep.contacts[0].x == 0u && rep.contacts[0].y == MAGI_TOUCH_MAX_Y);
    CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id == 1u);
    CHECK(rep.contacts[1].x == 0u && rep.contacts[1].y == MAGI_TOUCH_MAX_Y);
    CHECK(magi_touch_release_all(1030u, &tracker, &rep));
    CHECK(rep.contact_count == 2u);

    /* Frame 1: 2-finger touch on DOOGEE U10 800x1280 panel (896x1664 -> 800x1280, X inverted) + duplicate ID ignored. */
    memset(raw, 0, sizeof(raw));
    raw[0] = 3u;
    set_finger(raw, 0u, 1u, 448u, 832u);    /* scaled (400, 640) -> screen (399, 640) */
    set_finger(raw, 1u, 15u, 950u, 1800u);  /* upper ID boundary fid=15 -> cid=14, clamped -> screen (0, 1279) */
    set_finger(raw, 2u, 1u, 112u, 260u);    /* duplicate fid=1 -> skipped */

    CHECK(magi_touch_parse_gsl_packet(raw, 1234u, &tracker, &rep));
    CHECK(rep.report_id == MAGI_TOUCH_REPORT_ID);
    CHECK(rep.scan_time == 1234u);
    CHECK(rep.contact_count == 2u);
    CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[0].contact_id == 0u);
    CHECK(rep.contacts[0].x == (MAGI_TOUCH_MAX_X - 400u) && rep.contacts[0].y == 640u);
    CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id == 14u);
    CHECK(rep.contacts[1].x == 0u && rep.contacts[1].y == MAGI_TOUCH_MAX_Y);

    /* Corrupt mixed packet combining hardware ID != 0 with id == 0 must be rejected without mutating tracker. */
    memset(raw, 0, sizeof(raw));
    raw[0] = 2u;
    set_finger(raw, 0u, 1u, 400u, 640u);
    set_finger(raw, 1u, 0u, 60u, 50u);
    CHECK(!magi_touch_parse_gsl_packet(raw, 1250u, &tracker, &rep));

    /* Frame 2 (2 -> 1): Finger 15 (cid=14) lifts while Finger 1 moves; release preserves last (x, y). */
    memset(raw, 0, sizeof(raw));
    raw[0] = 1u;
    set_finger(raw, 0u, 1u, 460u, 845u); /* scaled (410, 650) -> screen (389, 650) */

    CHECK(magi_touch_parse_gsl_packet(raw, 1334u, &tracker, &rep));
    CHECK(rep.contact_count == 2u);
    CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE && rep.contacts[0].contact_id == 14u);
    CHECK(rep.contacts[0].x == 0u && rep.contacts[0].y == MAGI_TOUCH_MAX_Y);
    CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id == 0u);
    CHECK(rep.contacts[1].x == (MAGI_TOUCH_MAX_X - 410u) && rep.contacts[1].y == 650u);

    /* Frame 3 (1 -> 0): Finger 1 lifts; release preserves last screen coords (799 - 410, 650). */
    memset(raw, 0, sizeof(raw));
    raw[0] = 0u;
    CHECK(magi_touch_parse_gsl_packet(raw, 1434u, &tracker, &rep));
    CHECK(rep.contact_count == 1u);
    CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE && rep.contacts[0].contact_id == 0u);
    CHECK(rep.contacts[0].x == (MAGI_TOUCH_MAX_X - 410u) && rep.contacts[0].y == 650u);

    /* Frame 4 (0 -> 0): Idle frame produces 0 contacts. */
    CHECK(magi_touch_parse_gsl_packet(raw, 1534u, &tracker, &rep));
    CHECK(rep.contact_count == 0u);

    /* GSL_NOID (id == 0) multi-finger nearest-neighbor tracking + array-order swap + lift-off. */
    {
        uint8_t cidA, cidB;
        memset(raw, 0, sizeof(raw));
        raw[0] = 2u;
        set_finger(raw, 0u, 0u, 112u, 260u);  /* scaled (100, 200) -> screen (699, 200) */
        set_finger(raw, 1u, 0u, 672u, 1170u); /* scaled (600, 900) -> screen (199, 900) */
        CHECK(magi_touch_parse_gsl_packet(raw, 1550u, &tracker, &rep));
        CHECK(rep.contact_count == 2u);
        cidA = rep.contacts[0].contact_id;
        cidB = rep.contacts[1].contact_id;
        CHECK(cidA != cidB);
        CHECK(rep.contacts[0].x == (MAGI_TOUCH_MAX_X - 100u) && rep.contacts[0].y == 200u);
        CHECK(rep.contacts[1].x == (MAGI_TOUCH_MAX_X - 600u) && rep.contacts[1].y == 900u);

        /* Swap raw array order and move slightly: contact IDs MUST remain stable per physical finger. */
        memset(raw, 0, sizeof(raw));
        raw[0] = 2u;
        set_finger(raw, 0u, 0u, 678u, 1180u); /* finger B moved */
        set_finger(raw, 1u, 0u, 121u, 254u);  /* finger A moved */
        CHECK(magi_touch_parse_gsl_packet(raw, 1560u, &tracker, &rep));
        CHECK(rep.contact_count == 2u);
        CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[0].contact_id == cidB);
        CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id == cidA);

        /* Lift finger B, keep finger A down: finger B releases with last pos, finger A stays active. */
        memset(raw, 0, sizeof(raw));
        raw[0] = 1u;
        set_finger(raw, 0u, 0u, 110u, 190u);
        CHECK(magi_touch_parse_gsl_packet(raw, 1570u, &tracker, &rep));
        CHECK(rep.contact_count == 2u);
        CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE && rep.contacts[0].contact_id == cidB);
        CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id == cidA);

        /* Lift finger A -> idle. */
        memset(raw, 0, sizeof(raw));
        raw[0] = 0u;
        CHECK(magi_touch_parse_gsl_packet(raw, 1580u, &tracker, &rep));
        CHECK(rep.contact_count == 1u && rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE && rep.contacts[0].contact_id == cidA);

        /* Distance threshold boundary: dx=240, dy=0 (dist_sq == 57600 == MAX) MUST keep same contact_id;
         * dx=240, dy=1 (dist_sq == 57601 > MAX) MUST release old ID and assign a DISTINCT new ID in the same report. */
        memset(raw, 0, sizeof(raw));
        raw[0] = 1u;
        set_finger(raw, 0u, 0u, 112u, 260u); /* scaled (100, 200) -> screen (699, 200) */
        CHECK(magi_touch_parse_gsl_packet(raw, 1585u, &tracker, &rep));
        CHECK(rep.contact_count == 1u && rep.contacts[0].flags == MAGI_TOUCH_FLAG_ACTIVE);
        cidA = rep.contacts[0].contact_id;

        memset(raw, 0, sizeof(raw));
        raw[0] = 1u;
        set_finger(raw, 0u, 0u, 381u, 260u); /* scaled (340, 200): |dx| = 240, |dy| = 0 -> dist_sq = 57600 */
        CHECK(magi_touch_parse_gsl_packet(raw, 1590u, &tracker, &rep));
        CHECK(rep.contact_count == 1u);
        CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[0].contact_id == cidA);

        memset(raw, 0, sizeof(raw));
        raw[0] = 1u;
        set_finger(raw, 0u, 0u, 650u, 262u); /* scaled (580, 201): |dx| = 240, |dy| = 1 -> dist_sq = 57601 > 57600 */
        CHECK(magi_touch_parse_gsl_packet(raw, 1591u, &tracker, &rep));
        CHECK(rep.contact_count == 2u);
        CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE && rep.contacts[0].contact_id == cidA);
        CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id != cidA);
        cidB = rep.contacts[1].contact_id;

        /* Clean up single active contact before next subtest. */
        memset(raw, 0, sizeof(raw));
        raw[0] = 0u;
        CHECK(magi_touch_parse_gsl_packet(raw, 1592u, &tracker, &rep));
        CHECK(rep.contact_count == 1u && rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE && rep.contacts[0].contact_id == cidB);

        /* Global greedy nearest-neighbor pairing with genuine contention (naive per-index order mismatches):
         * after 896x1664->800x1280 scaling, raw[0] at raw (155,100) is 40 px from B and 49 px from A;
         * raw[1] at raw (195,100) is 4 px from B and 85 px from A.
         * Naive per-index steals B for raw[0]; global greedy pairs (raw[1], B) first, then (raw[0], A). */
        memset(raw, 0, sizeof(raw));
        raw[0] = 2u;
        set_finger(raw, 0u, 0u, 100u, 100u); /* finger A */
        set_finger(raw, 1u, 0u, 200u, 100u); /* finger B */
        CHECK(magi_touch_parse_gsl_packet(raw, 1593u, &tracker, &rep));
        CHECK(rep.contact_count == 2u);
        cidA = rep.contacts[0].contact_id;
        cidB = rep.contacts[1].contact_id;

        memset(raw, 0, sizeof(raw));
        raw[0] = 2u;
        set_finger(raw, 0u, 0u, 155u, 100u); /* closer to B (40 px) than A (49 px), but raw[1] wins B (4 px) */
        set_finger(raw, 1u, 0u, 195u, 100u); /* 4 px from B -> global minimum */
        CHECK(magi_touch_parse_gsl_packet(raw, 1594u, &tracker, &rep));
        CHECK(rep.contact_count == 2u);
        CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[0].contact_id == cidA);
        CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id == cidB);

        /* Out-of-range coordinates with id == 0 clamp to (799, 1279) -> X inverted to 0, Y kept 1279. */
        memset(raw, 0, sizeof(raw));
        raw[0] = 1u;
        set_finger(raw, 0u, 0u, 1500u, 2048u);
        CHECK(magi_touch_parse_gsl_packet(raw, 1595u, &tracker, &rep));
        CHECK(rep.contact_count == 3u); /* 2 releases (cidA, cidB) + 1 new active clamped at (0, 1279) */
        CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE);
        CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_RELEASE);
        CHECK(rep.contacts[2].flags == MAGI_TOUCH_FLAG_ACTIVE);
        CHECK(rep.contacts[2].contact_id != cidA && rep.contacts[2].contact_id != cidB);
        CHECK(rep.contacts[2].x == 0u && rep.contacts[2].y == MAGI_TOUCH_MAX_Y);
        memset(&tracker, 0, sizeof(tracker));

        /* 10-finger GSL_NOID saturation: 10 active contacts lift while 10 brand-new contacts land >240 px away.
         * Verifies all 10 releases emit without ID collision, IDs up to 15 are allocated safely, !found is handled
         * without corrupting tracker, and all 10 new contacts appear on the next frame. */
        {
            uint32_t prevMask = 0u;
            uint32_t relMask  = 0u;
            uint32_t newMask  = 0u;
            uint8_t  activeCount = 0u;

            memset(raw, 0, sizeof(raw));
            raw[0] = 10u;
            for (k = 0u; k < 10u; k++) {
                set_finger(raw, k, 0u, (uint16_t)(20u + k * 70u), 100u);
            }
            CHECK(magi_touch_parse_gsl_packet(raw, 1596u, &tracker, &rep));
            CHECK(rep.contact_count == 10u);
            for (k = 0u; k < 10u; k++) {
                CHECK(rep.contacts[k].flags == MAGI_TOUCH_FLAG_ACTIVE);
                CHECK(rep.contacts[k].contact_id <= MAGI_TOUCH_MAX_CONTACT_ID);
                prevMask |= (1u << rep.contacts[k].contact_id);
            }

            /* All 10 new points at raw y = 900 (scaled dy = 616 px > 240 -> 0 nearest-neighbor matches). */
            memset(raw, 0, sizeof(raw));
            raw[0] = 10u;
            for (k = 0u; k < 10u; k++) {
                set_finger(raw, k, 0u, (uint16_t)(20u + k * 70u), 900u);
            }
            CHECK(magi_touch_parse_gsl_packet(raw, 1597u, &tracker, &rep));
            CHECK(rep.contact_count == 10u);
            for (k = 0u; k < 10u; k++) {
                CHECK(rep.contacts[k].flags == MAGI_TOUCH_FLAG_RELEASE);
                relMask |= (1u << rep.contacts[k].contact_id);
            }
            CHECK(relMask == prevMask);

            /* Next frame with the same 10 new points -> all 10 land cleanly with distinct IDs <= 15. */
            CHECK(magi_touch_parse_gsl_packet(raw, 1598u, &tracker, &rep));
            CHECK(rep.contact_count == 10u);
            for (k = 0u; k < 10u; k++) {
                CHECK(rep.contacts[k].flags == MAGI_TOUCH_FLAG_ACTIVE);
                CHECK(rep.contacts[k].contact_id <= MAGI_TOUCH_MAX_CONTACT_ID);
                CHECK((newMask & (1u << rep.contacts[k].contact_id)) == 0u);
                newMask |= (1u << rep.contacts[k].contact_id);
                activeCount++;
            }
            CHECK(activeCount == 10u);

            /* 5 still active + 5 lifted + 5 brand-new >240 px away: 5 releases + 5 still-active fill the 10-slot report
             * with zero release/active ID collision; the 5 new points (allocated IDs 10..14 internally) land on next frame. */
            {
                uint32_t usedRel = 0u;
                uint32_t usedAct = 0u;
                uint8_t  relCnt  = 0u;
                uint8_t  actCnt  = 0u;
                memset(raw, 0, sizeof(raw));
                raw[0] = 10u;
                for (k = 0u; k < 5u; k++) {
                    set_finger(raw, k, 0u, (uint16_t)(20u + k * 70u), 900u); /* keep first 5 */
                }
                for (k = 5u; k < 10u; k++) {
                    set_finger(raw, k, 0u, (uint16_t)(20u + k * 70u), 100u); /* 5 brand-new far away */
                }
                CHECK(magi_touch_parse_gsl_packet(raw, 1599u, &tracker, &rep));
                CHECK(rep.contact_count == 10u); /* 5 releases + 5 still-active; 5 new deferred to next frame */
                for (k = 0u; k < 10u; k++) {
                    uint32_t bit = 1u << rep.contacts[k].contact_id;
                    CHECK(rep.contacts[k].contact_id <= MAGI_TOUCH_MAX_CONTACT_ID);
                    if (rep.contacts[k].flags == MAGI_TOUCH_FLAG_RELEASE) {
                        CHECK((usedRel & bit) == 0u);
                        usedRel |= bit;
                        relCnt++;
                    } else {
                        CHECK(rep.contacts[k].flags == MAGI_TOUCH_FLAG_ACTIVE);
                        CHECK((usedAct & bit) == 0u);
                        usedAct |= bit;
                        actCnt++;
                    }
                }
                CHECK(relCnt == 5u && actCnt == 5u);
                CHECK((usedRel & usedAct) == 0u);

                /* Next frame: all 10 contacts active (5 kept + 5 newly admitted), zero collisions. */
                CHECK(magi_touch_parse_gsl_packet(raw, 1599u, &tracker, &rep));
                CHECK(rep.contact_count == 10u);
                usedAct = 0u;
                for (k = 0u; k < 10u; k++) {
                    uint32_t bit = 1u << rep.contacts[k].contact_id;
                    CHECK(rep.contacts[k].flags == MAGI_TOUCH_FLAG_ACTIVE);
                    CHECK(rep.contacts[k].contact_id <= MAGI_TOUCH_MAX_CONTACT_ID);
                    CHECK((usedAct & bit) == 0u);
                    usedAct |= bit;
                }
            }

            /* 8 active contacts (IDs 0..7) all jumping >240 px simultaneously: reserved_ids reserves 0..7 so
             * the 8 new points allocate IDs 8..15 internally; the report emits 8 releases (0..7) + 2 admitted (8, 9)
             * with zero release/active ID collision, and the remaining 6 deferred points land cleanly next frame. */
            memset(&tracker, 0, sizeof(tracker));
            memset(raw, 0, sizeof(raw));
            raw[0] = 8u;
            for (k = 0u; k < 8u; k++) {
                set_finger(raw, k, 0u, (uint16_t)(20u + k * 90u), 100u);
            }
            CHECK(magi_touch_parse_gsl_packet(raw, 1599u, &tracker, &rep));
            CHECK(rep.contact_count == 8u);

            memset(raw, 0, sizeof(raw));
            raw[0] = 8u;
            for (k = 0u; k < 8u; k++) {
                set_finger(raw, k, 0u, (uint16_t)(20u + k * 90u), 1000u);
            }
            CHECK(magi_touch_parse_gsl_packet(raw, 1599u, &tracker, &rep));
            CHECK(rep.contact_count == 10u); /* 8 releases (0..7) + 2 admitted (8, 9) */
            {
                uint32_t rMask = 0u, aMask = 0u;
                uint8_t  rCnt  = 0u, aCnt  = 0u;
                for (k = 0u; k < 10u; k++) {
                    uint32_t bit = 1u << rep.contacts[k].contact_id;
                    CHECK(rep.contacts[k].contact_id <= MAGI_TOUCH_MAX_CONTACT_ID);
                    if (rep.contacts[k].flags == MAGI_TOUCH_FLAG_RELEASE) {
                        CHECK((rMask & bit) == 0u);
                        rMask |= bit;
                        rCnt++;
                    } else {
                        CHECK(rep.contacts[k].flags == MAGI_TOUCH_FLAG_ACTIVE);
                        CHECK((aMask & bit) == 0u);
                        aMask |= bit;
                        aCnt++;
                    }
                }
                CHECK(rCnt == 8u && aCnt == 2u);
                CHECK(rMask == 0x00FFu && aMask == 0x0300u);
                CHECK((rMask & aMask) == 0u);

                /* Next frame: 2 admitted contacts preserve IDs 8 & 9; 6 deferred points land with distinct IDs <= 15. */
                CHECK(magi_touch_parse_gsl_packet(raw, 1600u, &tracker, &rep));
                CHECK(rep.contact_count == 8u);
                aMask = 0u;
                for (k = 0u; k < 8u; k++) {
                    uint32_t bit = 1u << rep.contacts[k].contact_id;
                    CHECK(rep.contacts[k].flags == MAGI_TOUCH_FLAG_ACTIVE);
                    CHECK(rep.contacts[k].contact_id <= MAGI_TOUCH_MAX_CONTACT_ID);
                    CHECK((aMask & bit) == 0u);
                    aMask |= bit;
                }
                CHECK((aMask & 0x0300u) == 0x0300u);
            }
            memset(&tracker, 0, sizeof(tracker));
        }

        /* Stateless GSL_NOID decode (tracker == NULL with id == 0). */
        memset(raw, 0, sizeof(raw));
        raw[0] = 2u;
        set_finger(raw, 0u, 0u, 135u, 442u);  /* scaled (120, 340) */
        set_finger(raw, 1u, 0u, 560u, 1040u); /* scaled (500, 800) */
        CHECK(magi_touch_decode_gsl_packet(raw, 1599u, &rep));
        CHECK(rep.contact_count == 2u);
        CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[0].contact_id == 0u);
        CHECK(rep.contacts[0].x == (MAGI_TOUCH_MAX_X - 120u) && rep.contacts[0].y == 340u);
        CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id == 1u);
        CHECK(rep.contacts[1].x == (MAGI_TOUCH_MAX_X - 500u) && rep.contacts[1].y == 800u);
    }

    /* Frame 5-6 (10-finger saturation swap WITH new finger at SLOT 0):
     * Release(9) + ALL 9 still-active fingers (cid 0..8) emitted; new cid=10 lands on next frame. */
    memset(raw, 0, sizeof(raw));
    raw[0] = 10u;
    for (k = 0u; k < 10u; k++) {
        set_finger(raw, k, (uint8_t)(k + 1u), (uint16_t)(50u + k * 20u), (uint16_t)(100u + k * 30u));
    }
    CHECK(magi_touch_parse_gsl_packet(raw, 1600u, &tracker, &rep));
    CHECK(rep.contact_count == 10u);

    memset(raw, 0, sizeof(raw));
    raw[0] = 10u;
    set_finger(raw, 0u, 11u, 672u, 650u); /* scaled (600, 500) */
    for (k = 0u; k < 9u; k++) {
        set_finger(raw, (uint8_t)(k + 1u), (uint8_t)(k + 1u), (uint16_t)(50u + k * 20u), (uint16_t)(100u + k * 30u));
    }
    CHECK(magi_touch_parse_gsl_packet(raw, 1700u, &tracker, &rep));
    CHECK(rep.contact_count == 10u);
    CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE && rep.contacts[0].contact_id == 9u);
    CHECK(rep.contacts[0].x == (MAGI_TOUCH_MAX_X - (((50u + 9u * 20u) * (MAGI_TOUCH_MAX_X + 1u)) / MAGI_TOUCH_RAW_MAX_X)) &&
          rep.contacts[0].y == (((100u + 9u * 30u) * (MAGI_TOUCH_MAX_Y + 1u)) / MAGI_TOUCH_RAW_MAX_Y));
    for (k = 0u; k < 9u; k++) {
        CHECK(rep.contacts[1u + k].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1u + k].contact_id == k);
    }

    CHECK(magi_touch_parse_gsl_packet(raw, 1800u, &tracker, &rep));
    CHECK(rep.contact_count == 10u);
    CHECK(rep.contacts[9].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[9].contact_id == 10u);
    CHECK(rep.contacts[9].x == (MAGI_TOUCH_MAX_X - 600u) && rep.contacts[9].y == 500u);

    /* Stateless wrapper. */
    memset(raw, 0, sizeof(raw));
    raw[0] = 1u;
    set_finger(raw, 0u, 1u, 50u, 100u);
    CHECK(magi_touch_decode_gsl_packet(raw, 2000u, &rep));
    CHECK(rep.contact_count == 1u && rep.contacts[0].flags == MAGI_TOUCH_FLAG_ACTIVE);

    /* Boundary and corrupt packet rejection (raw[0] == 11, all-0xFF, and partial 0xFF header) without mutating tracker. */
    raw[0] = 11u;
    CHECK(!magi_touch_parse_gsl_packet(raw, 2050u, &tracker, &rep));
    memset(raw, 0xFF, sizeof(raw));
    CHECK(!magi_touch_parse_gsl_packet(raw, 2100u, &tracker, &rep));
    raw[0] = 0u; /* raw[1..3] still 0xFF */
    CHECK(!magi_touch_parse_gsl_packet(raw, 2150u, &tracker, &rep));
    /* Partial second-chunk 0xFF fault in a finger slot (slot 8 at raw[36..39]) must also be rejected. */
    memset(raw, 0, sizeof(raw));
    raw[0] = 9u;
    for (k = 0u; k < 8u; k++) {
        set_finger(raw, (uint8_t)k, (uint8_t)(k + 1u), (uint16_t)(50u + k * 20u), (uint16_t)(100u + k * 20u));
    }
    raw[36] = 0xFFu; raw[37] = 0xFFu; raw[38] = 0xFFu; raw[39] = 0xFFu;
    CHECK(!magi_touch_parse_gsl_packet(raw, 2175u, &tracker, &rep));

    /* magi_touch_release_all emits explicit lift-off preserving last (x, y) for all 10 tracked contacts. */
    CHECK(magi_touch_release_all(2300u, &tracker, &rep));
    CHECK(rep.contact_count == 10u);
    for (k = 0u; k < 10u; k++) {
        CHECK(rep.contacts[k].flags == MAGI_TOUCH_FLAG_RELEASE);
    }
    CHECK(rep.contacts[9].contact_id == 10u && rep.contacts[9].x == (MAGI_TOUCH_MAX_X - 600u) && rep.contacts[9].y == 500u);
    CHECK(!magi_touch_release_all(2400u, &tracker, &rep));

    /* Verify firmware write-coalescing boundary rules (strictly 4B-aligned inside 0x00..0x7C). */
    {
        const gsl_fw_entry_t fw_seq[] = {
            { 0xF0u, 2u },  /* [0] page select: never coalesced */
            { 0x00u, 1u },  /* [1..8] 8 sequential SRAM entries: capped at 7 (28 B) */
            { 0x04u, 2u },
            { 0x08u, 3u },
            { 0x0Cu, 4u },
            { 0x10u, 5u },
            { 0x14u, 6u },
            { 0x18u, 7u },
            { 0x1Cu, 8u },
            { 0x78u, 9u },  /* [9..10] 0x78 + 0x7C coalesced (2), MUST NOT merge with [11] 0x80 */
            { 0x7Cu, 10u },
            { 0x80u, 11u }, /* [11..12] control regs >= 0x80: never coalesced */
            { 0x84u, 12u },
            { 0x01u, 13u }, /* [13..14] consecutive +4 unaligned offsets inside 0x00..0x7C: never coalesced */
            { 0x05u, 14u },
            { 0x20u, 15u }, /* [15..16] non-contiguous aligned offsets inside 0x00..0x7C: never coalesced */
            { 0x28u, 16u },
        };
        uint32_t n = (uint32_t)(sizeof(fw_seq) / sizeof(fw_seq[0]));
        CHECK(magi_touch_fw_coalesce_run(NULL, n, 0u) == 0u);
        CHECK(magi_touch_fw_coalesce_run(fw_seq, n, n) == 0u);
        CHECK(magi_touch_fw_coalesce_run(fw_seq, n, 0u) == 1u);
        CHECK(magi_touch_fw_coalesce_run(fw_seq, n, 1u) == 7u);
        CHECK(magi_touch_fw_coalesce_run(fw_seq, n, 9u) == 2u);
        CHECK(magi_touch_fw_coalesce_run(fw_seq, n, 11u) == 1u);
        CHECK(magi_touch_fw_coalesce_run(fw_seq, n, 13u) == 1u);
        CHECK(magi_touch_fw_coalesce_run(fw_seq, n, 15u) == 1u);
    }

    printf("magitouch_test: PASS\n");
    return 0;
}
