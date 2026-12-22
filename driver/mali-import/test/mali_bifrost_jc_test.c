/* SPDX-License-Identifier: MIT */
#include "../mali_bifrost_jc.h"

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
    mali_v7_write_value_job_t job;

    mali_v7_pack_write_value_job(
        &job,
        1u,
        0u,
        0x0000000000010100ULL,
        MALI_V7_WRITE_VAL_IMM_64,
        0x4D41474952353632ULL,
        0x0000000000010040ULL);

    /* word[4]: Is64b=1 | Type=2<<1 (0x04) => 0x05, Index=1<<16 => 0x00010005 */
    fails += assert_true(job.words[4] == 0x00010005u, "job header w4 matches v7.xml");
    fails += assert_true(job.words[6] == 0x00010040u && job.words[7] == 0u, "next ptr");
    fails += assert_true(job.words[8] == 0x00010100u && job.words[9] == 0u, "target addr");
    fails += assert_true(job.words[10] == MALI_V7_WRITE_VAL_IMM_64, "write type IMM_64=7");
    fails += assert_true(job.words[12] == 0x52353632u && job.words[13] == 0x4D414749u, "immediate 64-bit value");

    mali_v7_pack_cache_flush_job(&job, 2u, 1u, 0ULL);
    fails += assert_true((job.words[4] & 0x3FFu) == (1u | (3u << 1) | (1u << 8) | (1u << 9)), "cache flush header");
    fails += assert_true(job.words[5] == 1u, "dep1=1");
    fails += assert_true(job.words[8] == 0x03030007u && job.words[9] == 0x00000003u, "cache flush masks");

    if (fails == 0) {
        puts("mali_bifrost_jc_test: PASS");
    }
    return fails ? 1 : 0;
}
