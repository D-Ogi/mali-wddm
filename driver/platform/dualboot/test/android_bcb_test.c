/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../android_bcb.h"

#include <stdio.h>
#include <string.h>

static int assert_true(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        return 1;
    }
    return 0;
}

int main(void)
{
    int fails = 0;
    magi_bcb_v1_t bcb;

    fails += assert_true(sizeof(magi_bcb_v1_t) == 32u, "magi_bcb_v1_t must be 32 bytes");

    magi_bcb_v1_init(&bcb, MAGI_BCB_SLOT_A);
    fails += assert_true(magi_bcb_v1_is_valid(&bcb), "init slot A valid");
    fails += assert_true(magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_A, "active slot A");
    fails += assert_true(memcmp(bcb.slot_suffix, "_a\0\0", 4) == 0, "suffix _a");

    fails += assert_true(magi_bcb_v1_switch_slot(&bcb, MAGI_BCB_SLOT_B), "switch to B");
    fails += assert_true(magi_bcb_v1_is_valid(&bcb), "slot B valid");
    fails += assert_true(magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_B, "active slot B");
    fails += assert_true(memcmp(bcb.slot_suffix, "_b\0\0", 4) == 0, "suffix _b");
    fails += assert_true(bcb.slot_info[MAGI_BCB_SLOT_B].priority == 15u, "B prio 15");
    fails += assert_true(bcb.slot_info[MAGI_BCB_SLOT_A].priority == 14u, "A prio 14");

    /* Corrupt a byte and ensure CRC validation rejects it. */
    bcb.slot_info[0].priority ^= 1u;
    fails += assert_true(!magi_bcb_v1_is_valid(&bcb), "corrupted BCB rejected");

    /* Switching repairs an uninitialized/corrupted BCB cleanly. */
    fails += assert_true(magi_bcb_v1_switch_slot(&bcb, MAGI_BCB_SLOT_A), "repair + switch to A");
    fails += assert_true(magi_bcb_v1_is_valid(&bcb), "repaired BCB valid");
    fails += assert_true(magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_A, "active A after repair");

    if (fails == 0) {
        puts("android_bcb_test: PASS");
    }
    return fails ? 1 : 0;
}
