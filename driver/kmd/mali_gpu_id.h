/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum mali_gpu_family {
    MALI_FAMILY_UNKNOWN = 0,
    MALI_FAMILY_BIFROST_JM = 1,
    MALI_FAMILY_VALHALL_JM = 2,
    MALI_FAMILY_VALHALL_CSF = 3,
} mali_gpu_family_t;

typedef struct mali_gpu_id_info {
    uint32_t          raw;
    uint16_t          product_id;     /* raw >> 16 */
    uint8_t           arch_major;     /* [31:28] */
    uint8_t           arch_minor;     /* [27:24] */
    uint8_t           arch_rev;       /* [23:20] */
    uint8_t           product_major;  /* [19:16] */
    uint8_t           version_major;  /* [15:12] */
    uint8_t           version_minor;  /* [11:4]  */
    uint8_t           version_status; /* [3:0]   */
    mali_gpu_family_t family;
    const char *      name;
    bool              supported;
} mali_gpu_id_info_t;

/* Decode a raw 32-bit Mali GPU_ID register value.
 * Unknown or zero GPU IDs fail closed (family = MALI_FAMILY_UNKNOWN, supported = false). */
void mali_gpu_id_decode(uint32_t raw_gpu_id, mali_gpu_id_info_t * out);

/* Extract VA and PA bit widths from the MMU_FEATURES register ([7:0] = VA, [15:8] = PA). */
void mali_mmu_features_decode(uint32_t mmu_features, uint32_t * out_va_bits, uint32_t * out_pa_bits);
