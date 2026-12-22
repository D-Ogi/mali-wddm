/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "mali_profile.h"
#include <string.h>

bool mali_profile_resolve(const mali_gpu_id_info_t * id, mali_device_profile_t * out)
{
    if (!id || !out) return false;
    memset(out, 0, sizeof(*out));
    if (!id->supported) return false;

    switch (id->family) {
        case MALI_FAMILY_BIFROST_JM:
            out->family                = MALI_FAMILY_BIFROST_JM;
            out->arch_name             = "Bifrost (Job Manager)";
            out->job_slot_count        = 3u;
            out->max_as_count          = 8u;
            out->requires_mcu_firmware = false;
            out->uses_aarch64_lpae     = true;
            return true;
        default:
            return false;
    }
}
