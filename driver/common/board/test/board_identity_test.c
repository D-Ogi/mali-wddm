/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../board_identity.h"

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
    magi_board_envelope_t env;

    /* 1. Qualified DOOGEE U10 / RK3562 with live Mali-G52 r1p0 GPU_ID */
    env = magi_board_admit("MALI0052", "RK3562GPU", 0x74021000u);
    fails += assert_true(env.board_id == MAGI_BOARD_RK3562_DOOGEE_U10, "U10 admitted");
    fails += assert_true(env.reason == MAGI_BOARD_OK, "U10 reason OK");
    fails += assert_true(env.pmu_allowed && env.scmi_dvfs_allowed && env.vop_flip_allowed, "U10 caps enabled");
    fails += assert_true(env.min_gpu_khz == 300000u && env.max_gpu_khz == 900000u, "U10 DVFS envelope");
    fails += assert_true(env.scmi_clk_id == 9u, "U10 SCMI clk_id=9");

    /* 2. Pre-power-on probe (gpu_id_raw == 0 before PMU wake) still admits U10 */
    env = magi_board_admit("mali0052", "rk3562gpu", 0u);
    fails += assert_true(env.board_id == MAGI_BOARD_RK3562_DOOGEE_U10, "case-insensitive pre-wake U10 admitted");

    /* 3. GPU mismatch fails closed (e.g. Mali-G31 0x7093 on RK3562 CID) */
    env = magi_board_admit("MALI0052", "RK3562GPU", 0x70930000u);
    fails += assert_true(env.board_id == MAGI_BOARD_NONE, "GPU mismatch denied");
    fails += assert_true(env.reason == MAGI_BOARD_REASON_GPU_MISMATCH, "mismatch reason");
    fails += assert_true(!env.pmu_allowed && !env.scmi_dvfs_allowed && !env.vop_flip_allowed, "zero caps on mismatch");

    /* 4. Unknown board fails closed with zero capabilities */
    env = magi_board_admit("MALI0052", "RK3566GPU", 0x74021000u);
    fails += assert_true(env.board_id == MAGI_BOARD_NONE, "unknown board denied");
    fails += assert_true(env.reason == MAGI_BOARD_REASON_UNKNOWN, "unknown reason");
    fails += assert_true(!env.pmu_allowed && !env.vop_flip_allowed, "zero caps on unknown");

    /* 5. Malformed NULL/empty HID fails closed */
    env = magi_board_admit(NULL, "RK3562GPU", 0x74021000u);
    fails += assert_true(env.board_id == MAGI_BOARD_NONE, "NULL HID denied");
    fails += assert_true(env.reason == MAGI_BOARD_REASON_MALFORMED, "malformed reason");

    if (fails == 0) {
        puts("board_identity_test: PASS");
    }
    return fails ? 1 : 0;
}
