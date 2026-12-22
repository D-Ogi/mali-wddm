/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <stdint.h>

/* Versioned KMD -> UMD capability blob returned through KMTQAITYPE_UMDRIVERPRIVATE. */
#define MAGI_CAPS_MAGIC        0x4947414Du /* 'MAGI' */
#define MAGI_CAPS_VERSION      1u
#define MAGI_CAPS_BYTES        128u

#define MAGI_CAP_FLAG_DISPLAY_ONLY   (1u << 0)
#define MAGI_CAP_FLAG_JM_SUBMIT      (1u << 1)
#define MAGI_CAP_FLAG_LPAE_MMU       (1u << 2)
#define MAGI_CAP_FLAG_COHERENT_IO    (1u << 3)
#define MAGI_CAP_FLAG_FULL_WDDM      (1u << 4)
#define MAGI_CAP_FLAG_VOP_HW_FLIP    (1u << 5)
#define MAGI_CAP_FLAG_SCMI_DVFS      (1u << 6)
#define MAGI_CAP_FLAG_LAB_FLAVOUR    (1u << 31)

typedef struct magi_adapter_caps_v1 {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t flags;

    uint32_t gpu_id;
    uint32_t l2_features;
    uint32_t tiler_features;
    uint32_t mem_features;

    uint32_t mmu_features;
    uint32_t as_present;
    uint32_t js_present;
    uint32_t coherency_features;

    uint64_t shader_present;
    uint64_t tiler_present;
    uint64_t l2_present;

    uint32_t va_bits;
    uint32_t pa_bits;
    uint32_t luid_low;
    uint32_t luid_high;

    uint32_t kmd_major;
    uint32_t kmd_minor;
    uint32_t kmd_patch;
    uint32_t board_id;

    uint32_t reserved[6];
} magi_adapter_caps_v1_t;

typedef char magi_adapter_caps_v1_size_check[
    sizeof(magi_adapter_caps_v1_t) == MAGI_CAPS_BYTES ? 1 : -1];
