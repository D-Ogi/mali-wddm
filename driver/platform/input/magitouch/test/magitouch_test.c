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
    raw[4u + slot * 4u + 0u] = (uint8_t)(y & 0xFFu);
    raw[4u + slot * 4u + 1u] = (uint8_t)((y >> 8) & 0x0Fu);
    raw[4u + slot * 4u + 2u] = (uint8_t)(x & 0xFFu);
    raw[4u + slot * 4u + 3u] = (uint8_t)(((x >> 8) & 0x0Fu) | ((fid & 0x0Fu) << 4));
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

    /* Frame 1: 2-finger touch on DOOGEE U10 800x1280 panel + duplicate finger ID ignored. */
    memset(raw, 0, sizeof(raw));
    raw[0] = 3u;
    set_finger(raw, 0u, 1u, 400u, 640u);
    set_finger(raw, 1u, 15u, 950u, 1500u); /* upper ID boundary fid=15 -> cid=14, clamped to 799x1279 */
    set_finger(raw, 2u, 1u, 100u, 200u);   /* duplicate fid=1 -> skipped */

    CHECK(magi_touch_parse_gsl_packet(raw, 1234u, &tracker, &rep));
    CHECK(rep.report_id == MAGI_TOUCH_REPORT_ID);
    CHECK(rep.scan_time == 1234u);
    CHECK(rep.contact_count == 2u);
    CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[0].contact_id == 0u);
    CHECK(rep.contacts[0].x == 400u && rep.contacts[0].y == 640u);
    CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id == 14u);
    CHECK(rep.contacts[1].x == MAGI_TOUCH_MAX_X && rep.contacts[1].y == MAGI_TOUCH_MAX_Y);

    /* Corrupt packet with malformed id == 0 must be rejected without mutating active tracker state. */
    memset(raw, 0, sizeof(raw));
    raw[0] = 1u;
    set_finger(raw, 0u, 0u, 60u, 50u);
    CHECK(!magi_touch_parse_gsl_packet(raw, 1250u, &tracker, &rep));

    /* Frame 2 (2 -> 1): Finger 15 (cid=14) lifts while Finger 1 moves; release preserves last (x, y). */
    memset(raw, 0, sizeof(raw));
    raw[0] = 1u;
    set_finger(raw, 0u, 1u, 410u, 650u);

    CHECK(magi_touch_parse_gsl_packet(raw, 1334u, &tracker, &rep));
    CHECK(rep.contact_count == 2u);
    CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE && rep.contacts[0].contact_id == 14u);
    CHECK(rep.contacts[0].x == MAGI_TOUCH_MAX_X && rep.contacts[0].y == MAGI_TOUCH_MAX_Y);
    CHECK(rep.contacts[1].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1].contact_id == 0u);
    CHECK(rep.contacts[1].x == 410u && rep.contacts[1].y == 650u);

    /* Frame 3 (1 -> 0): Finger 1 lifts; release preserves (410, 650). */
    memset(raw, 0, sizeof(raw));
    raw[0] = 0u;
    CHECK(magi_touch_parse_gsl_packet(raw, 1434u, &tracker, &rep));
    CHECK(rep.contact_count == 1u);
    CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE && rep.contacts[0].contact_id == 0u);
    CHECK(rep.contacts[0].x == 410u && rep.contacts[0].y == 650u);

    /* Frame 4 (0 -> 0): Idle frame produces 0 contacts. */
    CHECK(magi_touch_parse_gsl_packet(raw, 1534u, &tracker, &rep));
    CHECK(rep.contact_count == 0u);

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
    set_finger(raw, 0u, 11u, 600u, 500u);
    for (k = 0u; k < 9u; k++) {
        set_finger(raw, (uint8_t)(k + 1u), (uint8_t)(k + 1u), (uint16_t)(50u + k * 20u), (uint16_t)(100u + k * 30u));
    }
    CHECK(magi_touch_parse_gsl_packet(raw, 1700u, &tracker, &rep));
    CHECK(rep.contact_count == 10u);
    CHECK(rep.contacts[0].flags == MAGI_TOUCH_FLAG_RELEASE && rep.contacts[0].contact_id == 9u);
    CHECK(rep.contacts[0].x == (50u + 9u * 20u) && rep.contacts[0].y == (100u + 9u * 30u));
    for (k = 0u; k < 9u; k++) {
        CHECK(rep.contacts[1u + k].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[1u + k].contact_id == k);
    }

    CHECK(magi_touch_parse_gsl_packet(raw, 1800u, &tracker, &rep));
    CHECK(rep.contact_count == 10u);
    CHECK(rep.contacts[9].flags == MAGI_TOUCH_FLAG_ACTIVE && rep.contacts[9].contact_id == 10u);
    CHECK(rep.contacts[9].x == 600u && rep.contacts[9].y == 500u);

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
    CHECK(rep.contacts[9].contact_id == 10u && rep.contacts[9].x == 600u && rep.contacts[9].y == 500u);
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
