/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <stdint.h>

/* Private D3DKMTEscape wire header for Magi diagnostics and bring-up.
 * Write/raw MMIO opcodes are compiled out unless MAGI_WDDM_LAB_FLAVOUR is set. */
#define MAGI_ESCAPE_MAGIC      0x4547414Du /* 'MAGE' */
#define MAGI_ESCAPE_VERSION    1u

typedef enum magi_escape_op {
    MAGI_ESC_OP_QUERY_IDENTITY = 1u,      /* Read-only adapter and GPU_ID query (release allowed) */
    MAGI_ESC_OP_QUERY_STATS    = 2u,      /* Read-only submission and fault counters (release allowed) */
    MAGI_ESC_OP_SUBMIT_JOB     = 3u,      /* Submit Bifrost JM job chain (JS0/JS1/JS2) */
    MAGI_ESC_OP_WAIT_FENCE     = 4u,      /* Wait/poll completed fence on a JM slot */
    MAGI_ESC_OP_GET_VOP_INFO   = 5u,      /* Query VOP2 scanout/VSync state */
    MAGI_ESC_OP_GPU_SELFTEST   = 6u,      /* Stage M5: LPAE MMU + Bifrost Write-Value Job hardware selftest */
    MAGI_ESC_OP_RAMOOPS_LOG    = 7u,      /* Bounded telemetry append to RK3562 console-ramoops-0 (DOOGEE U10 only) */
    MAGI_ESC_OP_BO_MAP         = 8u,      /* Pin user-mode VA pages and map into Mali LPAE AS0 */
    MAGI_ESC_OP_BO_UNMAP       = 9u,      /* Unmap GPU VA from Mali LPAE AS0 and unlock pages */
    MAGI_ESC_OP_LAB_MMIO_READ  = 0x1001u, /* Gated: MAGI_WDDM_LAB_FLAVOUR only */
} magi_escape_op_t;

#define MAGI_BO_MAP_FLAG_EXEC                 (1u << 0)
#define MAGI_BO_MAP_FLAG_READONLY             (1u << 1)
#define MAGI_BO_MAP_FLAG_GPU_ONLY             (1u << 2) /* GPU-private BO: skip per-submit/wait CPU cache maintenance */

#define MAGI_JOB_SUBMIT_FLAG_SKIP_CPU_FLUSH   (1u << 0) /* Caller asserts no CPU writes since prior flush in batch */

#define MAGI_FENCE_WAIT_SLOT_MASK             0xFFu
#define MAGI_FENCE_WAIT_FLAG_NO_CPU_INVAL     (1u << 31) /* Internal GPU->GPU barrier: skip CPU D-cache invalidate */

typedef struct magi_bo_map_req {
    uint64_t user_va;         /* Page-aligned user-mode virtual address */
    uint64_t size_bytes;      /* Page-aligned byte size (max 32 MiB per BO) */
    uint32_t flags;           /* MAGI_BO_MAP_FLAG_* */
    uint32_t out_handle;      /* Assigned kernel BO handle */
    uint64_t out_gpu_va;      /* Assigned GPU virtual address in AS0 */
} magi_bo_map_req_t;

typedef struct magi_bo_unmap_req {
    uint32_t handle;          /* Handle returned by MAGI_ESC_OP_BO_MAP */
    uint32_t reserved;
} magi_bo_unmap_req_t;

typedef struct magi_gpu_selftest_reply {
    uint64_t expected_magic;
    uint64_t observed_magic;
    uint64_t gpu_cycle_counter;
    uint32_t passed;
    uint32_t js_status;
    uint32_t mmu_fault_count;
    uint32_t elapsed_us;
} magi_gpu_selftest_reply_t;

typedef struct magi_job_submit_req {
    uint32_t slot;            /* 0=Fragment(JS0), 1=Vertex/Tiler(JS1), 2=Compute(JS2) */
    uint32_t as_id;           /* Hardware address space 0..7 */
    uint64_t jc_gpu_va;       /* 64-byte aligned Bifrost Job Chain GPU virtual address */
    uint64_t affinity_mask;   /* Core affinity bitmask (0 = all ready cores) */
    uint32_t config_flags;    /* Optional flush/clean bits */
    uint32_t out_fence_id;    /* Assigned monotonic submission fence */
} magi_job_submit_req_t;

typedef struct magi_fence_wait_req {
    uint32_t slot;            /* 0..2 | optional MAGI_FENCE_WAIT_FLAG_NO_CPU_INVAL */
    uint32_t target_fence;    /* Target fence to check/wait */
    uint32_t timeout_ms;      /* Bounded wait in ms (0 = non-blocking poll) */
    uint32_t completed_fence; /* Latest retired hardware fence */
} magi_fence_wait_req_t;

typedef struct magi_vop_info_reply {
    uint64_t active_fb_phys;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t vop_hw_flip_active;
    uint32_t vop_win_mst_offset;
    uint32_t vsync_count;
    uint32_t reserved;
} magi_vop_info_reply_t;

typedef struct magi_escape_header {
    uint32_t magic;
    uint32_t version;
    uint32_t opcode;
    uint32_t payload_bytes;
    int32_t  status;
    uint32_t reserved;
} magi_escape_header_t;

typedef char magi_escape_header_size_check[
    sizeof(magi_escape_header_t) == 24u ? 1 : -1];
