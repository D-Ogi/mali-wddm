/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../magitouch_hid.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    uint8_t raw[44];
    magi_hid_touch_report_t rep;
    magi_touch_tracker_t tracker;

    assert(g_MagiTouchHidReportDescLen > 200u);
    assert(sizeof(magi_hid_touch_report_t) == 64u);
    memset(&tracker, 0, sizeof(tracker));

    /* Frame 1: 2-finger touch on DOOGEE U10 800x1280 panel:
     * Finger 1: ID=1, X=400, Y=640
     * Finger 2: ID=2, X=950 (clamped to 799), Y=1500 (clamped to 1279) */
    memset(raw, 0, sizeof(raw));
    raw[0] = 2u;
    raw[4] = (uint8_t)(640u & 0xFFu);
    raw[5] = (uint8_t)((640u >> 8) & 0x0Fu);
    raw[6] = (uint8_t)(400u & 0xFFu);
    raw[7] = (uint8_t)(((400u >> 8) & 0x0Fu) | (1u << 4));

    raw[8]  = (uint8_t)(1500u & 0xFFu);
    raw[9]  = (uint8_t)((1500u >> 8) & 0x0Fu);
    raw[10] = (uint8_t)(950u & 0xFFu);
    raw[11] = (uint8_t)(((950u >> 8) & 0x0Fu) | (2u << 4));

    assert(magi_touch_parse_gsl_packet(raw, 1234u, &tracker, &rep));
    assert(rep.report_id == MAGI_TOUCH_REPORT_ID);
    assert(rep.scan_time == 1234u);
    assert(rep.contact_count == 2u);
    assert(rep.contacts[0].flags == 0x03u && rep.contacts[0].contact_id == 0u);
    assert(rep.contacts[0].x == 400u && rep.contacts[0].y == 640u);
    assert(rep.contacts[1].flags == 0x03u && rep.contacts[1].contact_id == 1u);
    assert(rep.contacts[1].x == MAGI_TOUCH_MAX_X && rep.contacts[1].y == MAGI_TOUCH_MAX_Y);

    /* Frame 2 (2 -> 1): Finger 2 lifts off while Finger 1 moves to (410, 650).
     * Release entry is emitted first (contact 1 flags=0x00), followed by active contact 0 (flags=0x03). */
    memset(raw, 0, sizeof(raw));
    raw[0] = 1u;
    raw[4] = (uint8_t)(650u & 0xFFu);
    raw[5] = (uint8_t)((650u >> 8) & 0x0Fu);
    raw[6] = (uint8_t)(410u & 0xFFu);
    raw[7] = (uint8_t)(((410u >> 8) & 0x0Fu) | (1u << 4));

    assert(magi_touch_parse_gsl_packet(raw, 1334u, &tracker, &rep));
    assert(rep.contact_count == 2u);
    assert(rep.contacts[0].flags == 0x00u && rep.contacts[0].contact_id == 1u);
    assert(rep.contacts[0].x == MAGI_TOUCH_MAX_X && rep.contacts[0].y == MAGI_TOUCH_MAX_Y);
    assert(rep.contacts[1].flags == 0x03u && rep.contacts[1].contact_id == 0u);
    assert(rep.contacts[1].x == 410u && rep.contacts[1].y == 650u);

    /* Frame 3 (1 -> 0): Finger 1 lifts off; must emit explicit release for contact 0. */
    memset(raw, 0, sizeof(raw));
    raw[0] = 0u;
    assert(magi_touch_parse_gsl_packet(raw, 1434u, &tracker, &rep));
    assert(rep.contact_count == 1u);
    assert(rep.contacts[0].flags == 0x00u && rep.contacts[0].contact_id == 0u);
    assert(rep.contacts[0].x == 410u && rep.contacts[0].y == 650u);

    /* Frame 4 (0 -> 0): Idle frame produces 0 contacts (no spurious release). */
    assert(magi_touch_parse_gsl_packet(raw, 1534u, &tracker, &rep));
    assert(rep.contact_count == 0u);

    /* Frame 5-6 (10-finger saturation swap): 10 active fingers (IDs 1..10 -> cid 0..9),
     * then finger ID 10 (cid 9) lifts while finger ID 11 (cid 10) lands in the SAME frame.
     * Release for cid 9 MUST be emitted (never dropped at 10-contact saturation). */
    memset(raw, 0, sizeof(raw));
    raw[0] = 10u;
    for (uint8_t k = 0u; k < 10u; k++) {
        uint16_t px = (uint16_t)(50u + k * 20u);
        uint16_t py = (uint16_t)(100u + k * 30u);
        uint8_t  fid = (uint8_t)(k + 1u);
        raw[4u + k * 4u + 0u] = (uint8_t)(py & 0xFFu);
        raw[4u + k * 4u + 1u] = (uint8_t)((py >> 8) & 0x0Fu);
        raw[4u + k * 4u + 2u] = (uint8_t)(px & 0xFFu);
        raw[4u + k * 4u + 3u] = (uint8_t)(((px >> 8) & 0x0Fu) | (fid << 4));
    }
    assert(magi_touch_parse_gsl_packet(raw, 1600u, &tracker, &rep));
    assert(rep.contact_count == 10u);

    /* Replace slot 9 (fid=10 -> cid=9) with fid=11 (cid=10). */
    raw[4u + 9u * 4u + 0u] = (uint8_t)(500u & 0xFFu);
    raw[4u + 9u * 4u + 1u] = (uint8_t)((500u >> 8) & 0x0Fu);
    raw[4u + 9u * 4u + 2u] = (uint8_t)(600u & 0xFFu);
    raw[4u + 9u * 4u + 3u] = (uint8_t)(((600u >> 8) & 0x0Fu) | (11u << 4));
    assert(magi_touch_parse_gsl_packet(raw, 1700u, &tracker, &rep));
    assert(rep.contact_count == 10u);
    assert(rep.contacts[0].flags == 0x00u && rep.contacts[0].contact_id == 9u);
    assert(rep.contacts[0].x == (50u + 9u * 20u) && rep.contacts[0].y == (100u + 9u * 30u));

    /* Next frame with same 10 active fingers: cid=10 now lands cleanly with flags=0x03. */
    assert(magi_touch_parse_gsl_packet(raw, 1800u, &tracker, &rep));
    assert(rep.contact_count == 10u);
    assert(rep.contacts[9].flags == 0x03u && rep.contacts[9].contact_id == 10u);
    assert(rep.contacts[9].x == 600u && rep.contacts[9].y == 500u);

    /* Stateless wrapper still works cleanly. */
    raw[0] = 1u;
    raw[4] = (uint8_t)(100u & 0xFFu);
    raw[6] = (uint8_t)(50u & 0xFFu);
    raw[7] = (uint8_t)(1u << 4);
    assert(magi_touch_decode_gsl_packet(raw, 2000u, &rep));
    assert(rep.contact_count == 1u && rep.contacts[0].flags == 0x03u);

    printf("magitouch_test: PASS\n");
    return 0;
}
