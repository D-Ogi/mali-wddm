/* SPDX-License-Identifier: MIT */
#include "mali_bifrost_jc.h"

#include <string.h>

void mali_v7_pack_job_header(
    uint32_t out_words[8],
    uint8_t  job_type,
    uint16_t job_index,
    uint16_t dep1,
    uint16_t dep2,
    bool     barrier,
    bool     invalidate_cache,
    uint64_t next_job_va)
{
    uint32_t w4 = 1u; /* bit 0: Is 64b = true */

    if (!out_words) {
        return;
    }

    memset(out_words, 0, 8u * sizeof(uint32_t));

    w4 |= ((uint32_t)(job_type & 0x7Fu)) << 1;
    if (barrier) {
        w4 |= (1u << 8);
    }
    if (invalidate_cache) {
        w4 |= (1u << 9);
    }
    w4 |= ((uint32_t)job_index) << 16;

    out_words[4] = w4;
    out_words[5] = ((uint32_t)dep1) | (((uint32_t)dep2) << 16);
    out_words[6] = (uint32_t)(next_job_va & 0xFFFFFFFFULL);
    out_words[7] = (uint32_t)(next_job_va >> 32);
}

void mali_v7_pack_write_value_job(
    mali_v7_write_value_job_t *out,
    uint16_t                   job_index,
    uint16_t                   dep1,
    uint64_t                   target_gpu_va,
    uint32_t                   write_value_type,
    uint64_t                   immediate_value,
    uint64_t                   next_job_va)
{
    if (!out) {
        return;
    }

    memset(out, 0, sizeof(*out));
    mali_v7_pack_job_header(
        out->words,
        MALI_V7_JOB_TYPE_WRITE_VALUE,
        job_index,
        dep1,
        0u,
        false,
        false,
        next_job_va);

    /* Payload starts at offset 32 bytes (word 8), matching v7.xml Write Value Job Payload. */
    out->words[8]  = (uint32_t)(target_gpu_va & 0xFFFFFFFFULL);
    out->words[9]  = (uint32_t)(target_gpu_va >> 32);
    out->words[10] = write_value_type;
    out->words[11] = 0u;
    out->words[12] = (uint32_t)(immediate_value & 0xFFFFFFFFULL);
    out->words[13] = (uint32_t)(immediate_value >> 32);
}

void mali_v7_pack_cache_flush_job(
    mali_v7_write_value_job_t *out,
    uint16_t                   job_index,
    uint16_t                   dep1,
    uint64_t                   next_job_va)
{
    if (!out) {
        return;
    }

    memset(out, 0, sizeof(*out));
    mali_v7_pack_job_header(
        out->words,
        MALI_V7_JOB_TYPE_CACHE_FLUSH,
        job_index,
        dep1,
        0u,
        true,
        true,
        next_job_va);

    /* Clean + Invalidate Shader LS, JM, Tiler, and L2 (v7.xml Cache Flush Job Payload). */
    out->words[8] = 0x03030007u;
    out->words[9] = 0x00000003u;
}
