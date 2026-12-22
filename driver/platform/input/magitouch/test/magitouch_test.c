/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../magitouch_hid.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    uint8_t raw[44];
    magi_hid_touch_report_t rep;

    assert(g_MagiTouchHidReportDescLen > 200u);
    assert(sizeof(magi_hid_touch_report_t) == 64u);

    /* Simulate 2-finger touch on DOOGEE U10 800x1280 panel:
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

    assert(magi_touch_decode_gsl_packet(raw, 1234u, &rep));
    assert(rep.report_id == MAGI_TOUCH_REPORT_ID);
    assert(rep.scan_time == 1234u);
    assert(rep.contact_count == 2u);
    assert(rep.contacts[0].flags == 0x03u && rep.contacts[0].contact_id == 0u);
    assert(rep.contacts[0].x == 400u && rep.contacts[0].y == 640u);
    assert(rep.contacts[1].flags == 0x03u && rep.contacts[1].contact_id == 1u);
    assert(rep.contacts[1].x == MAGI_TOUCH_MAX_X && rep.contacts[1].y == MAGI_TOUCH_MAX_Y);

    printf("magitouch_test: PASS\n");
    return 0;
}
