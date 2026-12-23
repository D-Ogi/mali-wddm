/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "board_identity.h"

#include <stddef.h>

static bool magi_str_eq_ascii(const char *a, const char *b)
{
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        char ca = *a;
        char cb = *b;
        if (ca >= 'a' && ca <= 'z') {
            ca = (char)(ca - ('a' - 'A'));
        }
        if (cb >= 'a' && cb <= 'z') {
            cb = (char)(cb - ('a' - 'A'));
        }
        if (ca != cb) {
            return false;
        }
        a++;
        b++;
    }
    return (*a == '\0') && (*b == '\0');
}

static magi_board_envelope_t make_denied(magi_board_deny_reason_t reason)
{
    magi_board_envelope_t env;
    env.board_id          = MAGI_BOARD_NONE;
    env.reason            = reason;
    env.board_name        = "unknown-fail-closed";
    env.pmu_allowed       = false;
    env.scmi_dvfs_allowed = false;
    env.vop_flip_allowed  = false;
    env.min_gpu_khz       = 0u;
    env.max_gpu_khz       = 0u;
    env.pmu_pd_bit        = 0u;
    env.scmi_clk_id       = 0u;
    return env;
}

magi_board_envelope_t magi_board_admit(
    const char *acpi_hid,
    const char *acpi_cid,
    uint32_t    gpu_id_raw)
{
    uint32_t arch_prod;

    if (!acpi_hid || acpi_hid[0] == '\0') {
        return make_denied(MAGI_BOARD_REASON_MALFORMED);
    }

    arch_prod = (gpu_id_raw >> 16) & 0xFFFFu;

    /*
     * Positive match for DOOGEE U10 / Rockchip RK3562 (Mali-G52 r1p0, 0x7402xxxx).
     * Requires both ACPI _HID (MALI0052) and ACPI 6.5 _CID (RKCP3562), and rejects if a
     * non-zero live GPU_ID disagrees with Bifrost G52 (0x7402).
     */
    if (magi_str_eq_ascii(acpi_hid, "MALI0052") &&
        magi_str_eq_ascii(acpi_cid, "RKCP3562")) {
        if (gpu_id_raw != 0u && arch_prod != 0x7402u) {
            return make_denied(MAGI_BOARD_REASON_GPU_MISMATCH);
        }

        magi_board_envelope_t env;
        env.board_id          = MAGI_BOARD_RK3562_DOOGEE_U10;
        env.reason            = MAGI_BOARD_OK;
        env.board_name        = "rk3562-doogee-u10";
        env.pmu_allowed       = true;
        env.scmi_dvfs_allowed = true;
        env.vop_flip_allowed  = true;
        env.min_gpu_khz       = 300000u;
        env.max_gpu_khz       = 900000u;
        env.pmu_pd_bit        = 0u; /* PMU 0xFF258000 offset 0x210 bit 0 (pd_gpu@8) */
        env.scmi_clk_id       = 9u; /* SCMI clk_mali ID 9 from rk-kernel.dtb */
        return env;
    }

    return make_denied(MAGI_BOARD_REASON_UNKNOWN);
}
