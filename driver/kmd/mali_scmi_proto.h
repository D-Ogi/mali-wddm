/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef MAGI_MALI_SCMI_PROTO_H
#define MAGI_MALI_SCMI_PROTO_H

#include <stdint.h>
#include <stdbool.h>

/*
 * Clean-room ARM SCMI v2.0 Clock Protocol (0x14) wire encoder/decoder for
 * RK3562 ATF BL31 GPU DVFS (rk-kernel.dtb: smc-id=0x82000010, shmem=0x0010F000,
 * clk_id=9, operating-points-v2: 300..900 MHz).
 *
 * Pure C11, host unit-testable, gated in KMD by Nagi ADR-0021 board envelope.
 */

#define MAGI_SCMI_RK3562_SMC_ID       0x82000010u
#define MAGI_SCMI_RK3562_SHMEM_PHYS   0x0010F000ULL
#define MAGI_SCMI_RK3562_SHMEM_SIZE   0x00001000u

#define MAGI_SCMI_PROTO_CLOCK         0x14u
#define MAGI_SCMI_MSG_CLOCK_RATE_SET  0x05u
#define MAGI_SCMI_MSG_CLOCK_RATE_GET  0x06u

#define MAGI_SCMI_CH_STATUS_FREE      0x01u
#define MAGI_SCMI_CH_STATUS_ERROR     0x02u

/* Standard ARM SCMI shared-memory mailbox layout (DEN0056). */
typedef struct magi_scmi_shmem {
    uint32_t reserved;
    uint32_t channel_status;
    uint64_t reserved2;
    uint32_t flags;
    uint32_t length;
    uint32_t msg_header;
    uint32_t payload[16];
} magi_scmi_shmem_t;

#ifdef __cplusplus
extern "C" {
#endif

uint32_t magi_scmi_pack_header(uint8_t msg_id, uint8_t msg_type, uint8_t proto_id, uint16_t token);

bool magi_scmi_build_clock_rate_get(
    magi_scmi_shmem_t *shmem,
    uint32_t           clk_id,
    uint16_t           token);

bool magi_scmi_build_clock_rate_set(
    magi_scmi_shmem_t *shmem,
    uint32_t           clk_id,
    uint64_t           target_hz,
    uint64_t           min_hz,
    uint64_t           max_hz,
    uint16_t           token);

bool magi_scmi_parse_clock_rate_reply(
    const magi_scmi_shmem_t *shmem,
    int32_t                 *out_status,
    uint64_t                *out_rate_hz);

#ifdef __cplusplus
}
#endif

#endif /* MAGI_MALI_SCMI_PROTO_H */
