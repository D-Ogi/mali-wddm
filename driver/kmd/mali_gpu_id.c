/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "mali_gpu_id.h"
#include <string.h>

typedef struct mali_product_entry {
    uint16_t          product_id;
    mali_gpu_family_t family;
    const char *      name;
    bool              supported;
} mali_product_entry_t;

/* Known Arm Mali Bifrost/Valhall product IDs (raw GPU_ID >> 16).
 * Only Bifrost Job Manager GPUs are marked supported in early milestones. */
static const mali_product_entry_t MALI_PRODUCTS[] = {
    { 0x6221u, MALI_FAMILY_BIFROST_JM,  "Mali-G72",   true  },
    { 0x7093u, MALI_FAMILY_BIFROST_JM,  "Mali-G31",   true  },
    { 0x7212u, MALI_FAMILY_BIFROST_JM,  "Mali-G52",   true  },
    { 0x7402u, MALI_FAMILY_BIFROST_JM,  "Mali-G52r1", true  },
    { 0x9093u, MALI_FAMILY_VALHALL_JM,  "Mali-G57",   false },
    { 0xA867u, MALI_FAMILY_VALHALL_CSF, "Mali-G610",  false },
};

void mali_gpu_id_decode(uint32_t raw_gpu_id, mali_gpu_id_info_t * out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));

    out->raw            = raw_gpu_id;
    out->product_id     = (uint16_t)((raw_gpu_id >> 16) & 0xFFFFu);
    out->arch_major     = (uint8_t)((raw_gpu_id >> 28) & 0xFu);
    out->arch_minor     = (uint8_t)((raw_gpu_id >> 24) & 0xFu);
    out->arch_rev       = (uint8_t)((raw_gpu_id >> 20) & 0xFu);
    out->product_major  = (uint8_t)((raw_gpu_id >> 16) & 0xFu);
    out->version_major  = (uint8_t)((raw_gpu_id >> 12) & 0xFu);
    out->version_minor  = (uint8_t)((raw_gpu_id >> 4) & 0xFFu);
    out->version_status = (uint8_t)(raw_gpu_id & 0xFu);
    out->family         = MALI_FAMILY_UNKNOWN;
    out->name           = "Unknown";
    out->supported      = false;

    if (raw_gpu_id == 0u || raw_gpu_id == 0xFFFFFFFFu) {
        return;
    }

    for (size_t i = 0; i < sizeof(MALI_PRODUCTS) / sizeof(MALI_PRODUCTS[0]); ++i) {
        if (MALI_PRODUCTS[i].product_id == out->product_id) {
            out->family    = MALI_PRODUCTS[i].family;
            out->name      = MALI_PRODUCTS[i].name;
            out->supported = MALI_PRODUCTS[i].supported;
            return;
        }
    }
}

void mali_mmu_features_decode(uint32_t mmu_features, uint32_t * out_va_bits, uint32_t * out_pa_bits)
{
    if (out_va_bits) *out_va_bits = mmu_features & 0xFFu;
    if (out_pa_bits) *out_pa_bits = (mmu_features >> 8) & 0xFFu;
}
