/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Pure-C11 SDIO CMD52/CMD53 encoder, CIS MANFID parser, SeekWave SWT6621S (SV6160LITE)
 * SDIO2 packet framing/demux, port-mask isolation, and CP service ref-counting logic.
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
        if (link == 0xFFu || (uint32_t)link > cis_len - (pos + 2u)) {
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

bool magisdio_is_ucom_port(uint8_t port)
{
    return (port == MAGI_SDIO_PORT_LOOPCHECK ||
            port == MAGI_SDIO_PORT_BT_CMD ||
            port == MAGI_SDIO_PORT_BT_AUDIO ||
            port == MAGI_SDIO_PORT_BT_ISOC ||
            port == MAGI_SDIO_PORT_BT_DATA);
}

bool magisdio_rx_slot_is_eof(const uint8_t * slot, uint32_t slot_len)
{
    if (!slot || slot_len < MAGI_SDIO_PKT_HDR_BYTES) {
        return true;
    }
    return ((slot[2] & MAGI_SDIO_PKT_FLAG_EOF) != 0u);
}

uint32_t magisdio_rx_batch_bytes(uint32_t pkt_count)
{
    uint32_t clamped = pkt_count;
    uint32_t raw_bytes;
    if (clamped == 0u) {
        clamped = 1u;
    } else if (clamped > MAGI_SDIO_MAX_RX_BATCH) {
        clamped = MAGI_SDIO_MAX_RX_BATCH;
    }
    raw_bytes = (clamped * MAGI_SDIO_SDIO2_SLOT_BYTES) + MAGI_SDIO_BLOCK_BYTES;
    return (raw_bytes + (MAGI_SDIO_BLOCK_BYTES - 1u)) & ~(MAGI_SDIO_BLOCK_BYTES - 1u);
}

uint32_t magisdio_rx_batch_next_count(const uint8_t * buf, uint32_t read_bytes)
{
    uint32_t off;
    if (!buf || read_bytes < 4u) {
        return 0u;
    }
    off = read_bytes - 4u;
    return (uint32_t)buf[off] |
           ((uint32_t)buf[off + 1u] << 8) |
           ((uint32_t)buf[off + 2u] << 16) |
           ((uint32_t)buf[off + 3u] << 24);
}

bool magisdio_rx_next_count_valid(uint32_t next_count)
{
    return (next_count <= MAGI_SDIO_MAX_RX_HINT);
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
    uint32_t aligned_payload;
    uint32_t frame_bytes;
    uint32_t total_bytes;

    if (!payload || !out_buf || port >= MAGI_SDIO_MAX_PORTS ||
        (flags & MAGI_SDIO_PKT_FLAG_EOF) != 0u ||
        payload_len == 0u || payload_len > MAGI_SDIO_MAX_PACKET_BYTES) {
        return 0u;
    }

    if (port == MAGI_SDIO_PORT_WIFI_DATA0 || port == MAGI_SDIO_PORT_WIFI_DATA1) {
        /*
         * SeekWave SWT6621S Wi-Fi Data Port 7/8 SDIO2 TX contract (align_value = 256):
         *   - Total packet slot aligned up to 256B: aligned_total = align_up(4 + payload_len, 256)
         *   - 4B header len = aligned_total - 4 (e.g. 0x00FC for <= 252B)
         *   - 256B EOF tail starting at +aligned_total with port-tagged EOF header
         *     ((256 - 4) | (1 << 23) | (port << 24)) = 0x078000FC / 0x088000FC.
         */
        uint32_t aligned_total = (MAGI_SDIO_PKT_HDR_BYTES + payload_len + (MAGI_SDIO_WIFI_DATA_ALIGN - 1u)) &
                                 ~(MAGI_SDIO_WIFI_DATA_ALIGN - 1u);
        uint32_t eof_len = MAGI_SDIO_WIFI_DATA_ALIGN - MAGI_SDIO_PKT_HDR_BYTES;

        aligned_payload = aligned_total - MAGI_SDIO_PKT_HDR_BYTES;
        frame_bytes     = aligned_total + MAGI_SDIO_WIFI_DATA_ALIGN;
        if (pad_block_512) {
            total_bytes = (frame_bytes + (MAGI_SDIO_BLOCK_BYTES - 1u)) & ~(MAGI_SDIO_BLOCK_BYTES - 1u);
        } else {
            total_bytes = frame_bytes;
        }
        if (total_bytes > out_cap || total_bytes > MAGI_SDIO_MAX_FRAME_BYTES) {
            return 0u;
        }

        out_buf[0] = (uint8_t)(aligned_payload & 0xFFu);
        out_buf[1] = (uint8_t)((aligned_payload >> 8) & 0xFFu);
        out_buf[2] = flags;
        out_buf[3] = port;

        memcpy(out_buf + MAGI_SDIO_PKT_HDR_BYTES, payload, payload_len);
        if (aligned_payload > payload_len) {
            memset(out_buf + MAGI_SDIO_PKT_HDR_BYTES + payload_len, 0, aligned_payload - payload_len);
        }

        out_buf[aligned_total + 0u] = (uint8_t)(eof_len & 0xFFu);
        out_buf[aligned_total + 1u] = (uint8_t)((eof_len >> 8) & 0xFFu);
        out_buf[aligned_total + 2u] = MAGI_SDIO_PKT_FLAG_EOF;
        out_buf[aligned_total + 3u] = port;
        memset(out_buf + aligned_total + MAGI_SDIO_PKT_HDR_BYTES, 0, total_bytes - (aligned_total + MAGI_SDIO_PKT_HDR_BYTES));
        return total_bytes;
    }

    aligned_payload = (payload_len + 3u) & ~3u;
    frame_bytes     = MAGI_SDIO_PKT_HDR_BYTES + aligned_payload + MAGI_SDIO_PKT_EOF_BYTES;
    if (pad_block_512) {
        total_bytes = (frame_bytes + (MAGI_SDIO_BLOCK_BYTES - 1u)) & ~(MAGI_SDIO_BLOCK_BYTES - 1u);
    } else {
        total_bytes = frame_bytes;
    }
    if (total_bytes > out_cap || total_bytes > MAGI_SDIO_MAX_FRAME_BYTES) {
        return 0u;
    }

    /*
     * SDIO2 TX 4-byte LE header: [aligned_len_lo, aligned_len_hi, flags, port].
     * SeekWave SV6160LITE CP SDIO2 DMA advances by header.len from offset +4 to find the
     * 4-byte EOF word (0x00800000), so header.len MUST be 4-byte aligned (upper-layer
     * BT H4 and Wi-Fi skw_msg headers carry exact payload lengths).
     */
    out_buf[0] = (uint8_t)(aligned_payload & 0xFFu);
    out_buf[1] = (uint8_t)((aligned_payload >> 8) & 0xFFu);
    out_buf[2] = flags;
    out_buf[3] = port;

    memcpy(out_buf + MAGI_SDIO_PKT_HDR_BYTES, payload, payload_len);
    if (aligned_payload > payload_len) {
        memset(out_buf + MAGI_SDIO_PKT_HDR_BYTES + payload_len, 0, aligned_payload - payload_len);
    }

    /* SDIO2 4-byte EOF trailer word: 0x00800000 LE = {0x00, 0x00, 0x80, 0x00}. */
    out_buf[MAGI_SDIO_PKT_HDR_BYTES + aligned_payload + 0u] = 0x00u;
    out_buf[MAGI_SDIO_PKT_HDR_BYTES + aligned_payload + 1u] = 0x00u;
    out_buf[MAGI_SDIO_PKT_HDR_BYTES + aligned_payload + 2u] = MAGI_SDIO_PKT_FLAG_EOF;
    out_buf[MAGI_SDIO_PKT_HDR_BYTES + aligned_payload + 3u] = 0x00u;

    if (total_bytes > frame_bytes) {
        memset(out_buf + frame_bytes, 0, total_bytes - frame_bytes);
    }
    return total_bytes;
}

bool magisdio_frame_decode(
    const uint8_t * frame,
    uint32_t frame_len,
    uint8_t * out_port,
    uint8_t * out_flags,
    const uint8_t ** out_payload,
    uint32_t * out_payload_len)
{
    uint16_t raw_len;
    uint8_t  flags;
    uint8_t  port;

    if (!frame || !out_port || !out_flags || !out_payload || !out_payload_len ||
        frame_len < MAGI_SDIO_PKT_HDR_BYTES) {
        return false;
    }

    raw_len = (uint16_t)((uint16_t)frame[0] | ((uint16_t)frame[1] << 8));
    flags   = frame[2];
    port    = frame[3];

    if ((flags & MAGI_SDIO_PKT_FLAG_EOF) != 0u ||
        port >= MAGI_SDIO_MAX_PORTS ||
        raw_len == 0u ||
        (uint32_t)raw_len > MAGI_SDIO_MAX_PACKET_BYTES ||
        (uint32_t)raw_len > (frame_len - MAGI_SDIO_PKT_HDR_BYTES)) {
        return false;
    }

    if (magisdio_is_ucom_port(port)) {
        if ((uint32_t)raw_len < MAGI_SDIO_UCOM_HDR_BYTES) {
            return false;
        }
        *out_port        = port;
        *out_flags       = flags;
        *out_payload     = frame + MAGI_SDIO_PKT_HDR_BYTES + MAGI_SDIO_UCOM_HDR_BYTES;
        *out_payload_len = (uint32_t)raw_len - MAGI_SDIO_UCOM_HDR_BYTES;
        return true;
    }

    *out_port        = port;
    *out_flags       = flags;
    *out_payload     = frame + MAGI_SDIO_PKT_HDR_BYTES;
    *out_payload_len = (uint32_t)raw_len;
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

uint8_t magisdio_svc_cmd_byte(MAGI_SDIO_SERVICE service, bool enable)
{
    uint32_t cmd;
    if (service != MagiSdioServiceWifi && service != MagiSdioServiceBt) {
        return 0u;
    }
    cmd = enable ? 0u : 1u;
    return (uint8_t)(1u << (((uint32_t)service << 1) | cmd));
}

uint8_t magisdio_svc_mem_sel(MAGI_SDIO_SERVICE service)
{
    if (service == MagiSdioServiceWifi) {
        return SKW_CP_MEM_SEL_WIFI;
    }
    if (service == MagiSdioServiceBt) {
        return SKW_CP_MEM_SEL_BT;
    }
    return 0u;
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

bool magisdio_patch_iram_nv(
    uint8_t * iram_buf,
    uint32_t iram_len,
    const uint8_t * nv_buf,
    uint32_t nv_len)
{
    uint32_t scan_lim;
    uint32_t nv_start = 0u;
    uint32_t nv_end   = 0u;
    bool     found_start = false;
    bool     found_end   = false;
    uint32_t pos;
    uint32_t nv_hdr0;
    uint32_t nv_hdr1;
    uint32_t nv_off;
    uint32_t nv_sz;
    uint32_t slot_cap;

    if (!iram_buf || !nv_buf || iram_len < 12u || nv_len < 0x20u) {
        return false;
    }

    scan_lim = (iram_len < 0x200u) ? iram_len : 0x200u;
    for (pos = 0u; pos + 4u <= scan_lim; pos += 4u) {
        uint32_t tag = (uint32_t)iram_buf[pos] |
                       ((uint32_t)iram_buf[pos + 1u] << 8) |
                       ((uint32_t)iram_buf[pos + 2u] << 16) |
                       ((uint32_t)iram_buf[pos + 3u] << 24);
        /* On-disk bytes "TSVN" / "DEVN" decode as LE 32-bit 0x4E565354 / 0x4E564544. */
        if (tag == 0x4E565354u && !found_start) {
            nv_start    = pos;
            found_start = true;
        } else if (tag == 0x4E564544u && found_start) {
            nv_end    = pos;
            found_end = true;
            break;
        }
    }

    if (!found_start || !found_end || nv_end <= nv_start + 4u) {
        return false;
    }

    nv_hdr0 = (uint32_t)nv_buf[0] | ((uint32_t)nv_buf[1] << 8) |
              ((uint32_t)nv_buf[2] << 16) | ((uint32_t)nv_buf[3] << 24);
    nv_hdr1 = (uint32_t)nv_buf[4] | ((uint32_t)nv_buf[5] << 8) |
              ((uint32_t)nv_buf[6] << 16) | ((uint32_t)nv_buf[7] << 24);
    nv_off  = (uint32_t)nv_buf[8] | ((uint32_t)nv_buf[9] << 8) |
              ((uint32_t)nv_buf[10] << 16) | ((uint32_t)nv_buf[11] << 24);
    nv_sz   = (uint32_t)nv_buf[12] | ((uint32_t)nv_buf[13] << 8) |
              ((uint32_t)nv_buf[14] << 16) | ((uint32_t)nv_buf[15] << 24);
    slot_cap = nv_end - (nv_start + 4u);

    if (nv_hdr0 != 0u || nv_hdr1 != 0u ||
        nv_off < 0x20u || nv_off > nv_len ||
        nv_sz == 0u || nv_sz > slot_cap || nv_sz > (nv_len - nv_off)) {
        return false;
    }

    memset(iram_buf + nv_start + 4u, 0, slot_cap);
    memcpy(iram_buf + nv_start + 4u, nv_buf + nv_off, nv_sz);
    return true;
}

bool magisdio_validate_chip_id(const uint8_t * chip_id, uint32_t len)
{
    uint32_t i;
    uint32_t ascii_len = 0u;

    if (!chip_id || len < 4u) {
        return false;
    }
    if (chip_id[0] != (uint8_t)'S' ||
        (chip_id[1] != (uint8_t)'V' && chip_id[1] != (uint8_t)'W')) {
        return false;
    }
    for (i = 0u; i < len; i++) {
        uint8_t c = chip_id[i];
        if (c == 0x00u || c == (uint8_t)' ') {
            break;
        }
        if (!((c >= (uint8_t)'0' && c <= (uint8_t)'9') ||
              (c >= (uint8_t)'A' && c <= (uint8_t)'Z') ||
              (c >= (uint8_t)'a' && c <= (uint8_t)'z') ||
              c == (uint8_t)'_' || c == (uint8_t)'-')) {
            return false;
        }
        ascii_len++;
    }
    return (ascii_len >= 4u);
}

bool magisdio_sram_range_valid(uint32_t addr, uint32_t len)
{
    if (len == 0u || (addr & 3u) != 0u || (len & 3u) != 0u) {
        return false;
    }
    if (addr > (0xFFFFFFFFu - len)) {
        return false;
    }
    return true;
}

uint32_t magisdio_sram_next_chunk(uint32_t total_len, uint32_t offset)
{
    uint32_t rem;

    if (offset >= total_len) {
        return 0u;
    }
    rem = total_len - offset;
    return (rem > MAGI_SDIO_BLOCK_BYTES) ? MAGI_SDIO_BLOCK_BYTES : rem;
}

bool magisdio_sram_readback_bounds(
    uint32_t raw_len,
    uint32_t window_bytes,
    uint32_t * out_head_len,
    bool * out_check_tail,
    uint32_t * out_tail_off,
    uint32_t * out_tail_len)
{
    if (!out_head_len || !out_check_tail || !out_tail_off || !out_tail_len) {
        return false;
    }
    *out_head_len   = 0u;
    *out_check_tail = false;
    *out_tail_off   = 0u;
    *out_tail_len   = 0u;

    if (raw_len == 0u || (raw_len & 3u) != 0u || window_bytes == 0u || (window_bytes & 3u) != 0u) {
        return false;
    }

    *out_head_len = (raw_len < window_bytes) ? raw_len : window_bytes;
    if (raw_len > window_bytes) {
        *out_check_tail = true;
        *out_tail_len   = window_bytes;
        *out_tail_off   = raw_len - window_bytes;
    }
    return true;
}
