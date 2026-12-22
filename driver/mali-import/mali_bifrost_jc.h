/* SPDX-License-Identifier: MIT */
/*
 * Arm Mali Bifrost v7 (Mali-G52) 64-byte Job Chain descriptor packers.
 * Field offsets and enums verified against Mesa src/panfrost/genxml/v7.xml (MIT).
 */
#ifndef MAGI_MALI_BIFROST_JC_H
#define MAGI_MALI_BIFROST_JC_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Mesa panfrost genxml/v7.xml: enum "Job Type" */
#define MALI_V7_JOB_TYPE_NULL            1u
#define MALI_V7_JOB_TYPE_WRITE_VALUE     2u
#define MALI_V7_JOB_TYPE_CACHE_FLUSH     3u
#define MALI_V7_JOB_TYPE_COMPUTE         4u
#define MALI_V7_JOB_TYPE_VERTEX          5u
#define MALI_V7_JOB_TYPE_TILER           7u
#define MALI_V7_JOB_TYPE_FRAGMENT        9u

/* Mesa panfrost genxml/v7.xml: enum "Write Value Type" */
#define MALI_V7_WRITE_VAL_CYCLE_COUNTER  1u
#define MALI_V7_WRITE_VAL_TIMESTAMP      2u
#define MALI_V7_WRITE_VAL_ZERO           3u
#define MALI_V7_WRITE_VAL_IMM_8          4u
#define MALI_V7_WRITE_VAL_IMM_16         5u
#define MALI_V7_WRITE_VAL_IMM_32         6u
#define MALI_V7_WRITE_VAL_IMM_64         7u

/* 64-byte aligned Bifrost v7 Write Value Job (Header 32 B + Payload 24 B + 8 B pad). */
typedef struct mali_v7_write_value_job {
    uint32_t words[16];
} mali_v7_write_value_job_t;

typedef char mali_v7_write_value_job_size_check[
    sizeof(mali_v7_write_value_job_t) == 64u ? 1 : -1];

#ifdef __cplusplus
extern "C" {
#endif

void mali_v7_pack_job_header(
    uint32_t out_words[8],
    uint8_t  job_type,
    uint16_t job_index,
    uint16_t dep1,
    uint16_t dep2,
    bool     barrier,
    bool     invalidate_cache,
    uint64_t next_job_va);

void mali_v7_pack_write_value_job(
    mali_v7_write_value_job_t *out,
    uint16_t                   job_index,
    uint16_t                   dep1,
    uint64_t                   target_gpu_va,
    uint32_t                   write_value_type,
    uint64_t                   immediate_value,
    uint64_t                   next_job_va);

void mali_v7_pack_cache_flush_job(
    mali_v7_write_value_job_t *out,
    uint16_t                   job_index,
    uint16_t                   dep1,
    uint64_t                   next_job_va);

#ifdef __cplusplus
}
#endif

#endif /* MAGI_MALI_BIFROST_JC_H */
