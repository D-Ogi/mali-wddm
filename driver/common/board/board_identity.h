/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef MAGI_BOARD_IDENTITY_H
#define MAGI_BOARD_IDENTITY_H

#include <stdint.h>
#include <stdbool.h>

/*
 * Nagi ADR-0021 board-chip-adapter separation for Magi (mali-wddm).
 *
 * Board identity is resolved positively from ACPI/platform identifiers before
 * any board-specific MMIO access (PMU power-domain, SCMI DVFS, or VOP2 flips).
 * Unknown or malformed boards fail closed to MAGI_BOARD_NONE with zero board
 * capabilities admitted (GOP-only safe display fallback).
 */

typedef enum magi_board_id {
    MAGI_BOARD_NONE               = 0u,
    MAGI_BOARD_RK3562_DOOGEE_U10  = 1u,
} magi_board_id_t;

typedef enum magi_board_deny_reason {
    MAGI_BOARD_OK                 = 0u,
    MAGI_BOARD_REASON_UNKNOWN     = 1u,
    MAGI_BOARD_REASON_MALFORMED   = 2u,
    MAGI_BOARD_REASON_GPU_MISMATCH = 3u,
} magi_board_deny_reason_t;

typedef struct magi_board_envelope {
    magi_board_id_t          board_id;
    magi_board_deny_reason_t reason;
    const char              *board_name;
    bool                     pmu_allowed;
    bool                     scmi_dvfs_allowed;
    bool                     vop_flip_allowed;
    uint32_t                 min_gpu_khz;
    uint32_t                 max_gpu_khz;
    uint32_t                 pmu_pd_bit;
    uint32_t                 scmi_clk_id;
} magi_board_envelope_t;

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Positively match board identity from ACPI hardware ID (_HID), compatible ID
 * (_CID), and live Mali GPU_ID product code (bits [31:16] of GPU_ID).
 * Never touches hardware. Fails closed on unknown/malformed inputs.
 */
magi_board_envelope_t magi_board_admit(
    const char *acpi_hid,
    const char *acpi_cid,
    uint32_t    gpu_id_raw);

#ifdef __cplusplus
}
#endif

#endif /* MAGI_BOARD_IDENTITY_H */
