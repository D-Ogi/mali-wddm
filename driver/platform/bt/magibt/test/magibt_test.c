/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../magibt_hci.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    magi_h4_framer_t f;
    magi_h4_framer_reset(&f);

    /* HCI Command Complete event for Reset (0x0C03): 04 0E 04 01 03 0C 00 */
    const uint8_t evt[] = { 0x04u, 0x0Eu, 0x04u, 0x01u, 0x03u, 0x0Cu, 0x00u };
    /* Feed junk prefix bytes first to verify re-sync. */
    assert(!magi_h4_framer_push(&f, 0xFFu));
    assert(!magi_h4_framer_push(&f, 0x00u));
    for (size_t i = 0; i < sizeof(evt) - 1u; i++) {
        assert(!magi_h4_framer_push(&f, evt[i]));
    }
    assert(magi_h4_framer_push(&f, evt[sizeof(evt) - 1u]));
    assert(f.len == sizeof(evt));
    assert(f.buf[1] == 0x0Eu && f.buf[6] == 0x00u);

    /* ACL packet: 02 40 20 03 00 AA BB CC */
    magi_h4_framer_reset(&f);
    const uint8_t acl[] = { 0x02u, 0x40u, 0x20u, 0x03u, 0x00u, 0xAAu, 0xBBu, 0xCCu };
    for (size_t i = 0; i < sizeof(acl) - 1u; i++) {
        assert(!magi_h4_framer_push(&f, acl[i]));
    }
    assert(magi_h4_framer_push(&f, acl[sizeof(acl) - 1u]));
    assert(f.len == sizeof(acl) && f.buf[7] == 0xCCu);

    printf("magibt_test: PASS\n");
    return 0;
}
