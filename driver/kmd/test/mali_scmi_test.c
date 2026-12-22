/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../mali_scmi_proto.h"

#include <stdio.h>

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
    magi_scmi_shmem_t shm;
    int32_t st = -1;
    uint64_t hz = 0ULL;

    /* 1. Build CLOCK_RATE_GET for RK3562 clk_mali (id=9) */
    fails += assert_true(magi_scmi_build_clock_rate_get(&shm, 9u, 1u), "build rate_get");
    fails += assert_true(shm.length == 8u, "rate_get length=8");
    fails += assert_true(shm.payload[0] == 9u, "rate_get clk_id=9");
    fails += assert_true(((shm.msg_header >> 10) & 0xFFu) == 0x14u, "proto=0x14");
    fails += assert_true((shm.msg_header & 0xFFu) == 0x06u, "msg_id=0x06");

    /* 2. Build CLOCK_RATE_SET within 300..900 MHz board envelope */
    fails += assert_true(
        magi_scmi_build_clock_rate_set(&shm, 9u, 800000000ULL, 300000000ULL, 900000000ULL, 2u),
        "800 MHz admitted");
    fails += assert_true(shm.length == 20u, "rate_set length=20");
    fails += assert_true(shm.payload[2] == 800000000u, "rate_lo=800MHz");

    /* 3. Out-of-envelope frequencies fail closed */
    fails += assert_true(
        !magi_scmi_build_clock_rate_set(&shm, 9u, 1200000000ULL, 300000000ULL, 900000000ULL, 3u),
        "1200 MHz overclock rejected");
    fails += assert_true(
        !magi_scmi_build_clock_rate_set(&shm, 9u, 100000000ULL, 300000000ULL, 900000000ULL, 4u),
        "100 MHz underclock rejected");

    /* 4. Parse valid 900 MHz reply */
    shm.channel_status = MAGI_SCMI_CH_STATUS_FREE;
    shm.length         = 16u;
    shm.payload[0]     = 0u;
    shm.payload[1]     = 900000000u;
    shm.payload[2]     = 0u;
    fails += assert_true(magi_scmi_parse_clock_rate_reply(&shm, &st, &hz), "parse reply");
    fails += assert_true(st == 0 && hz == 900000000ULL, "reply=900MHz");

    if (fails == 0) {
        puts("mali_scmi_test: PASS");
    }
    return fails ? 1 : 0;
}
