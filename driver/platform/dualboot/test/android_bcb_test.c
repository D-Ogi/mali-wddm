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
    fails += assert_true(memcmp(bcb.magic, "\0AB0", 4) == 0, "magic \\0AB0");
    fails += assert_true(bcb.slot_info[MAGI_BCB_SLOT_A].priority == 15u, "A prio 15");
    fails += assert_true(bcb.slot_info[MAGI_BCB_SLOT_B].priority == 14u, "B prio 14");
    fails += assert_true(bcb.slot_info[MAGI_BCB_SLOT_A].tries_remaining == 0u && bcb.slot_info[MAGI_BCB_SLOT_A].successful_boot == 1u, "A slot_normalize safe");
    fails += assert_true(bcb.slot_info[MAGI_BCB_SLOT_B].tries_remaining == 0u && bcb.slot_info[MAGI_BCB_SLOT_B].successful_boot == 1u, "B slot_normalize safe");

    fails += assert_true(magi_bcb_v1_switch_slot(&bcb, MAGI_BCB_SLOT_B), "switch to B");
    fails += assert_true(magi_bcb_v1_is_valid(&bcb), "slot B valid");
    fails += assert_true(magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_B, "active slot B");
    fails += assert_true(bcb.slot_info[MAGI_BCB_SLOT_B].priority == 15u, "B prio 15");
    fails += assert_true(bcb.slot_info[MAGI_BCB_SLOT_A].priority == 14u, "A prio 14");
    fails += assert_true(bcb.slot_info[MAGI_BCB_SLOT_B].tries_remaining == 0u && bcb.slot_info[MAGI_BCB_SLOT_B].successful_boot == 1u, "B switched slot_normalize safe");
    fails += assert_true(bcb.slot_info[MAGI_BCB_SLOT_A].tries_remaining == 0u && bcb.slot_info[MAGI_BCB_SLOT_A].successful_boot == 1u, "A switched slot_normalize safe");

    /* Corrupt a byte and ensure CRC validation rejects it. */
    bcb.slot_info[0].priority ^= 1u;
    fails += assert_true(!magi_bcb_v1_is_valid(&bcb), "corrupted BCB rejected");

    /* Switching repairs an uninitialized/corrupted BCB cleanly. */
    fails += assert_true(magi_bcb_v1_switch_slot(&bcb, MAGI_BCB_SLOT_A), "repair + switch to A");
    fails += assert_true(magi_bcb_v1_is_valid(&bcb), "repaired BCB valid");
    fails += assert_true(magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_A, "active A after repair");

    /* Verify libavb_ab slot_is_bootable() semantics (M12). */
    /* Case 1: B has higher priority (15) but is unbootable (tries=0, successful=0); A (prio=14, ok) wins. */
    magi_bcb_v1_init(&bcb, MAGI_BCB_SLOT_B);
    bcb.slot_info[MAGI_BCB_SLOT_B].successful_boot = 0u;
    bcb.slot_info[MAGI_BCB_SLOT_B].tries_remaining = 0u;
    {
        uint32_t crc = magi_bcb_crc32((const uint8_t *)&bcb, offsetof(magi_bcb_v1_t, crc32_be));
        bcb.crc32_be[0] = (uint8_t)((crc >> 24) & 0xFFu);
        bcb.crc32_be[1] = (uint8_t)((crc >> 16) & 0xFFu);
        bcb.crc32_be[2] = (uint8_t)((crc >>  8) & 0xFFu);
        bcb.crc32_be[3] = (uint8_t)( crc        & 0xFFu);
    }
    fails += assert_true(magi_bcb_v1_is_valid(&bcb), "unbootable-B BCB valid");
    fails += assert_true(magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_A, "unbootable B falls back to bootable A");

    /* Case 2: B has tries_remaining=1 (successful=0) and higher priority -> B is bootable and wins. */
    bcb.slot_info[MAGI_BCB_SLOT_B].tries_remaining = 1u;
    {
        uint32_t crc = magi_bcb_crc32((const uint8_t *)&bcb, offsetof(magi_bcb_v1_t, crc32_be));
        bcb.crc32_be[0] = (uint8_t)((crc >> 24) & 0xFFu);
        bcb.crc32_be[1] = (uint8_t)((crc >> 16) & 0xFFu);
        bcb.crc32_be[2] = (uint8_t)((crc >>  8) & 0xFFu);
        bcb.crc32_be[3] = (uint8_t)( crc        & 0xFFu);
    }
    fails += assert_true(magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_B, "B with tries_remaining>0 wins");

    /* Case 3: A unbootable (priority=0), B bootable -> B wins. */
    bcb.slot_info[MAGI_BCB_SLOT_A].priority = 0u;
    bcb.slot_info[MAGI_BCB_SLOT_B].priority = 1u;
    {
        uint32_t crc = magi_bcb_crc32((const uint8_t *)&bcb, offsetof(magi_bcb_v1_t, crc32_be));
        bcb.crc32_be[0] = (uint8_t)((crc >> 24) & 0xFFu);
        bcb.crc32_be[1] = (uint8_t)((crc >> 16) & 0xFFu);
        bcb.crc32_be[2] = (uint8_t)((crc >>  8) & 0xFFu);
        bcb.crc32_be[3] = (uint8_t)( crc        & 0xFFu);
    }
    fails += assert_true(magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_B, "only B bootable wins");

    /* Case 4: Equal priority both bootable -> tie goes to A. */
    bcb.slot_info[MAGI_BCB_SLOT_A].priority = 15u;
    bcb.slot_info[MAGI_BCB_SLOT_A].successful_boot = 1u;
    bcb.slot_info[MAGI_BCB_SLOT_B].priority = 15u;
    bcb.slot_info[MAGI_BCB_SLOT_B].successful_boot = 1u;
    bcb.slot_info[MAGI_BCB_SLOT_B].tries_remaining = 0u;
    {
        uint32_t crc = magi_bcb_crc32((const uint8_t *)&bcb, offsetof(magi_bcb_v1_t, crc32_be));
        bcb.crc32_be[0] = (uint8_t)((crc >> 24) & 0xFFu);
        bcb.crc32_be[1] = (uint8_t)((crc >> 16) & 0xFFu);
        bcb.crc32_be[2] = (uint8_t)((crc >>  8) & 0xFFu);
        bcb.crc32_be[3] = (uint8_t)( crc        & 0xFFu);
    }
    fails += assert_true(magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_A, "equal priority tie goes to A");

    /* Case 5: Neither bootable -> fallback A. */
    bcb.slot_info[MAGI_BCB_SLOT_A].priority = 0u;
    bcb.slot_info[MAGI_BCB_SLOT_B].priority = 0u;
    {
        uint32_t crc = magi_bcb_crc32((const uint8_t *)&bcb, offsetof(magi_bcb_v1_t, crc32_be));
        bcb.crc32_be[0] = (uint8_t)((crc >> 24) & 0xFFu);
        bcb.crc32_be[1] = (uint8_t)((crc >> 16) & 0xFFu);
        bcb.crc32_be[2] = (uint8_t)((crc >>  8) & 0xFFu);
        bcb.crc32_be[3] = (uint8_t)( crc        & 0xFFu);
    }
    fails += assert_true(magi_bcb_v1_active_slot(&bcb) == MAGI_BCB_SLOT_A, "neither bootable falls back to A");

    if (fails == 0) {
        puts("android_bcb_test: PASS");
    }
    return fails ? 1 : 0;
}
