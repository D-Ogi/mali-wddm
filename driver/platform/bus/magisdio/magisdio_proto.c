/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Pure-C11 SDIO CMD52/CMD53 encoder, CIS MANFID parser, SeekWave SWT6621S packet
 * framing/demux, port-mask isolation, and CP service ref-counting logic.
 */
#include "magisdio.h"

#include <string.h>

uint32_t magisdio_cmd52_arg(bool write, uint8_t fn, bool raw, uint32_t reg_addr, uint8_t data)
{
    uint32_t arg = 0u;
    if (write) {
        arg |= (1u << 31);
    }
    arg |= ((uint32_t)(fn & 0x7u)) << 28;
    if (raw) {
        arg |= (1u << 27);
    }
    arg |= (reg_addr & 0x1FFFFu) << 9;
    arg |= (uint32_t)data;
    return arg;
}

uint32_t magisdio_cmd53_arg(bool write, uint8_t fn, bool block_mode, bool incr_addr, uint32_t reg_addr, uint16_t count)
{
    uint32_t arg = 0u;
    if (write) {
        arg |= (1u << 31);
    }
    arg |= ((uint32_t)(fn & 0x7u)) << 28;
    if (block_mode) {
        arg |= (1u << 27);
    }
    if (incr_addr) {
        arg |= (1u << 26);
    }
    arg |= (reg_addr & 0x1FFFFu) << 9;
    arg |= (uint32_t)(count & 0x1FFu);
    return arg;
}

bool magisdio_parse_cis_manfid(const uint8_t * cis, uint32_t cis_len, uint16_t * out_vid, uint16_t * out_pid)
{
    uint32_t pos = 0u;
    if (!cis || !out_vid || !out_pid) {
        return false;
    }

    while (cis_len >= 2u && pos <= cis_len - 2u) {
        uint8_t code = cis[pos];
        uint8_t link;
        if (code == 0xFFu) { /* CISTPL_END */
            break;
        }
        if (code == 0x00u) { /* CISTPL_NULL */
            pos++;
            continue;
        }
        link = cis[pos + 1u];
        if ((uint32_t)link > cis_len - (pos + 2u)) {
            break;
        }
        if (code == 0x20u && link >= 4u) { /* CISTPL_MANFID */
            *out_vid = (uint16_t)((uint16_t)cis[pos + 2u] | ((uint16_t)cis[pos + 3u] << 8));
            *out_pid = (uint16_t)((uint16_t)cis[pos + 4u] | ((uint16_t)cis[pos + 5u] << 8));
            return true;
        }
        pos += 2u + (uint32_t)link;
    }
    return false;
}

bool magisdio_port_allowed(uint32_t allowed_mask, uint8_t port)
{
    if (port >= MAGI_SDIO_MAX_PORTS) {
        return false;
    }
    return ((allowed_mask & (1u << port)) != 0u);
}

uint32_t magisdio_frame_encode(
    uint8_t port,
    uint8_t flags,
    const uint8_t * payload,
    uint32_t payload_len,
    uint8_t * out_buf,
    uint32_t out_cap,
    bool pad_block_512)
{
    uint32_t raw_len;
    uint32_t aligned_len;

    if (!payload || !out_buf || port >= MAGI_SDIO_MAX_PORTS ||
        payload_len == 0u || payload_len > MAGI_SDIO_MAX_PACKET_BYTES) {
        return 0u;
    }

    raw_len = MAGI_SDIO_PKT_HDR_BYTES + payload_len;
    if (pad_block_512) {
        aligned_len = (raw_len + (MAGI_SDIO_BLOCK_BYTES - 1u)) & ~(MAGI_SDIO_BLOCK_BYTES - 1u);
    } else {
        aligned_len = (raw_len + 3u) & ~3u;
    }
    if (aligned_len > out_cap || aligned_len > MAGI_SDIO_MAX_FRAME_BYTES) {
        return 0u;
    }

    out_buf[0] = (uint8_t)(payload_len & 0xFFu);
    out_buf[1] = (uint8_t)((payload_len >> 8) & 0xFFu);
    out_buf[2] = port;
    out_buf[3] = flags;
    memcpy(out_buf + MAGI_SDIO_PKT_HDR_BYTES, payload, payload_len);
    if (aligned_len > raw_len) {
        memset(out_buf + raw_len, 0, aligned_len - raw_len);
    }
    return aligned_len;
}

bool magisdio_frame_decode(
    const uint8_t * frame,
    uint32_t frame_len,
    uint8_t * out_port,
    uint8_t * out_flags,
    const uint8_t ** out_payload,
    uint32_t * out_payload_len)
{
    uint16_t payload_len;
    uint8_t  port;
    uint8_t  flags;

    if (!frame || !out_port || !out_flags || !out_payload || !out_payload_len ||
        frame_len < MAGI_SDIO_PKT_HDR_BYTES) {
        return false;
    }

    payload_len = (uint16_t)((uint16_t)frame[0] | ((uint16_t)frame[1] << 8));
    port        = frame[2];
    flags       = frame[3];

    if (port >= MAGI_SDIO_MAX_PORTS ||
        payload_len == 0u ||
        (uint32_t)payload_len > MAGI_SDIO_MAX_PACKET_BYTES ||
        (uint32_t)payload_len > (frame_len - MAGI_SDIO_PKT_HDR_BYTES)) {
        return false;
    }

    *out_port        = port;
    *out_flags       = flags;
    *out_payload     = frame + MAGI_SDIO_PKT_HDR_BYTES;
    *out_payload_len = (uint32_t)payload_len;
    return true;
}

bool magisdio_svc_update(
    magisdio_svc_state_t * state,
    MAGI_SDIO_SERVICE service,
    bool enable,
    bool * out_hw_toggle,
    bool * out_hw_enabled)
{
    uint32_t idx;
    if (!state || !out_hw_toggle || !out_hw_enabled) {
        return false;
    }
    if (service != MagiSdioServiceWifi && service != MagiSdioServiceBt) {
        return false;
    }
    idx = (uint32_t)service;
    *out_hw_toggle  = false;
    *out_hw_enabled = (state->refcount[idx] > 0u);

    if (enable) {
        if (state->refcount[idx] == UINT32_MAX) {
            return false;
        }
        if (state->refcount[idx] == 0u) {
            *out_hw_toggle  = true;
            *out_hw_enabled = true;
        }
        state->refcount[idx]++;
        return true;
    }

    if (state->refcount[idx] == 0u) {
        return false;
    }
    state->refcount[idx]--;
    if (state->refcount[idx] == 0u) {
        *out_hw_toggle  = true;
        *out_hw_enabled = false;
    }
    return true;
}

uint8_t magisdio_svc_mask(const magisdio_svc_state_t * state)
{
    uint8_t mask = 0u;
    if (!state) {
        return 0u;
    }
    if (state->refcount[MagiSdioServiceWifi] > 0u) {
        mask |= SKW_CP_SVC_BIT_WIFI;
    }
    if (state->refcount[MagiSdioServiceBt] > 0u) {
        mask |= SKW_CP_SVC_BIT_BT;
    }
    return mask;
}
