/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../mali_gpu_id.h"
#include "../mali_profile.h"
#include "../mali_regs.generated.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    mali_gpu_id_info_t info;
    mali_device_profile_t prof;

    /* Positive control: Unit A live silicon Mali-G52 r1p0 (0x07040002 -> GPU_ID 0x74021000, M12) */
    mali_gpu_id_decode(0x74021000u, &info);
    assert(info.product_id == 0x7402u);
    assert(info.arch_major == 7u);
    assert(info.arch_minor == 4u);
    assert(info.arch_rev == 0u);
    assert(info.product_major == 2u);
    assert(info.version_major == 1u);
    assert(info.version_minor == 0u);
    assert(info.family == MALI_FAMILY_BIFROST_JM);
    assert(strcmp(info.name, "Mali-G52r1") == 0);
    assert(info.supported == true);
    assert(mali_profile_resolve(&info, &prof) == true);

    /* Positive control: Mali-G52 r0p0 (Bifrost JM, product 0x7212) */
    mali_gpu_id_decode(0x72120000u, &info);
    assert(info.product_id == 0x7212u);
    assert(info.arch_major == 7u);
    assert(info.arch_minor == 2u);
    assert(info.arch_rev == 1u);
    assert(info.product_major == 2u);
    assert(info.family == MALI_FAMILY_BIFROST_JM);
    assert(strcmp(info.name, "Mali-G52") == 0);
    assert(info.supported == true);

    assert(mali_profile_resolve(&info, &prof) == true);
    assert(prof.job_slot_count == 3u);
    assert(prof.requires_mcu_firmware == false);
    assert(prof.uses_aarch64_lpae == true);

    /* Mali-G610 (Valhall CSF, 0xA867) is identified but not yet enabled (fail closed on profile) */
    mali_gpu_id_decode(0xA8670000u, &info);
    assert(info.family == MALI_FAMILY_VALHALL_CSF);
    assert(info.supported == false);
    assert(mali_profile_resolve(&info, &prof) == false);

    /* Dead bus / unknown IDs must fail closed */
    mali_gpu_id_decode(0x00000000u, &info);
    assert(info.family == MALI_FAMILY_UNKNOWN && !info.supported);
    mali_gpu_id_decode(0xFFFFFFFFu, &info);
    assert(info.family == MALI_FAMILY_UNKNOWN && !info.supported);
    mali_gpu_id_decode(0xDEADBEEFu, &info);
    assert(info.family == MALI_FAMILY_UNKNOWN && !info.supported);

    /* MMU_FEATURES decode: VA=48, PA=40 */
    uint32_t va = 0, pa = 0;
    mali_mmu_features_decode(0x00002830u, &va, &pa);
    assert(va == 48u && pa == 40u);

    /* Generated register stride sanity */
    assert(MALI_REG_GPU_ID == 0x0000u);
    assert(MALI_REG_JS_SLOT(1, MALI_REG_JS0_HEAD_LO) == 0x1880u);
    assert(MALI_REG_JS_SLOT(2, MALI_REG_JS0_COMMAND_NEXT) == 0x1960u);
    assert(MALI_REG_AS_SLOT(3, MALI_REG_AS0_TRANSTAB_LO) == 0x24C0u);

    printf("mali_gpu_id_test: PASS\n");
    return 0;
}
