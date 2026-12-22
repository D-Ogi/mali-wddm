/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include "mali_gpu_id.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct mali_device_profile {
    mali_gpu_family_t family;
    const char *      arch_name;
    uint32_t          job_slot_count;
    uint32_t          max_as_count;
    bool              requires_mcu_firmware;
    bool              uses_aarch64_lpae;
} mali_device_profile_t;

/* Resolve per-architecture GPU profile from a decoded GPU_ID.
 * Returns false (fail closed) if the GPU family is unknown or unsupported. */
bool mali_profile_resolve(const mali_gpu_id_info_t * id, mali_device_profile_t * out);
