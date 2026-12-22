/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "mali_scmi_proto.h"

#include <string.h>

uint32_t magi_scmi_pack_header(uint8_t msg_id, uint8_t msg_type, uint8_t proto_id, uint16_t token)
{
    return ((uint32_t)msg_id & 0xFFu) |
           (((uint32_t)msg_type & 0x03u) << 8) |
           (((uint32_t)proto_id & 0xFFu) << 10) |
           (((uint32_t)token & 0x3FFu) << 18);
}

bool magi_scmi_build_clock_rate_get(
    magi_scmi_shmem_t *shmem,
    uint32_t           clk_id,
    uint16_t           token)
{
    if (!shmem) {
        return false;
    }

    memset(shmem, 0, sizeof(*shmem));
    shmem->channel_status = 0u; /* Clear FREE bit before ringing doorbell */
    shmem->flags          = 0u; /* Polling mode */
    shmem->length         = 8u; /* header (4) + clk_id (4) */
    shmem->msg_header     = magi_scmi_pack_header(MAGI_SCMI_MSG_CLOCK_RATE_GET, 0u, MAGI_SCMI_PROTO_CLOCK, token);
    shmem->payload[0]     = clk_id;
    return true;
}

bool magi_scmi_build_clock_rate_set(
    magi_scmi_shmem_t *shmem,
    uint32_t           clk_id,
    uint64_t           target_hz,
    uint64_t           min_hz,
    uint64_t           max_hz,
    uint16_t           token)
{
    if (!shmem || target_hz == 0ULL || min_hz == 0ULL || max_hz < min_hz) {
        return false;
    }
    /* Strict ADR-0021 board operating envelope enforcement: never request out-of-bounds frequency. */
    if (target_hz < min_hz || target_hz > max_hz) {
        return false;
    }

    memset(shmem, 0, sizeof(*shmem));
    shmem->channel_status = 0u;
    shmem->flags          = 0u;
    shmem->length         = 20u; /* header(4) + flags(4) + clk_id(4) + rate_lo(4) + rate_hi(4) */
    shmem->msg_header     = magi_scmi_pack_header(MAGI_SCMI_MSG_CLOCK_RATE_SET, 0u, MAGI_SCMI_PROTO_CLOCK, token);
    shmem->payload[0]     = 0u; /* Synchronous, round closest */
    shmem->payload[1]     = clk_id;
    shmem->payload[2]     = (uint32_t)(target_hz & 0xFFFFFFFFULL);
    shmem->payload[3]     = (uint32_t)(target_hz >> 32);
    return true;
}

bool magi_scmi_parse_clock_rate_reply(
    const magi_scmi_shmem_t *shmem,
    int32_t                 *out_status,
    uint64_t                *out_rate_hz)
{
    int32_t st;

    if (!shmem || !out_status || !out_rate_hz) {
        return false;
    }
    if ((shmem->channel_status & MAGI_SCMI_CH_STATUS_FREE) == 0u ||
        (shmem->channel_status & MAGI_SCMI_CH_STATUS_ERROR) != 0u) {
        return false;
    }
    if (shmem->length < 8u) {
        return false;
    }

    st = (int32_t)shmem->payload[0];
    *out_status = st;
    if (st != 0) {
        *out_rate_hz = 0ULL;
        return false;
    }
    if (shmem->length < 16u) {
        *out_rate_hz = 0ULL;
        return false;
    }

    *out_rate_hz = ((uint64_t)shmem->payload[2] << 32) | (uint64_t)shmem->payload[1];
    return true;
}
