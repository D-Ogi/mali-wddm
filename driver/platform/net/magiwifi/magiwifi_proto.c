/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room SeekWave SWT6621S SDIO Wi-Fi 6 protocol implementation,
 * WDI TLV reader/writer, 802.11 Beacon/ProbeResp parser, and data framing.
 */
#include "magiwifi_proto.h"

#include <string.h>

/* ==================== Little-Endian Unaligned Helpers ==================== */

uint16_t magiwifi_rd16_le(const uint8_t * p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

uint32_t magiwifi_rd32_le(const uint8_t * p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

uint64_t magiwifi_rd64_le(const uint8_t * p)
{
    return ((uint64_t)magiwifi_rd32_le(p)) |
           (((uint64_t)magiwifi_rd32_le(p + 4u)) << 32);
}

void magiwifi_wr16_le(uint8_t * p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

void magiwifi_wr32_le(uint8_t * p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

void magiwifi_wr64_le(uint8_t * p, uint64_t v)
{
    magiwifi_wr32_le(p, (uint32_t)(v & 0xFFFFFFFFu));
    magiwifi_wr32_le(p + 4u, (uint32_t)((v >> 32) & 0xFFFFFFFFu));
}

/* ==================== WDI TLV Reader & Writer ==================== */

void magiwifi_tlv_reader_init(magiwifi_tlv_reader_t * r, const uint8_t * buf, size_t len)
{
    if (!r) {
        return;
    }
    r->base      = buf;
    r->total_len = (buf != NULL) ? len : 0u;
    r->offset    = 0u;
}

bool magiwifi_tlv_next(magiwifi_tlv_reader_t * r, magiwifi_tlv_view_t * out_tlv)
{
    size_t   rem;
    uint16_t type;
    uint16_t tlv_len;

    if (!r || !out_tlv || !r->base || r->offset > r->total_len) {
        return false;
    }
    rem = r->total_len - r->offset;
    if (rem < MAGI_WDI_TLV_HDR_BYTES) {
        return false;
    }

    type    = magiwifi_rd16_le(r->base + r->offset);
    tlv_len = magiwifi_rd16_le(r->base + r->offset + 2u);
    if ((size_t)tlv_len > rem - MAGI_WDI_TLV_HDR_BYTES) {
        return false;
    }

    out_tlv->type   = type;
    out_tlv->length = tlv_len;
    out_tlv->value  = r->base + r->offset + MAGI_WDI_TLV_HDR_BYTES;
    r->offset      += MAGI_WDI_TLV_HDR_BYTES + (size_t)tlv_len;
    return true;
}

bool magiwifi_tlv_find(const uint8_t * buf, size_t len, uint16_t target_type, magiwifi_tlv_view_t * out_tlv)
{
    magiwifi_tlv_reader_t r;
    magiwifi_tlv_view_t   cur;

    if (!out_tlv) {
        return false;
    }
    magiwifi_tlv_reader_init(&r, buf, len);
    while (magiwifi_tlv_next(&r, &cur)) {
        if (cur.type == target_type) {
            *out_tlv = cur;
            return true;
        }
    }
    return false;
}

void magiwifi_tlv_writer_init(magiwifi_tlv_writer_t * w, uint8_t * buf, size_t cap)
{
    if (!w) {
        return;
    }
    w->buf        = buf;
    w->cap        = (buf != NULL) ? cap : 0u;
    w->len        = 0u;
    w->overflowed = false;
}

bool magiwifi_tlv_put_raw(magiwifi_tlv_writer_t * w, uint16_t type, const void * data, uint16_t len)
{
    size_t need;

    if (!w || w->overflowed || !w->buf) {
        return false;
    }
    if (len > 0u && !data) {
        w->overflowed = true;
        return false;
    }
    need = MAGI_WDI_TLV_HDR_BYTES + (size_t)len;
    if (need > w->cap || w->len > w->cap - need) {
        w->overflowed = true;
        return false;
    }

    magiwifi_wr16_le(w->buf + w->len, type);
    magiwifi_wr16_le(w->buf + w->len + 2u, len);
    if (len > 0u) {
        memcpy(w->buf + w->len + MAGI_WDI_TLV_HDR_BYTES, data, len);
    }
    w->len += need;
    return true;
}

bool magiwifi_tlv_put_u8(magiwifi_tlv_writer_t * w, uint16_t type, uint8_t v)
{
    return magiwifi_tlv_put_raw(w, type, &v, 1u);
}

bool magiwifi_tlv_put_u16(magiwifi_tlv_writer_t * w, uint16_t type, uint16_t v)
{
    uint8_t tmp[2];
    magiwifi_wr16_le(tmp, v);
    return magiwifi_tlv_put_raw(w, type, tmp, 2u);
}

bool magiwifi_tlv_put_u32(magiwifi_tlv_writer_t * w, uint16_t type, uint32_t v)
{
    uint8_t tmp[4];
    magiwifi_wr32_le(tmp, v);
    return magiwifi_tlv_put_raw(w, type, tmp, 4u);
}

bool magiwifi_tlv_begin_container(magiwifi_tlv_writer_t * w, uint16_t type, size_t * out_hdr_offset)
{
    if (!w || !out_hdr_offset || w->overflowed || !w->buf) {
        return false;
    }
    if (MAGI_WDI_TLV_HDR_BYTES > w->cap || w->len > w->cap - MAGI_WDI_TLV_HDR_BYTES) {
        w->overflowed = true;
        return false;
    }
    *out_hdr_offset = w->len;
    magiwifi_wr16_le(w->buf + w->len, type);
    magiwifi_wr16_le(w->buf + w->len + 2u, 0u);
    w->len += MAGI_WDI_TLV_HDR_BYTES;
    return true;
}

bool magiwifi_tlv_end_container(magiwifi_tlv_writer_t * w, size_t hdr_offset)
{
    size_t body_len;

    if (!w || w->overflowed || !w->buf) {
        return false;
    }
    if (w->len < MAGI_WDI_TLV_HDR_BYTES || hdr_offset > w->len - MAGI_WDI_TLV_HDR_BYTES) {
        w->overflowed = true;
        return false;
    }
    body_len = w->len - (hdr_offset + MAGI_WDI_TLV_HDR_BYTES);
    if (body_len > 0xFFFFu) {
        w->overflowed = true;
        return false;
    }
    magiwifi_wr16_le(w->buf + hdr_offset + 2u, (uint16_t)body_len);
    return true;
}

/* ==================== SeekWave skw_msg TX/RX Framing ==================== */

size_t skw_build_cmd(
    uint8_t *       out_buf,
    size_t          out_cap,
    uint8_t         inst_id,
    uint8_t         cmd_id,
    uint16_t        seq,
    const uint8_t * payload,
    uint16_t        payload_len)
{
    size_t total;

    if (!out_buf) {
        return 0u;
    }
    if (payload_len > 0u && !payload) {
        return 0u;
    }
    if ((size_t)payload_len > (size_t)(0xFFFFu - SKW_MSG_HDR_BYTES)) {
        return 0u;
    }
    total = SKW_MSG_HDR_BYTES + (size_t)payload_len;
    if (total > out_cap) {
        return 0u;
    }

    out_buf[0] = (uint8_t)((inst_id & 0x0Fu) | ((SKW_MSG_TYPE_CMD & 0x0Fu) << 4));
    out_buf[1] = cmd_id;
    magiwifi_wr16_le(out_buf + 2u, seq);
    magiwifi_wr16_le(out_buf + 4u, (uint16_t)total);
    magiwifi_wr16_le(out_buf + 6u, 0u);
    if (payload_len > 0u) {
        memcpy(out_buf + SKW_MSG_HDR_BYTES, payload, payload_len);
    }
    return total;
}

bool skw_parse_cmd_rx(
    const uint8_t *    rx_buf,
    size_t             rx_len,
    bool               has_cp_prefix,
    skw_msg_parsed_t * out_msg)
{
    const uint8_t * msg;
    size_t          avail;
    uint8_t         b0;
    uint16_t        total_len;

    if (!rx_buf || !out_msg) {
        return false;
    }
    if (has_cp_prefix) {
        if (rx_len < SKW_CMD_RX_CP_PREFIX_BYTES + SKW_MSG_HDR_BYTES) {
            return false;
        }
        msg   = rx_buf + SKW_CMD_RX_CP_PREFIX_BYTES;
        avail = rx_len - SKW_CMD_RX_CP_PREFIX_BYTES;
    } else {
        if (rx_len < SKW_MSG_HDR_BYTES) {
            return false;
        }
        msg   = rx_buf;
        avail = rx_len;
    }

    b0        = msg[0];
    total_len = magiwifi_rd16_le(msg + 4u);
    if (total_len < SKW_MSG_HDR_BYTES || (size_t)total_len > avail) {
        return false;
    }

    memset(out_msg, 0, sizeof(*out_msg));
    out_msg->inst_id   = (uint8_t)(b0 & 0x0Fu);
    out_msg->msg_type  = (uint8_t)((b0 >> 4) & 0x0Fu);
    out_msg->id        = msg[1];
    out_msg->seq       = magiwifi_rd16_le(msg + 2u);
    out_msg->total_len = total_len;

    if (out_msg->msg_type == SKW_MSG_TYPE_CMD_ACK) {
        if (total_len < SKW_ACK_HDR_BYTES) {
            return false;
        }
        out_msg->ack_status  = magiwifi_rd16_le(msg + 8u);
        out_msg->payload     = (total_len > SKW_ACK_HDR_BYTES) ? (msg + SKW_ACK_HDR_BYTES) : NULL;
        out_msg->payload_len = (uint16_t)(total_len - SKW_ACK_HDR_BYTES);
    } else if (out_msg->msg_type == SKW_MSG_TYPE_EVENT || out_msg->msg_type == SKW_MSG_TYPE_EVENT_LOCAL) {
        out_msg->ack_status  = 0u;
        out_msg->payload     = (total_len > SKW_MSG_HDR_BYTES) ? (msg + SKW_MSG_HDR_BYTES) : NULL;
        out_msg->payload_len = (uint16_t)(total_len - SKW_MSG_HDR_BYTES);
    } else {
        return false;
    }

    return true;
}

/* ==================== Individual Command Encoders ==================== */

size_t skw_encode_get_info(uint8_t * out_buf, size_t out_cap, uint8_t inst_id, uint16_t seq, uint64_t timestamp_ms)
{
    uint8_t payload[SKW_GET_INFO_PAYLOAD_BYTES];
    magiwifi_wr64_le(payload, timestamp_ms);
    return skw_build_cmd(out_buf, out_cap, inst_id, SKW_CMD_GET_INFO, seq, payload, sizeof(payload));
}

size_t skw_encode_syn_version(uint8_t * out_buf, size_t out_cap, uint8_t inst_id, uint16_t seq)
{
    return skw_build_cmd(out_buf, out_cap, inst_id, SKW_CMD_SYN_VERSION, seq, NULL, 0u);
}

size_t skw_encode_open_dev(
    uint8_t *     out_buf,
    size_t        out_cap,
    uint8_t       inst_id,
    uint16_t      seq,
    uint16_t      mode,
    uint16_t      flags,
    const uint8_t mac[6])
{
    uint8_t payload[SKW_OPEN_DEV_PAYLOAD_BYTES];

    if (!mac) {
        return 0u;
    }
    magiwifi_wr16_le(payload + 0u, mode);
    magiwifi_wr16_le(payload + 2u, flags);
    memcpy(payload + 4u, mac, 6u);
    return skw_build_cmd(out_buf, out_cap, inst_id, SKW_CMD_OPEN_DEV, seq, payload, sizeof(payload));
}

size_t skw_encode_close_dev(uint8_t * out_buf, size_t out_cap, uint8_t inst_id, uint16_t seq)
{
    return skw_build_cmd(out_buf, out_cap, inst_id, SKW_CMD_CLOSE_DEV, seq, NULL, 0u);
}

size_t skw_encode_start_scan(
    uint8_t *                  out_buf,
    size_t                     out_cap,
    uint8_t                    inst_id,
    uint16_t                   seq,
    const skw_scan_channel_t * channels,
    uint32_t                   num_channels,
    const skw_scan_ssid_t *    ssids,
    uint32_t                   num_ssids,
    const uint8_t *            ie,
    uint32_t                   ie_len)
{
    size_t   ch_bytes;
    size_t   ssid_bytes;
    size_t   payload_len;
    size_t   total_len;
    uint8_t * p;
    uint32_t off;
    uint32_t i;

    if (!out_buf) {
        return 0u;
    }
    if ((num_channels > 0u && !channels) || (num_ssids > 0u && !ssids) || (ie_len > 0u && !ie)) {
        return 0u;
    }
    if (num_channels > 128u || num_ssids > 16u || ie_len > 512u) {
        return 0u;
    }

    ch_bytes    = (size_t)num_channels * SKW_SCAN_CH_ENTRY_BYTES;
    ssid_bytes  = (size_t)num_ssids * SKW_SCAN_SSID_ENTRY_BYTES;
    payload_len = SKW_SCAN_HDR_BYTES + ch_bytes + ssid_bytes + (size_t)ie_len;
    total_len   = SKW_MSG_HDR_BYTES + payload_len;
    if (payload_len > 0xFFFFu - SKW_MSG_HDR_BYTES || total_len > out_cap) {
        return 0u;
    }

    out_buf[0] = (uint8_t)((inst_id & 0x0Fu) | ((SKW_MSG_TYPE_CMD & 0x0Fu) << 4));
    out_buf[1] = SKW_CMD_START_SCAN;
    magiwifi_wr16_le(out_buf + 2u, seq);
    magiwifi_wr16_le(out_buf + 4u, (uint16_t)total_len);
    magiwifi_wr16_le(out_buf + 6u, 0u);

    p = out_buf + SKW_MSG_HDR_BYTES;
    memset(p, 0, payload_len);

    off = SKW_SCAN_HDR_BYTES;
    magiwifi_wr32_le(p + 0x08u, num_channels);
    magiwifi_wr32_le(p + 0x0Cu, (num_channels > 0u) ? SKW_SCAN_HDR_BYTES : 0u);
    for (i = 0u; i < num_channels; i++) {
        p[off + 0u] = channels[i].channel;
        p[off + 1u] = channels[i].band;
        p[off + 2u] = channels[i].flags;
        off += SKW_SCAN_CH_ENTRY_BYTES;
    }

    magiwifi_wr32_le(p + 0x10u, num_ssids);
    if (num_ssids > 0u) {
        magiwifi_wr32_le(p + 0x14u, off);
        for (i = 0u; i < num_ssids; i++) {
            uint8_t slen = ssids[i].ssid_len;
            if (slen > 32u) {
                slen = 32u;
            }
            if (slen > 0u) {
                memcpy(p + off, ssids[i].ssid, slen);
            }
            p[off + 32u] = slen;
            off += SKW_SCAN_SSID_ENTRY_BYTES;
        }
    }

    if (ie_len > 0u) {
        magiwifi_wr32_le(p + 0x18u, ie_len);
        magiwifi_wr32_le(p + 0x1Cu, off);
        memcpy(p + off, ie, ie_len);
    }

    return total_len;
}

size_t skw_encode_stop_scan(uint8_t * out_buf, size_t out_cap, uint8_t inst_id, uint16_t seq)
{
    return skw_build_cmd(out_buf, out_cap, inst_id, SKW_CMD_STOP_SCAN, seq, NULL, 0u);
}

size_t skw_encode_join(
    uint8_t *                 out_buf,
    size_t                    out_cap,
    uint8_t                   inst_id,
    uint16_t                  seq,
    const skw_join_params_t * params)
{
    size_t    payload_len;
    size_t    total_len;
    uint8_t * p;

    if (!out_buf || !params) {
        return 0u;
    }
    if (params->ie_len > 0u && !params->ie) {
        return 0u;
    }
    if (params->ie_len > 1024u) {
        return 0u;
    }

    payload_len = SKW_JOIN_HDR_BYTES + (size_t)params->ie_len;
    total_len   = SKW_MSG_HDR_BYTES + payload_len;
    if (total_len > out_cap) {
        return 0u;
    }

    out_buf[0] = (uint8_t)((inst_id & 0x0Fu) | ((SKW_MSG_TYPE_CMD & 0x0Fu) << 4));
    out_buf[1] = SKW_CMD_JOIN;
    magiwifi_wr16_le(out_buf + 2u, seq);
    magiwifi_wr16_le(out_buf + 4u, (uint16_t)total_len);
    magiwifi_wr16_le(out_buf + 6u, 0u);

    /*
     * Verified 25-byte CMD_JOIN (0x09) payload header layout:
     *   +0x00 u8  channel
     *   +0x01 u8  center_chn1
     *   +0x02 u8  center_chn2
     *   +0x03 u8  bw (0=20MHz, 1=40MHz, 2=80MHz, 3=80+80MHz, 4=160MHz)
     *   +0x04 u8  band (0=2.4GHz, 1=5GHz, 2=6GHz)
     *   +0x05 s32 signal_mbm
     *   +0x09 u16 beacon_interval
     *   +0x0B u8  bssid[6]
     *   +0x11 u16 flags (bit 0 = roam)
     *   +0x13 u16 ie_offset (25 if ie_len > 0, else 0)
     *   +0x15 u32 ie_len
     */
    p = out_buf + SKW_MSG_HDR_BYTES;
    memset(p, 0, SKW_JOIN_HDR_BYTES);
    p[0x00u] = params->channel;
    p[0x01u] = (params->center_chn1 != 0u) ? params->center_chn1 : params->channel;
    p[0x02u] = params->center_chn2;
    p[0x03u] = params->bw;
    p[0x04u] = params->band;
    magiwifi_wr32_le(p + 0x05u, (uint32_t)params->signal_mbm);
    magiwifi_wr16_le(p + 0x09u, params->beacon_interval);
    memcpy(p + 0x0Bu, params->bssid, 6u);
    magiwifi_wr16_le(p + 0x11u, (uint16_t)(params->flags & 0x0001u));
    if (params->ie_len > 0u) {
        magiwifi_wr16_le(p + 0x13u, SKW_JOIN_HDR_BYTES);
        magiwifi_wr32_le(p + 0x15u, params->ie_len);
        memcpy(p + SKW_JOIN_HDR_BYTES, params->ie, params->ie_len);
    }
    return total_len;
}

size_t skw_encode_auth(
    uint8_t *                 out_buf,
    size_t                    out_cap,
    uint8_t                   inst_id,
    uint16_t                  seq,
    const skw_auth_params_t * params)
{
    size_t    payload_len;
    size_t    total_len;
    uint16_t  off;
    uint8_t * p;

    if (!out_buf || !params) {
        return 0u;
    }
    if ((params->auth_data_len > 0u && !params->auth_data) ||
        (params->ie_len > 0u && !params->ie)) {
        return 0u;
    }
    if ((size_t)params->auth_data_len + (size_t)params->ie_len > 1024u) {
        return 0u;
    }

    payload_len = SKW_AUTH_HDR_BYTES + (size_t)params->auth_data_len + (size_t)params->ie_len;
    total_len   = SKW_MSG_HDR_BYTES + payload_len;
    if (total_len > out_cap) {
        return 0u;
    }

    out_buf[0] = (uint8_t)((inst_id & 0x0Fu) | ((SKW_MSG_TYPE_CMD & 0x0Fu) << 4));
    out_buf[1] = SKW_CMD_AUTH;
    magiwifi_wr16_le(out_buf + 2u, seq);
    magiwifi_wr16_le(out_buf + 4u, (uint16_t)total_len);
    magiwifi_wr16_le(out_buf + 6u, 0u);

    /*
     * Verified 14-byte CMD_AUTH (0x0A) payload header layout:
     *   +0x00 u16 auth_algo (0=Open, 1=Shared, 2=FT, 3=SAE)
     *   +0x02 u16 key_data_offset (0)
     *   +0x04 u16 key_data_len (0)
     *   +0x06 u16 auth_data_offset
     *   +0x08 u16 auth_data_len
     *   +0x0A u16 ie_offset
     *   +0x0C u16 ie_len
     */
    p = out_buf + SKW_MSG_HDR_BYTES;
    memset(p, 0, SKW_AUTH_HDR_BYTES);
    magiwifi_wr16_le(p + 0x00u, params->auth_algo);

    off = SKW_AUTH_HDR_BYTES;
    if (params->auth_data_len > 0u) {
        magiwifi_wr16_le(p + 0x06u, off);
        magiwifi_wr16_le(p + 0x08u, params->auth_data_len);
        memcpy(p + off, params->auth_data, params->auth_data_len);
        off = (uint16_t)(off + params->auth_data_len);
    }
    if (params->ie_len > 0u) {
        magiwifi_wr16_le(p + 0x0Au, off);
        magiwifi_wr16_le(p + 0x0Cu, params->ie_len);
        memcpy(p + off, params->ie, params->ie_len);
    }

    return total_len;
}

size_t skw_encode_assoc(
    uint8_t *                  out_buf,
    size_t                     out_cap,
    uint8_t                    inst_id,
    uint16_t                   seq,
    const skw_assoc_params_t * params)
{
    size_t    payload_len;
    size_t    total_len;
    uint8_t * p;

    if (!out_buf || !params) {
        return 0u;
    }
    if (params->req_ie_len > 0u && !params->req_ie) {
        return 0u;
    }
    if (params->req_ie_len > 1024u) {
        return 0u;
    }

    payload_len = SKW_ASSOC_HDR_BYTES + (size_t)params->req_ie_len;
    total_len   = SKW_MSG_HDR_BYTES + payload_len;
    if (total_len > out_cap) {
        return 0u;
    }

    out_buf[0] = (uint8_t)((inst_id & 0x0Fu) | ((SKW_MSG_TYPE_CMD & 0x0Fu) << 4));
    out_buf[1] = SKW_CMD_ASSOC;
    magiwifi_wr16_le(out_buf + 2u, seq);
    magiwifi_wr16_le(out_buf + 4u, (uint16_t)total_len);
    magiwifi_wr16_le(out_buf + 6u, 0u);

    /*
     * Verified 54-byte CMD_ASSOC (0x0B) payload header layout:
     *   +0x00..+0x25 HT/VHT cap override/mask (0 = firmware defaults)
     *   +0x26..+0x2B u8  bssid[6]
     *   +0x2C..+0x31 u8  prev_bssid[6]
     *   +0x32..+0x33 u16 req_ie_offset (54)
     *   +0x34..+0x35 u16 req_ie_len
     */
    p = out_buf + SKW_MSG_HDR_BYTES;
    memset(p, 0, SKW_ASSOC_HDR_BYTES);
    memcpy(p + 0x26u, params->bssid, 6u);
    memcpy(p + 0x2Cu, params->prev_bssid, 6u);
    magiwifi_wr16_le(p + 0x32u, (params->req_ie_len > 0u) ? SKW_ASSOC_HDR_BYTES : 0u);
    magiwifi_wr16_le(p + 0x34u, params->req_ie_len);
    if (params->req_ie_len > 0u) {
        memcpy(p + SKW_ASSOC_HDR_BYTES, params->req_ie, params->req_ie_len);
    }
    return total_len;
}

size_t skw_encode_add_key(
    uint8_t *                out_buf,
    size_t                   out_cap,
    uint8_t                  inst_id,
    uint16_t                 seq,
    const skw_key_params_t * params)
{
    uint8_t payload[SKW_KEY_PAYLOAD_BYTES];

    if (!params || params->key_len > 32u) {
        return 0u;
    }

    memset(payload, 0, sizeof(payload));
    if (params->has_mac) {
        memcpy(payload + 0x00u, params->mac, 6u);
    } else {
        memset(payload + 0x00u, 0xFF, 6u);
    }
    payload[0x06u] = params->key_type;
    payload[0x07u] = params->cipher_type;
    if (params->has_pn) {
        memcpy(payload + 0x08u, params->pn, 6u);
    } else {
        payload[0x08u] = 0x01u;
    }
    payload[0x0Eu] = params->key_id;
    payload[0x0Fu] = params->key_len;
    if (params->key_len > 0u) {
        if (params->cipher_type == SKW_CIPHER_TKIP && params->swap_tkip_mic && params->key_len == 32u) {
            memcpy(payload + 0x10u, params->key, 16u);
            memcpy(payload + 0x20u, params->key + 24u, 8u);
            memcpy(payload + 0x28u, params->key + 16u, 8u);
        } else {
            memcpy(payload + 0x10u, params->key, params->key_len);
        }
    }

    return skw_build_cmd(out_buf, out_cap, inst_id, SKW_CMD_ADD_KEY, seq, payload, sizeof(payload));
}

size_t skw_encode_del_key(
    uint8_t *                out_buf,
    size_t                   out_cap,
    uint8_t                  inst_id,
    uint16_t                 seq,
    const skw_key_params_t * params)
{
    uint8_t payload[SKW_KEY_PAYLOAD_BYTES];

    if (!params) {
        return 0u;
    }

    memset(payload, 0, sizeof(payload));
    if (params->has_mac) {
        memcpy(payload + 0x00u, params->mac, 6u);
    } else {
        memset(payload + 0x00u, 0xFF, 6u);
    }
    payload[0x06u] = params->key_type;
    payload[0x07u] = params->cipher_type;
    payload[0x0Eu] = params->key_id;
    payload[0x0Fu] = 0u;

    return skw_build_cmd(out_buf, out_cap, inst_id, SKW_CMD_DEL_KEY, seq, payload, sizeof(payload));
}

bool magiwifi_assemble_tkip_key(
    skw_key_params_t * kp,
    const uint8_t *    tkip_key,
    size_t             tkip_key_len,
    const uint8_t *    tkip_mic,
    size_t             tkip_mic_len,
    uint32_t           wdi_dir)
{
    if (!kp || !tkip_key || tkip_key_len != 16u) {
        return false;
    }
    if (tkip_mic_len > 0u && !tkip_mic) {
        return false;
    }
    if (tkip_mic_len != 8u && tkip_mic_len != 16u) {
        return false;
    }

    /*
     * WDI TKIP key layout (matching DOT11_KEY_ALGO_TKIP_MIC):
     *   - key[0..15]  : 16-byte Temporal Key (TK)
     *   - key[16..23] : 8-byte RX MIC (Authenticator -> Supplicant)
     *   - key[24..31] : 8-byte TX MIC (Supplicant -> Authenticator)
     * With kp->swap_tkip_mic = true, skw_encode_add_key places TX MIC at
     * payload + 0x20 and RX MIC at payload + 0x28 (matching STA-mode CP layout).
     */
    memcpy(kp->key, tkip_key, 16u);
    memset(kp->key + 16u, 0, 16u);

    if (tkip_mic_len == 16u) {
        memcpy(kp->key + 16u, tkip_mic, 16u);
    } else if (wdi_dir == 2u) { /* WDI_CIPHER_KEY_DIRECTION_OUTBOUND */
        memcpy(kp->key + 24u, tkip_mic, 8u);
    } else { /* WDI_CIPHER_KEY_DIRECTION_INBOUND (1) or BOTH (3) */
        memcpy(kp->key + 16u, tkip_mic, 8u);
    }

    kp->key_len = 32u;
    return true;
}

size_t skw_encode_disconnect(
    uint8_t * out_buf,
    size_t    out_cap,
    uint8_t   inst_id,
    uint16_t  seq,
    uint8_t   type,
    uint16_t  reason_code)
{
    uint8_t payload[SKW_DISCONNECT_PAYLOAD_BYTES];

    memset(payload, 0, sizeof(payload));
    payload[0x00u] = type;
    payload[0x01u] = (type == 0u) ? 1u : 0u;
    magiwifi_wr16_le(payload + 0x02u, reason_code);
    return skw_build_cmd(out_buf, out_cap, inst_id, SKW_CMD_DISCONNECT, seq, payload, sizeof(payload));
}

/* ==================== ACK & Event Decoders ==================== */

bool magiwifi_mac_is_valid_unicast(const uint8_t mac[6])
{
    uint32_t i;
    uint8_t  or_all = 0u;

    if (!mac) {
        return false;
    }
    if ((mac[0] & 0x01u) != 0u) {
        return false;
    }
    for (i = 0u; i < 6u; i++) {
        or_all |= mac[i];
    }
    return (or_all != 0u);
}

bool skw_decode_get_info_ack(const uint8_t * payload, size_t payload_len, uint8_t out_mac[6])
{
    if (!payload || !out_mac || payload_len < SKW_GET_INFO_ACK_MIN_BYTES) {
        return false;
    }
    if (!magiwifi_mac_is_valid_unicast(payload + SKW_GET_INFO_ACK_MAC_OFFSET)) {
        return false;
    }
    memcpy(out_mac, payload + SKW_GET_INFO_ACK_MAC_OFFSET, 6u);
    return true;
}

bool skw_decode_join_ack(const uint8_t * payload, size_t payload_len, skw_join_ack_t * out_ack)
{
    if (!payload || !out_ack || payload_len < SKW_JOIN_ACK_BYTES) {
        return false;
    }
    out_ack->peer_idx       = payload[0];
    out_ack->lmac_id        = payload[1];
    out_ack->bc_mc_peer_idx = payload[3];
    return true;
}

bool skw_decode_scan_report(const uint8_t * payload, size_t payload_len, skw_scan_report_t * out_rep)
{
    uint16_t flen;

    if (!payload || !out_rep || payload_len < SKW_SCAN_REPORT_HDR_BYTES) {
        return false;
    }
    flen = magiwifi_rd16_le(payload + 0x04u);
    if (flen == 0u || (size_t)flen > payload_len - SKW_SCAN_REPORT_HDR_BYTES) {
        return false;
    }

    out_rep->channel   = payload[0x00u];
    out_rep->band      = payload[0x01u];
    out_rep->rssi_dbm  = (int16_t)magiwifi_rd16_le(payload + 0x02u);
    out_rep->frame_len = flen;
    out_rep->frame     = payload + SKW_SCAN_REPORT_HDR_BYTES;
    return true;
}

bool skw_decode_disconnect_evt(const uint8_t * payload, size_t payload_len, skw_disconnect_evt_t * out_evt)
{
    if (!payload || !out_evt || payload_len < SKW_DISCONNECT_EVT_BYTES) {
        return false;
    }
    out_evt->reason_code = magiwifi_rd16_le(payload + 0x00u);
    memcpy(out_evt->bssid, payload + 0x02u, 6u);
    return true;
}

bool skw_decode_rx_mgmt(const uint8_t * payload, size_t payload_len, skw_rx_mgmt_t * out_mgmt)
{
    uint16_t flen;

    if (!payload || !out_mgmt || payload_len < SKW_RX_MGMT_HDR_BYTES) {
        return false;
    }
    flen = magiwifi_rd16_le(payload + 0x04u);
    if (flen == 0u || (size_t)flen > payload_len - SKW_RX_MGMT_HDR_BYTES) {
        return false;
    }

    out_mgmt->channel   = payload[0x00u];
    out_mgmt->band      = payload[0x01u];
    out_mgmt->rssi_dbm  = (int16_t)magiwifi_rd16_le(payload + 0x02u);
    out_mgmt->frame_len = flen;
    out_mgmt->frame     = payload + SKW_RX_MGMT_HDR_BYTES;
    return true;
}

/* ==================== TX / RX Data Descriptor Framing ==================== */

uint8_t skw_sta_tx_peer_idx(
    uint8_t         unicast_peer_idx,
    uint8_t         multicast_peer_idx,
    const uint8_t * eth_frame,
    size_t          eth_len)
{
    /*
     * Verified against SeekWave SWT6621S STA TX path (skw_join + skw_ndo_xmit):
     *   - Unicast frames use CMD_JOIN ACK peer_idx (byte 0).
     *   - Multicast/broadcast frames (eth_frame[0] & 0x01) use CMD_JOIN ACK
     *     multicast_idx (byte 3) when valid (< 32); fall back to unicast peer_idx
     *     if CP returns an unassigned/invalid index (e.g. 0xFF).
     */
    if (eth_frame && eth_len >= SKW_ETH_HDR_BYTES && ((eth_frame[0] & 0x01u) != 0u)) {
        if (multicast_peer_idx < 32u) {
            return multicast_peer_idx;
        }
    }
    return (uint8_t)(unicast_peer_idx & 0x1Fu);
}

bool skw_sta_tx_needs_fix_rate(
    const uint8_t * eth_frame,
    size_t          eth_len)
{
    /*
     * Verified against SWT6621S TX descriptor (skw_tx_desc_hdr bit 15 = fix_rate):
     * In STA mode, only ARP (EtherType 0x0806) sets fix_rate = 1; IPv4/IPv6/DHCP/EAPOL
     * keep fix_rate = 0.
     */
    if (!eth_frame || eth_len < SKW_ETH_HDR_BYTES) {
        return false;
    }
    return (eth_frame[12u] == 0x08u && eth_frame[13u] == 0x06u);
}

bool skw_tx_needs_cmd_channel(
    const uint8_t * eth_frame,
    size_t          eth_len)
{
    uint16_t etype;

    if (!eth_frame || eth_len < SKW_ETH_HDR_BYTES) {
        return false;
    }
    etype = (uint16_t)(((uint16_t)eth_frame[12u] << 8) | (uint16_t)eth_frame[13u]);
    /*
     * Verified SWT6621S STA TX control-plane routing (skw_ndo_xmit):
     * EAPOL (0x888E), WAPI (0x88B4), TDLS (0x890D), 802.3 (<0x0600), and DHCP
     * (IPv4 UDP 67/68, IPv6 UDP 546/547) are sent over Port 6 via SKW_CMD_TX_DATA_FRAME (0x0F).
     */
    if (etype == 0x888Eu || etype == 0x88B4u || etype == 0x890Du || etype < 0x0600u) {
        return true;
    }
    if (etype == 0x0800u && eth_len >= SKW_ETH_HDR_BYTES + 20u) {
        const uint8_t * ip  = eth_frame + SKW_ETH_HDR_BYTES;
        size_t          ihl = (size_t)(ip[0] & 0x0Fu) * 4u;
        if ((ip[0] >> 4) == 4u && ihl >= 20u && ip[9] == 17u &&
            (ip[6] & 0x1Fu) == 0u && ip[7] == 0u &&
            eth_len >= SKW_ETH_HDR_BYTES + ihl + 8u) {
            const uint8_t * udp = ip + ihl;
            uint16_t sport = (uint16_t)(((uint16_t)udp[0] << 8) | (uint16_t)udp[1]);
            uint16_t dport = (uint16_t)(((uint16_t)udp[2] << 8) | (uint16_t)udp[3]);
            if (sport == 67u || sport == 68u || dport == 67u || dport == 68u) {
                return true;
            }
        }
    } else if (etype == 0x86DDu && eth_len >= SKW_ETH_HDR_BYTES + 48u) {
        const uint8_t * ip6 = eth_frame + SKW_ETH_HDR_BYTES;
        if ((ip6[0] >> 4) == 6u && ip6[6] == 17u) {
            const uint8_t * udp = ip6 + 40u;
            uint16_t sport = (uint16_t)(((uint16_t)udp[0] << 8) | (uint16_t)udp[1]);
            uint16_t dport = (uint16_t)(((uint16_t)udp[2] << 8) | (uint16_t)udp[3]);
            if (sport == 546u || sport == 547u || dport == 546u || dport == 547u) {
                return true;
            }
        }
    }
    return false;
}

size_t skw_encode_tx_data_frame(
    uint8_t *                  out_buf,
    size_t                     out_cap,
    uint8_t                    inst_id,
    uint16_t                   seq,
    const skw_tx_desc_meta_t * meta,
    const uint8_t *            eth_frame,
    size_t                     eth_len)
{
    size_t wrapped_len;
    size_t total_len;

    if (!out_buf || !meta || !eth_frame || out_cap <= SKW_MSG_HDR_BYTES) {
        return 0u;
    }
    wrapped_len = skw_tx_wrap_eth_frame(
        out_buf + SKW_MSG_HDR_BYTES,
        out_cap - SKW_MSG_HDR_BYTES,
        meta,
        eth_frame,
        eth_len);
    if (wrapped_len == 0u) {
        return 0u;
    }
    total_len = SKW_MSG_HDR_BYTES + wrapped_len;
    if (total_len > 0xFFFFu) {
        return 0u;
    }
    out_buf[0] = (uint8_t)((inst_id & 0x0Fu) | ((SKW_MSG_TYPE_CMD & 0x0Fu) << 4));
    out_buf[1] = SKW_CMD_TX_DATA_FRAME;
    magiwifi_wr16_le(out_buf + 2u, seq);
    magiwifi_wr16_le(out_buf + 4u, (uint16_t)total_len);
    out_buf[6] = 0u;
    out_buf[7] = 0u;
    return total_len;
}

size_t skw_tx_wrap_eth_frame(
    uint8_t *                  out_buf,
    size_t                     out_cap,
    const skw_tx_desc_meta_t * meta,
    const uint8_t *            eth_frame,
    size_t                     eth_len)
{
    uint32_t word0;
    size_t   total;

    if (!out_buf || !meta || !eth_frame) {
        return 0u;
    }
    if (eth_len < SKW_ETH_HDR_BYTES || eth_len > SKW_ETH_MAX_FRAME_BYTES) {
        return 0u;
    }
    total = SKW_TX_DESC_BYTES + eth_len;
    if (total > out_cap) {
        return 0u;
    }

    /*
     * Verified 8-byte SeekWave TX data descriptor (skw_tx_desc_hdr + skw_tx_desc_conf):
     *   word0 (+0..+3 LE):
     *     [1:0]   padding_gap = 0
     *     [3:2]   inst_id     (0..3)
     *     [7:4]   tid         (0..7)
     *     [12:8]  peer_lut    (0..31)
     *     [13]    frame_type  = 0 (802.3 Ethernet)
     *     [14]    encry_dis   (1 to disable HW encryption for exempt frames; 0 otherwise)
     *     [15]    fix_rate    (1 for STA ARP or AP multicast/broadcast; 0 otherwise)
     *     [27:16] msdu_len    (eth_len & 0x0FFF)
     *     [29:28] lmac_id     (0..1)
     *     [31:30] reserved    = 0
     *   eth_type  (+4..+5): raw bytes eth_frame[12..13]
     *   tx_conf   (+6..+7): 0x0000 (software checksum)
     */
    word0  = ((uint32_t)(meta->inst_id & 0x03u) << 2);
    word0 |= ((uint32_t)(meta->tid & 0x0Fu) << 4);
    word0 |= ((uint32_t)(meta->peer_idx & 0x1Fu) << 8);
    if (meta->encry_dis) {
        word0 |= (1u << 14);
    }
    if (meta->fix_rate) {
        word0 |= (1u << 15);
    }
    word0 |= ((uint32_t)(eth_len & 0x0FFFu) << 16);
    word0 |= ((uint32_t)(meta->lmac_id & 0x03u) << 28);

    magiwifi_wr32_le(out_buf + 0u, word0);
    out_buf[4u] = eth_frame[12u];
    out_buf[5u] = eth_frame[13u];
    out_buf[6u] = 0u;
    out_buf[7u] = 0u;
    memcpy(out_buf + SKW_TX_DESC_BYTES, eth_frame, eth_len);
    return total;
}

skw_rx_unwrap_status_t skw_rx_unwrap_eth_frame(
    const uint8_t *  rx_buf,
    size_t           rx_len,
    const uint8_t ** out_eth,
    size_t *         out_eth_len)
{
    uint8_t  raw_off;
    size_t   msdu_offset;
    uint16_t raw_len;
    size_t   eth_len;

    if (!rx_buf || !out_eth || !out_eth_len) {
        return SKW_RX_UNWRAP_INVALID;
    }
    *out_eth     = NULL;
    *out_eth_len = 0u;

    if (rx_len < SKW_RX_DESC_MIN_BYTES) {
        return SKW_RX_UNWRAP_INVALID;
    }
    /*
     * Verified SWT6621S skw_rx_desc byte +4: bit 7 (0x80) = mpdu_sniff (skip);
     * bit 2 (0x04) = snap_match (valid Ethernet/EAPOL MSDUs may have snap_match == 0).
     */
    if ((rx_buf[4u] & SKW_RX_CREDIT_FLAG_MASK) != 0u) {
        return SKW_RX_UNWRAP_CREDIT_OR_SPECIAL;
    }

    /*
     * Verified SWT6621S SDIO RX descriptor (skw_rx_process):
     *   - rx_buf[4] & 0x80: credit/special frame (filtered above)
     *   - rx_buf[0x12]: mac_hdr_offset including 52-byte CP SRAM prefix
     *     -> msdu_offset = rx_buf[0x12] - 52 (must be >= 20)
     *   - le16(rx_buf + 2): msdu_len minus 6-byte DA
     *     -> eth_len = le16(rx_buf + 2) + 6
     */
    raw_off = rx_buf[0x12u];
    if (raw_off < (SKW_RX_SRAM_OFFSET_BYTES + SKW_RX_DESC_MIN_BYTES)) {
        return SKW_RX_UNWRAP_INVALID;
    }
    msdu_offset = (size_t)(raw_off - SKW_RX_SRAM_OFFSET_BYTES);
    raw_len     = magiwifi_rd16_le(rx_buf + 0x02u);
    eth_len     = (size_t)raw_len + 6u;

    if (eth_len < SKW_ETH_HDR_BYTES || eth_len > SKW_ETH_MAX_FRAME_BYTES) {
        return SKW_RX_UNWRAP_INVALID;
    }
    if (msdu_offset > rx_len || eth_len > rx_len - msdu_offset) {
        return SKW_RX_UNWRAP_INVALID;
    }

    *out_eth     = rx_buf + msdu_offset;
    *out_eth_len = eth_len;
    return SKW_RX_UNWRAP_OK;
}

/* ==================== 802.11 Beacon / ProbeResp & WDI Helpers ==================== */

bool magiwifi_parse_beacon_frame(const uint8_t * frame, size_t frame_len, magiwifi_beacon_info_t * out_info)
{
    uint16_t        fc;
    uint8_t         ftype;
    uint8_t         subtype;
    const uint8_t * ie_ptr;
    size_t          ie_rem;

    if (!frame || !out_info || frame_len < 36u) {
        return false;
    }

    fc      = magiwifi_rd16_le(frame);
    ftype   = (uint8_t)((fc >> 2) & 0x03u);
    subtype = (uint8_t)((fc >> 4) & 0x0Fu);
    if (ftype != 0u || (subtype != 0x08u && subtype != 0x05u)) {
        return false;
    }

    memset(out_info, 0, sizeof(*out_info));
    out_info->is_probe_resp   = (subtype == 0x05u);
    memcpy(out_info->bssid, frame + 16u, 6u);
    out_info->body            = frame + 24u;
    out_info->body_len        = frame_len - 24u;
    out_info->timestamp       = magiwifi_rd64_le(frame + 24u);
    out_info->beacon_interval = magiwifi_rd16_le(frame + 32u);
    out_info->capability      = magiwifi_rd16_le(frame + 34u);
    out_info->ies             = (frame_len > 36u) ? (frame + 36u) : NULL;
    out_info->ies_len         = frame_len - 36u;

    ie_ptr = out_info->ies;
    ie_rem = out_info->ies_len;
    while (ie_ptr != NULL && ie_rem >= 2u) {
        uint8_t id   = ie_ptr[0];
        uint8_t elen = ie_ptr[1];
        if ((size_t)elen > ie_rem - 2u) {
            break;
        }
        if (id == 0u && elen <= 32u && out_info->ssid_len == 0u) {
            if (elen > 0u) {
                memcpy(out_info->ssid, ie_ptr + 2u, elen);
            }
            out_info->ssid_len = elen;
        } else if (id == 3u && elen == 1u) {
            out_info->ds_channel     = ie_ptr[2];
            out_info->has_ds_channel = true;
        } else if (id == 48u && !out_info->rsn_ie) {
            out_info->rsn_ie     = ie_ptr;
            out_info->rsn_ie_len = (size_t)elen + 2u;
        } else if (id == 221u && elen >= 4u &&
                   ie_ptr[2] == 0x00u && ie_ptr[3] == 0x50u && ie_ptr[4] == 0xF2u && ie_ptr[5] == 0x01u &&
                   !out_info->wpa_ie) {
            out_info->wpa_ie     = ie_ptr;
            out_info->wpa_ie_len = (size_t)elen + 2u;
        }
        ie_ptr += 2u + (size_t)elen;
        ie_rem -= 2u + (size_t)elen;
    }

    return true;
}

size_t magiwifi_clamp_beacon_body_ie_boundary(
    const uint8_t * body,
    size_t          body_len,
    size_t          max_len)
{
    size_t limit;
    size_t off;

    if (!body || body_len == 0u || max_len == 0u) {
        return 0u;
    }
    if (body_len <= 12u) {
        return (body_len <= max_len) ? body_len : max_len;
    }
    if (max_len < 12u) {
        return max_len;
    }

    limit = (body_len < max_len) ? body_len : max_len;
    off   = 12u;
    while (off + 2u <= limit) {
        size_t elem_len = 2u + (size_t)body[off + 1u];
        if (elem_len > body_len - off || elem_len > limit - off) {
            break;
        }
        off += elem_len;
    }
    return off;
}

uint32_t magiwifi_derive_wdi_phy_type(
    const uint8_t * ies,
    size_t          ies_len,
    uint8_t         skw_band)
{
    bool   has_he  = false;
    bool   has_vht = false;
    bool   has_ht  = false;
    bool   has_erp = false;
    size_t pos     = 0u;

    while (ies != NULL && ies_len >= 2u && pos <= ies_len - 2u) {
        uint8_t id   = ies[pos];
        uint8_t elen = ies[pos + 1u];
        if ((size_t)elen > ies_len - (pos + 2u)) {
            break;
        }
        if (id == 255u && elen >= 1u) {
            uint8_t ext_id = ies[pos + 2u];
            if (ext_id == 35u || ext_id == 36u) {
                has_he = true;
            }
        } else if (id == 191u || id == 192u) {
            has_vht = true;
        } else if (id == 45u || id == 61u) {
            has_ht = true;
        } else if (id == 42u || id == 50u) {
            has_erp = true;
        } else if (id == 1u) {
            uint8_t i;
            for (i = 0u; i < elen; i++) {
                uint8_t rate_500k = (uint8_t)(ies[pos + 2u + i] & 0x7Fu);
                if (rate_500k > 22u && rate_500k != 127u) {
                    has_erp = true;
                    break;
                }
            }
        }
        pos += 2u + (size_t)elen;
    }

    if (has_he) {
        return 10u; /* WDI_PHY_TYPE_HE (11ax) */
    }
    if (has_vht && skw_band != SKW_BAND_2G) {
        return 8u; /* WDI_PHY_TYPE_VHT (11ac, 5 GHz+) */
    }
    if (has_ht || has_vht) {
        return 7u; /* WDI_PHY_TYPE_HT (11n) */
    }
    if (skw_band == SKW_BAND_5G || skw_band == SKW_BAND_6G) {
        return 4u; /* WDI_PHY_TYPE_OFDM (11a) */
    }
    if (has_erp) {
        return 6u; /* WDI_PHY_TYPE_ERP (11g) */
    }
    return 5u; /* WDI_PHY_TYPE_HRDSSS (11b) */
}

uint32_t magiwifi_rssi_to_link_quality(int32_t rssi_dbm)
{
    if (rssi_dbm <= -100) {
        return 0u;
    }
    if (rssi_dbm >= -50) {
        return 100u;
    }
    return (uint32_t)((rssi_dbm + 100) * 2);
}

uint32_t magiwifi_skw_band_to_wdi(uint8_t skw_band)
{
    if (skw_band == SKW_BAND_5G) {
        return 2u; /* WDI_BAND_ID_5000 */
    }
    if (skw_band == SKW_BAND_6G) {
        return 5u; /* WDI_BAND_ID_6000 */
    }
    return 1u; /* WDI_BAND_ID_2400 */
}

uint8_t magiwifi_wdi_band_to_skw(uint32_t wdi_band)
{
    if (wdi_band == 2u) {
        return SKW_BAND_5G;
    }
    if (wdi_band == 5u) {
        return SKW_BAND_6G;
    }
    return SKW_BAND_2G;
}

uint8_t magiwifi_wdi_cipher_to_skw(uint32_t wdi_cipher)
{
    switch (wdi_cipher) {
        case 0x01u: return SKW_CIPHER_WEP40;        /* WDI_CIPHER_ALGO_WEP40 */
        case 0x02u: return SKW_CIPHER_TKIP;         /* WDI_CIPHER_ALGO_TKIP */
        case 0x04u: return SKW_CIPHER_CCMP;         /* WDI_CIPHER_ALGO_CCMP */
        case 0x05u: return SKW_CIPHER_WEP104;       /* WDI_CIPHER_ALGO_WEP104 */
        case 0x06u: return SKW_CIPHER_BIP_CMAC_128; /* WDI_CIPHER_ALGO_BIP */
        case 0x08u: return SKW_CIPHER_GCMP;         /* WDI_CIPHER_ALGO_GCMP */
        case 0x09u: return SKW_CIPHER_GCMP_256;     /* WDI_CIPHER_ALGO_GCMP_256 */
        case 0x0Au: return SKW_CIPHER_CCMP_256;     /* WDI_CIPHER_ALGO_CCMP_256 */
        case 0x0Bu: return SKW_CIPHER_BIP_GMAC_128; /* WDI_CIPHER_ALGO_BIP_GMAC_128 */
        case 0x0Cu: return SKW_CIPHER_BIP_GMAC_256; /* WDI_CIPHER_ALGO_BIP_GMAC_256 */
        case 0x0Du: return SKW_CIPHER_BIP_CMAC_256; /* WDI_CIPHER_ALGO_BIP_CMAC_256 */
        default:    return SKW_CIPHER_NONE;
    }
}

bool magiwifi_build_wdi_bss_entry_tlv(
    magiwifi_tlv_writer_t *        w,
    const magiwifi_beacon_info_t * beacon,
    uint8_t                        channel,
    uint8_t                        skw_band,
    int32_t                        rssi_dbm,
    uint64_t                       host_timestamp)
{
    size_t  entry_off = 0u;
    uint8_t sig_buf[8];
    uint8_t ch_buf[8];
    uint8_t age_buf[9];
    uint16_t frame_tlv_type;

    if (!w || !beacon || !beacon->body || beacon->body_len == 0u || beacon->body_len > 0xFFFFu) {
        return false;
    }
    if (!magiwifi_tlv_begin_container(w, MAGI_WDI_TLV_BSS_ENTRY, &entry_off)) {
        return false;
    }

    /* WDI_TLV_BSSID (6 bytes). */
    if (!magiwifi_tlv_put_raw(w, MAGI_WDI_TLV_BSSID, beacon->bssid, 6u)) {
        return false;
    }

    /* WDI_TLV_BEACON_FRAME or WDI_TLV_PROBE_RESPONSE_FRAME (802.11 body starting at timestamp). */
    frame_tlv_type = beacon->is_probe_resp ? MAGI_WDI_TLV_PROBE_RESPONSE_FRAME : MAGI_WDI_TLV_BEACON_FRAME;
    if (!magiwifi_tlv_put_raw(w, frame_tlv_type, beacon->body, (uint16_t)beacon->body_len)) {
        return false;
    }

    /* WDI_TLV_BSS_ENTRY_SIGNAL_INFO (INT32 RSSI + UINT32 LinkQuality). */
    magiwifi_wr32_le(sig_buf + 0u, (uint32_t)rssi_dbm);
    magiwifi_wr32_le(sig_buf + 4u, magiwifi_rssi_to_link_quality(rssi_dbm));
    if (!magiwifi_tlv_put_raw(w, MAGI_WDI_TLV_BSS_ENTRY_SIGNAL_INFO, sig_buf, sizeof(sig_buf))) {
        return false;
    }

    /* WDI_TLV_BSS_ENTRY_CHANNEL_INFO (UINT32 ChannelNumber + UINT32 BandId). */
    magiwifi_wr32_le(ch_buf + 0u, (uint32_t)channel);
    magiwifi_wr32_le(ch_buf + 4u, magiwifi_skw_band_to_wdi(skw_band));
    if (!magiwifi_tlv_put_raw(w, MAGI_WDI_TLV_BSS_ENTRY_CHANNEL_INFO, ch_buf, sizeof(ch_buf))) {
        return false;
    }

    /* WDI_TLV_BSS_ENTRY_AGE_INFO (UINT64 HostTimeStamp + UINT8 CachedInformation=0). */
    magiwifi_wr64_le(age_buf + 0u, host_timestamp);
    age_buf[8u] = 0u;
    if (!magiwifi_tlv_put_raw(w, MAGI_WDI_TLV_BSS_ENTRY_AGE_INFO, age_buf, sizeof(age_buf))) {
        return false;
    }

    return magiwifi_tlv_end_container(w, entry_off);
}

bool magiwifi_parse_wdi_band_channel_tlv(
    const uint8_t * val,
    size_t          val_len,
    uint32_t *      out_wdi_band,
    uint8_t *       out_channels,
    size_t          max_channels,
    size_t *        out_num_channels,
    bool *          out_has_channel_list)
{
    magiwifi_tlv_reader_t br;
    magiwifi_tlv_view_t   btlv;
    uint32_t              wdi_band = 0u;
    bool                  have_band = false;
    bool                  has_ch_list = false;
    size_t                num_ch = 0u;

    if (out_wdi_band) {
        *out_wdi_band = 0u;
    }
    if (out_num_channels) {
        *out_num_channels = 0u;
    }
    if (out_has_channel_list) {
        *out_has_channel_list = false;
    }
    if (!val || val_len == 0u) {
        return false;
    }

    magiwifi_tlv_reader_init(&br, val, val_len);
    while (magiwifi_tlv_next(&br, &btlv)) {
        if (btlv.type == MAGI_WDI_TLV_BANDID && btlv.length >= 4u) {
            wdi_band  = magiwifi_rd32_le(btlv.value);
            have_band = true;
        } else if (btlv.type == MAGI_WDI_TLV_CHANNEL_INFO_LIST && btlv.length >= 4u) {
            size_t i;
            has_ch_list = true;
            for (i = 0u; i + 4u <= (size_t)btlv.length; i += 4u) {
                uint32_t ch = magiwifi_rd32_le(btlv.value + i);
                if (ch > 0u && ch <= 255u && out_channels && num_ch < max_channels) {
                    out_channels[num_ch++] = (uint8_t)ch;
                }
            }
        }
    }

    if (!have_band) {
        return false;
    }
    if (out_wdi_band) {
        *out_wdi_band = wdi_band;
    }
    if (out_num_channels) {
        *out_num_channels = num_ch;
    }
    if (out_has_channel_list) {
        *out_has_channel_list = has_ch_list;
    }
    return true;
}

size_t magiwifi_parse_wdi_band_channel_list_tlv(
    const uint8_t *                 val,
    size_t                          val_len,
    magiwifi_band_channel_entry_t * out_entries,
    size_t                          max_entries)
{
    size_t off;
    size_t count = 0u;

    if (!val || !out_entries || max_entries == 0u || val_len < 12u) {
        return 0u;
    }
    for (off = 0u; off + 12u <= val_len && count < max_entries; off += 12u) {
        uint32_t band = magiwifi_rd32_le(val + off + 0u);
        uint32_t ch   = magiwifi_rd32_le(val + off + 4u);
        if (ch > 0u && ch <= 255u) {
            out_entries[count].wdi_band = band;
            out_entries[count].channel  = (uint8_t)ch;
            count++;
        }
    }
    return count;
}

static void magiwifi_u32_list_add_unique(uint32_t * list, uint8_t * count, size_t cap, uint32_t val)
{
    uint8_t i;

    for (i = 0u; i < *count; i++) {
        if (list[i] == val) {
            return;
        }
    }
    if ((size_t)(*count) < cap) {
        list[*count] = val;
        (*count)++;
    }
}

static bool magiwifi_u32_list_contains(const uint32_t * list, size_t count, uint32_t val)
{
    size_t i;

    for (i = 0u; i < count; i++) {
        if (list[i] == val) {
            return true;
        }
    }
    return false;
}

static uint32_t magiwifi_ie_suite_to_wdi_cipher(const uint8_t suite[4], bool is_rsn)
{
    if (is_rsn) {
        if (suite[0] != 0x00u || suite[1] != 0x0Fu || suite[2] != 0xACu) {
            return 0u;
        }
    } else {
        if (suite[0] != 0x00u || suite[1] != 0x50u || suite[2] != 0xF2u) {
            return 0u;
        }
    }
    switch (suite[3]) {
        case 1u:  return 0x01u; /* WDI_CIPHER_ALGO_WEP40 */
        case 2u:  return 0x02u; /* WDI_CIPHER_ALGO_TKIP */
        case 4u:  return 0x04u; /* WDI_CIPHER_ALGO_CCMP */
        case 5u:  return 0x05u; /* WDI_CIPHER_ALGO_WEP104 */
        case 8u:  return 0x08u; /* WDI_CIPHER_ALGO_GCMP */
        case 9u:  return 0x09u; /* WDI_CIPHER_ALGO_GCMP_256 */
        case 10u: return 0x0Au; /* WDI_CIPHER_ALGO_CCMP_256 */
        default:  return 0u;
    }
}

static uint32_t magiwifi_ie_suite_to_wdi_mgmt_cipher(const uint8_t suite[4])
{
    if (suite[0] != 0x00u || suite[1] != 0x0Fu || suite[2] != 0xACu) {
        return 0u;
    }
    switch (suite[3]) {
        case 6u:  return 0x06u; /* WDI_CIPHER_ALGO_BIP (BIP-CMAC-128) */
        case 11u: return 0x0Bu; /* WDI_CIPHER_ALGO_BIP_GMAC_128 */
        case 12u: return 0x0Cu; /* WDI_CIPHER_ALGO_BIP_GMAC_256 */
        case 13u: return 0x0Du; /* WDI_CIPHER_ALGO_BIP_CMAC_256 */
        default:  return 0u;
    }
}

static uint32_t magiwifi_ie_suite_to_wdi_akm(const uint8_t suite[4], bool is_rsn)
{
    if (is_rsn) {
        if (suite[0] != 0x00u || suite[1] != 0x0Fu || suite[2] != 0xACu) {
            return 0u;
        }
        /*
         * Exclude 802.11r Fast Transition AKM suites (03=FT-802.1X, 04=FT-PSK, 09=FT-SAE)
         * because FastTransitionSupported is FALSE and we do not emit MDIE/FTIE.
         */
        switch (suite[3]) {
            case 1u:
            case 5u:  return 6u;  /* WDI_AUTH_ALGO_RSNA */
            case 2u:
            case 6u:  return 7u;  /* WDI_AUTH_ALGO_RSNA_PSK */
            case 8u:  return 9u;  /* WDI_AUTH_ALGO_WPA3_SAE */
            case 12u: return 8u;  /* WDI_AUTH_ALGO_WPA3_ENT_192 */
            case 18u: return 10u; /* WDI_AUTH_ALGO_OWE */
            default:  return 0u;
        }
    } else {
        if (suite[0] != 0x00u || suite[1] != 0x50u || suite[2] != 0xF2u) {
            return 0u;
        }
        switch (suite[3]) {
            case 1u: return 3u; /* WDI_AUTH_ALGO_WPA */
            case 2u: return 4u; /* WDI_AUTH_ALGO_WPA_PSK */
            default: return 0u;
        }
    }
}

static void magiwifi_rsn_akm_add_unique(
    uint32_t * akm_list,
    uint8_t *  suite_list,
    uint8_t *  count,
    size_t     cap,
    uint32_t   wdi_akm,
    uint8_t    suite)
{
    uint8_t i;

    for (i = 0u; i < *count; i++) {
        if (akm_list[i] == wdi_akm && suite_list[i] == suite) {
            return;
        }
    }
    if ((size_t)(*count) < cap) {
        akm_list[*count]   = wdi_akm;
        suite_list[*count] = suite;
        (*count)++;
    }
}

static bool magiwifi_parse_rsn_ie_body(const uint8_t * body, size_t body_len, magiwifi_sec_ie_info_t * out_info)
{
    magiwifi_sec_ie_info_t tmp;
    size_t                 off = 2u;
    uint16_t               cnt;
    uint16_t               i;

    if (!body || !out_info || body_len < 2u || magiwifi_rd16_le(body) != 1u) {
        return false;
    }

    tmp = *out_info;
    tmp.has_rsn               = false;
    tmp.rsn_group_cipher      = 0u;
    tmp.rsn_pairwise_count    = 0u;
    tmp.rsn_akm_count         = 0u;
    tmp.rsn_caps              = 0u;
    tmp.rsn_mfpc              = false;
    tmp.rsn_mfpr              = false;
    tmp.rsn_group_mgmt_cipher = 0u;

    /* Group Data Cipher Suite (4 bytes, optional if IE ends here). */
    if (off < body_len) {
        if (body_len - off < 4u) {
            return false;
        }
        tmp.rsn_group_cipher = magiwifi_ie_suite_to_wdi_cipher(body + off, true);
        off += 4u;
    }

    /* Pairwise Cipher Suite Count (2B) + List (cnt * 4B). */
    if (off < body_len) {
        if (body_len - off < 2u) {
            return false;
        }
        cnt = magiwifi_rd16_le(body + off);
        off += 2u;
        if ((size_t)cnt > (body_len - off) / 4u) {
            return false;
        }
        for (i = 0u; i < cnt; i++) {
            uint32_t c = magiwifi_ie_suite_to_wdi_cipher(body + off, true);
            if (c != 0u) {
                magiwifi_u32_list_add_unique(
                    tmp.rsn_pairwise_ciphers,
                    &tmp.rsn_pairwise_count,
                    MAGI_SEC_MAX_SUITES,
                    c);
            }
            off += 4u;
        }
    }

    /* AKM Suite Count (2B) + List (cnt * 4B). */
    if (off < body_len) {
        if (body_len - off < 2u) {
            return false;
        }
        cnt = magiwifi_rd16_le(body + off);
        off += 2u;
        if ((size_t)cnt > (body_len - off) / 4u) {
            return false;
        }
        for (i = 0u; i < cnt; i++) {
            uint32_t a = magiwifi_ie_suite_to_wdi_akm(body + off, true);
            if (a != 0u) {
                magiwifi_rsn_akm_add_unique(
                    tmp.rsn_akms,
                    tmp.rsn_akm_suites,
                    &tmp.rsn_akm_count,
                    MAGI_SEC_MAX_SUITES,
                    a,
                    body[off + 3u]);
            }
            off += 4u;
        }
    }

    /* RSN Capabilities (2B). */
    if (off < body_len) {
        if (body_len - off < 2u) {
            return false;
        }
        tmp.rsn_caps = magiwifi_rd16_le(body + off);
        tmp.rsn_mfpr = ((tmp.rsn_caps & 0x0040u) != 0u);
        tmp.rsn_mfpc = ((tmp.rsn_caps & 0x0080u) != 0u);
        off += 2u;
    }

    /* PMKID Count (2B) + List (cnt * 16B). */
    if (off < body_len) {
        if (body_len - off < 2u) {
            return false;
        }
        cnt = magiwifi_rd16_le(body + off);
        off += 2u;
        if ((size_t)cnt > (body_len - off) / 16u) {
            return false;
        }
        off += (size_t)cnt * 16u;
    }

    /* Group Management Cipher Suite (4B). */
    if (off < body_len) {
        if (body_len - off < 4u) {
            return false;
        }
        tmp.rsn_group_mgmt_cipher = magiwifi_ie_suite_to_wdi_mgmt_cipher(body + off);
        off += 4u;
    }
    if ((tmp.rsn_mfpc || tmp.rsn_mfpr) && tmp.rsn_group_mgmt_cipher == 0u) {
        tmp.rsn_group_mgmt_cipher = 0x06u; /* WDI_CIPHER_ALGO_BIP */
    }

    tmp.has_rsn = true;
    *out_info   = tmp;
    return true;
}

static bool magiwifi_parse_wpa_ie_body(const uint8_t * body, size_t body_len, magiwifi_sec_ie_info_t * out_info)
{
    magiwifi_sec_ie_info_t tmp;
    size_t                 off = 2u;
    uint16_t               cnt;
    uint16_t               i;

    if (!body || !out_info || body_len < 2u || magiwifi_rd16_le(body) != 1u) {
        return false;
    }

    tmp = *out_info;
    tmp.has_wpa            = false;
    tmp.wpa_group_cipher   = 0u;
    tmp.wpa_pairwise_count = 0u;
    tmp.wpa_akm_count      = 0u;

    /* Multicast Cipher Suite (4B). */
    if (off < body_len) {
        if (body_len - off < 4u) {
            return false;
        }
        tmp.wpa_group_cipher = magiwifi_ie_suite_to_wdi_cipher(body + off, false);
        off += 4u;
    }

    /* Unicast Cipher Suite Count (2B) + List (cnt * 4B). */
    if (off < body_len) {
        if (body_len - off < 2u) {
            return false;
        }
        cnt = magiwifi_rd16_le(body + off);
        off += 2u;
        if ((size_t)cnt > (body_len - off) / 4u) {
            return false;
        }
        for (i = 0u; i < cnt; i++) {
            uint32_t c = magiwifi_ie_suite_to_wdi_cipher(body + off, false);
            if (c != 0u) {
                magiwifi_u32_list_add_unique(
                    tmp.wpa_pairwise_ciphers,
                    &tmp.wpa_pairwise_count,
                    MAGI_SEC_MAX_SUITES,
                    c);
            }
            off += 4u;
        }
    }

    /* AKM Suite Count (2B) + List (cnt * 4B). */
    if (off < body_len) {
        if (body_len - off < 2u) {
            return false;
        }
        cnt = magiwifi_rd16_le(body + off);
        off += 2u;
        if ((size_t)cnt > (body_len - off) / 4u) {
            return false;
        }
        for (i = 0u; i < cnt; i++) {
            uint32_t a = magiwifi_ie_suite_to_wdi_akm(body + off, false);
            if (a != 0u) {
                magiwifi_u32_list_add_unique(
                    tmp.wpa_akms,
                    &tmp.wpa_akm_count,
                    MAGI_SEC_MAX_SUITES,
                    a);
            }
            off += 4u;
        }
    }

    /* Optional WPA Capabilities (2B); reject single trailing truncated byte. */
    if (off < body_len && (body_len - off) < 2u) {
        return false;
    }

    tmp.has_wpa = true;
    *out_info   = tmp;
    return true;
}

bool magiwifi_parse_sec_ies(
    const uint8_t *          ies,
    size_t                   ies_len,
    magiwifi_sec_ie_info_t * out_info)
{
    size_t pos = 0u;

    if (!out_info) {
        return false;
    }
    memset(out_info, 0, sizeof(*out_info));
    if (!ies || ies_len < 2u) {
        return false;
    }

    while (pos <= ies_len - 2u) {
        uint8_t id   = ies[pos];
        uint8_t elen = ies[pos + 1u];
        if ((size_t)elen > ies_len - (pos + 2u)) {
            break;
        }
        if (id == 48u && !out_info->has_rsn) {
            (void)magiwifi_parse_rsn_ie_body(ies + pos + 2u, (size_t)elen, out_info);
        } else if (id == 221u && elen >= 6u && !out_info->has_wpa &&
                   ies[pos + 2u] == 0x00u && ies[pos + 3u] == 0x50u &&
                   ies[pos + 4u] == 0xF2u && ies[pos + 5u] == 0x01u) {
            (void)magiwifi_parse_wpa_ie_body(ies + pos + 6u, (size_t)(elen - 4u), out_info);
        }
        pos += 2u + (size_t)elen;
    }

    return (out_info->has_rsn || out_info->has_wpa);
}

static uint8_t magiwifi_cipher_strength_rank(uint32_t wdi_cipher)
{
    switch (wdi_cipher) {
        case 0x09u: return 6u; /* GCMP-256 */
        case 0x0Au: return 5u; /* CCMP-256 */
        case 0x08u: return 4u; /* GCMP-128 */
        case 0x04u: return 3u; /* CCMP-128 */
        case 0x02u: return 2u; /* TKIP */
        case 0x05u: return 1u; /* WEP104 */
        case 0x01u: return 1u; /* WEP40 */
        default:    return 0u;
    }
}

static uint32_t magiwifi_intersect_pairwise_cipher(
    const uint32_t * wdi_list,
    size_t           wdi_count,
    const uint32_t * ap_list,
    size_t           ap_count,
    uint32_t         fallback)
{
    size_t   i;
    uint32_t best = 0u;
    uint8_t  best_rank = 0u;
    bool     found = false;

    for (i = 0u; i < wdi_count; i++) {
        uint32_t c = wdi_list[i];
        if (magiwifi_u32_list_contains(ap_list, ap_count, c)) {
            uint8_t rank = magiwifi_cipher_strength_rank(c);
            if (!found || rank > best_rank) {
                best      = c;
                best_rank = rank;
                found     = true;
            }
        }
    }
    return found ? best : fallback;
}

static uint8_t magiwifi_select_rsn_akm_suite(
    const magiwifi_sec_ie_info_t * ap_sec,
    uint32_t                       wdi_auth_algo)
{
    uint32_t target_akm = (wdi_auth_algo == 11u) ? 6u : wdi_auth_algo;
    uint8_t  first_match = 0u;
    uint8_t  preferred   = 0u;
    uint8_t  i;

    if (!ap_sec) {
        return 0u;
    }

    /* Preferred IEEE 802.11 00:0F:AC AKM OUI subtype: SHA-256 (5/6) when MFPR=1 or WPA3-ENT. */
    if (wdi_auth_algo == 7u) {
        preferred = ap_sec->rsn_mfpr ? 6u : 2u;
    } else if (wdi_auth_algo == 6u) {
        preferred = ap_sec->rsn_mfpr ? 5u : 1u;
    } else if (wdi_auth_algo == 11u) {
        preferred = 5u;
    } else if (wdi_auth_algo == 9u) {
        preferred = 8u;
    } else if (wdi_auth_algo == 10u) {
        preferred = 18u;
    } else if (wdi_auth_algo == 8u) {
        preferred = 12u;
    }

    for (i = 0u; i < ap_sec->rsn_akm_count; i++) {
        if (ap_sec->rsn_akms[i] == target_akm) {
            uint8_t s = ap_sec->rsn_akm_suites[i];
            if (s == 3u || s == 4u || s == 9u) {
                continue;
            }
            if (wdi_auth_algo == 11u && s != 5u) {
                continue;
            }
            if (first_match == 0u) {
                first_match = s;
            }
            if (s == preferred) {
                return s;
            }
        }
    }
    return first_match;
}

void magiwifi_select_security_suites(
    const uint32_t *               auth_list,
    size_t                         auth_count,
    const uint32_t *               uc_list,
    size_t                         uc_count,
    const uint32_t *               mc_list,
    size_t                         mc_count,
    const magiwifi_sec_ie_info_t * ap_sec,
    bool                           mfp_enabled,
    magiwifi_sec_selection_t *     out_sel)
{
    size_t i;
    bool   matched_rsn = false;
    bool   matched_wpa = false;

    if (!out_sel) {
        return;
    }
    memset(out_sel, 0, sizeof(*out_sel));
    out_sel->auth_algo    = (auth_list && auth_count > 0u) ? auth_list[0] : 1u; /* WDI_AUTH_ALGO_80211_OPEN */
    out_sel->akm_suite    = 0u;
    out_sel->uc_cipher    = (uc_list && uc_count > 0u) ? uc_list[0] : 0u;
    out_sel->mc_cipher    = (mc_list && mc_count > 0u) ? mc_list[0] : 0u;
    out_sel->mgmt_cipher  = 0u;
    out_sel->use_mfp      = false;
    out_sel->mfp_required = false;
    out_sel->mfp_mismatch = false;

    if (ap_sec) {
        if (ap_sec->has_rsn && auth_list && auth_count > 0u) {
            for (i = 0u; i < auth_count; i++) {
                uint32_t a = auth_list[i];
                uint8_t  suite = magiwifi_select_rsn_akm_suite(ap_sec, a);
                if (suite != 0u) {
                    out_sel->auth_algo = a;
                    out_sel->akm_suite = suite;
                    matched_rsn = true;
                    break;
                }
            }
        }
        if (matched_rsn) {
            bool auth_requires_mfp;
            if (uc_list && uc_count > 0u && ap_sec->rsn_pairwise_count > 0u) {
                out_sel->uc_cipher = magiwifi_intersect_pairwise_cipher(
                    uc_list, uc_count,
                    ap_sec->rsn_pairwise_ciphers, ap_sec->rsn_pairwise_count,
                    out_sel->uc_cipher);
            }
            if (mc_list && mc_count > 0u && ap_sec->rsn_group_cipher != 0u &&
                magiwifi_u32_list_contains(mc_list, mc_count, ap_sec->rsn_group_cipher)) {
                out_sel->mc_cipher = ap_sec->rsn_group_cipher;
            }
            auth_requires_mfp = (out_sel->auth_algo == 8u || out_sel->auth_algo == 9u ||
                                 out_sel->auth_algo == 10u || out_sel->auth_algo == 11u);
            if (!mfp_enabled) {
                /* Per WDI ConnectionSettings.MFPEnabled: never advertise 802.11w when FALSE. */
                out_sel->use_mfp      = false;
                out_sel->mfp_required = false;
                out_sel->mgmt_cipher  = 0u;
                if (auth_requires_mfp || ap_sec->rsn_mfpr) {
                    out_sel->mfp_mismatch = true;
                }
            } else if (auth_requires_mfp) {
                out_sel->use_mfp      = true;
                out_sel->mfp_required = true;
                out_sel->mgmt_cipher  = (ap_sec->rsn_group_mgmt_cipher != 0u)
                                            ? ap_sec->rsn_group_mgmt_cipher
                                            : 0x06u; /* WDI_CIPHER_ALGO_BIP */
            } else {
                out_sel->use_mfp      = (ap_sec->rsn_mfpc || ap_sec->rsn_mfpr);
                out_sel->mfp_required = ap_sec->rsn_mfpr;
                if (out_sel->use_mfp) {
                    out_sel->mgmt_cipher = (ap_sec->rsn_group_mgmt_cipher != 0u)
                                               ? ap_sec->rsn_group_mgmt_cipher
                                               : 0x06u; /* WDI_CIPHER_ALGO_BIP */
                }
            }
            return;
        }

        if (ap_sec->has_wpa && auth_list && auth_count > 0u) {
            for (i = 0u; i < auth_count; i++) {
                if (magiwifi_u32_list_contains(ap_sec->wpa_akms, ap_sec->wpa_akm_count, auth_list[i])) {
                    out_sel->auth_algo = auth_list[i];
                    matched_wpa = true;
                    break;
                }
            }
        }
        if (matched_wpa) {
            if (uc_list && uc_count > 0u && ap_sec->wpa_pairwise_count > 0u) {
                out_sel->uc_cipher = magiwifi_intersect_pairwise_cipher(
                    uc_list, uc_count,
                    ap_sec->wpa_pairwise_ciphers, ap_sec->wpa_pairwise_count,
                    out_sel->uc_cipher);
            }
            if (mc_list && mc_count > 0u && ap_sec->wpa_group_cipher != 0u &&
                magiwifi_u32_list_contains(mc_list, mc_count, ap_sec->wpa_group_cipher)) {
                out_sel->mc_cipher = ap_sec->wpa_group_cipher;
            }
            out_sel->use_mfp      = false;
            out_sel->mfp_required = false;
            out_sel->mgmt_cipher  = 0u;
            return;
        }
    }

    /* Fallback without matching beacon IE: MFP only when enabled and required by WPA3/OWE auth. */
    if (out_sel->auth_algo == 8u || out_sel->auth_algo == 9u ||
        out_sel->auth_algo == 10u || out_sel->auth_algo == 11u) {
        if (!mfp_enabled) {
            out_sel->mfp_mismatch = true;
        } else {
            out_sel->use_mfp      = true;
            out_sel->mfp_required = true;
            out_sel->mgmt_cipher  = 0x06u;
            if (out_sel->auth_algo == 11u) {
                out_sel->akm_suite = 5u;
            }
        }
    }
}

static uint8_t magiwifi_wdi_cipher_to_ie_suite(uint32_t wdi_cipher)
{
    switch (wdi_cipher) {
        case 0x01u: return 1u;  /* WEP-40 */
        case 0x02u: return 2u;  /* TKIP */
        case 0x04u: return 4u;  /* CCMP-128 */
        case 0x05u: return 5u;  /* WEP-104 */
        case 0x08u: return 8u;  /* GCMP-128 */
        case 0x09u: return 9u;  /* GCMP-256 */
        case 0x0Au: return 10u; /* CCMP-256 */
        default:    return 0u;
    }
}

static uint8_t magiwifi_wdi_mgmt_cipher_to_ie_suite(uint32_t wdi_mgmt_cipher)
{
    switch (wdi_mgmt_cipher) {
        case 0x06u: return 6u;  /* BIP-CMAC-128 */
        case 0x0Bu: return 11u; /* BIP-GMAC-128 */
        case 0x0Cu: return 12u; /* BIP-GMAC-256 */
        case 0x0Du: return 13u; /* BIP-CMAC-256 */
        default:    return 0u;
    }
}

size_t magiwifi_build_security_ie_ex(
    uint8_t *       out_buf,
    size_t          out_cap,
    uint32_t        wdi_auth_algo,
    uint8_t         akm_suite_override,
    uint32_t        wdi_uc_cipher,
    uint32_t        wdi_mc_cipher,
    uint32_t        wdi_mgmt_cipher,
    bool            mfp_capable,
    bool            mfp_required,
    const uint8_t * pmkid,
    size_t          pmkid_len)
{
    uint8_t uc_suite;
    uint8_t mc_suite;
    uint8_t akm_suite;

    if (!out_buf) {
        return 0u;
    }

    /* RSN IE (Element ID 48): RSNA (6), RSNA_PSK (7), WPA3_ENT_192 (8), WPA3_SAE (9), OWE (10), WPA3_ENT (11). */
    if (wdi_auth_algo == 6u || wdi_auth_algo == 7u ||
        wdi_auth_algo == 8u || wdi_auth_algo == 9u ||
        wdi_auth_algo == 10u || wdi_auth_algo == 11u) {
        bool     include_pmkid = (pmkid != NULL && pmkid_len >= 16u);
        uint8_t  mgmt_suite    = magiwifi_wdi_mgmt_cipher_to_ie_suite(wdi_mgmt_cipher);
        bool     eff_mfpc      = mfp_capable || mfp_required ||
                                 (wdi_auth_algo == 8u || wdi_auth_algo == 9u ||
                                  wdi_auth_algo == 10u || wdi_auth_algo == 11u);
        bool     eff_mfpr      = mfp_required ||
                                 (wdi_auth_algo == 8u || wdi_auth_algo == 9u ||
                                  wdi_auth_algo == 10u || wdi_auth_algo == 11u);
        bool     include_mgmt  = (eff_mfpc && mgmt_suite != 0u && mgmt_suite != 6u);
        size_t   body_len      = 20u;
        size_t   total_len;
        size_t   off;
        uint16_t rsn_caps      = 0u;

        if (eff_mfpc) {
            rsn_caps |= 0x0080u; /* MFPC */
        }
        if (eff_mfpr) {
            rsn_caps |= 0x0040u; /* MFPR */
        }
        if (include_pmkid) {
            body_len += 18u; /* 2B PMKID Count + 16B PMKID */
        } else if (include_mgmt) {
            body_len += 2u;  /* 2B PMKID Count = 0 precedes Group Management Cipher Suite */
        }
        if (include_mgmt) {
            body_len += 4u;  /* 4B Group Management Cipher Suite */
        }
        total_len = 2u + body_len;

        if (total_len > out_cap) {
            return 0u;
        }

        uc_suite = magiwifi_wdi_cipher_to_ie_suite(wdi_uc_cipher);
        if (uc_suite == 0u) {
            uc_suite = 4u; /* CCMP-128 default */
        }
        mc_suite = magiwifi_wdi_cipher_to_ie_suite(wdi_mc_cipher);
        if (mc_suite == 0u) {
            mc_suite = uc_suite;
        }

        if (akm_suite_override != 0u &&
            akm_suite_override != 3u && akm_suite_override != 4u && akm_suite_override != 9u) {
            akm_suite = akm_suite_override;
        } else if (wdi_auth_algo == 11u) {
            akm_suite = 5u; /* WPA3-Enterprise: 802.1X-SHA256 */
        } else if (wdi_auth_algo == 6u) {
            akm_suite = eff_mfpr ? 5u : 1u; /* 802.1X-SHA256 / 802.1X */
        } else if (wdi_auth_algo == 7u) {
            akm_suite = eff_mfpr ? 6u : 2u; /* PSK-SHA256 / PSK */
        } else if (wdi_auth_algo == 9u) {
            akm_suite = 8u;  /* SAE */
        } else if (wdi_auth_algo == 10u) {
            akm_suite = 18u; /* OWE */
        } else {
            akm_suite = 12u; /* Suite-B 192 */
        }

        out_buf[0]  = 48u; /* Element ID: RSN */
        out_buf[1]  = (uint8_t)body_len;
        magiwifi_wr16_le(out_buf + 2u, 1u); /* Version = 1 */
        /* Group Data Cipher Suite (00:0F:AC:<mc_suite>) */
        out_buf[4]  = 0x00u;
        out_buf[5]  = 0x0Fu;
        out_buf[6]  = 0xACu;
        out_buf[7]  = mc_suite;
        /* Pairwise Cipher Suite Count = 1 + List[0] */
        magiwifi_wr16_le(out_buf + 8u, 1u);
        out_buf[10] = 0x00u;
        out_buf[11] = 0x0Fu;
        out_buf[12] = 0xACu;
        out_buf[13] = uc_suite;
        /* AKM Suite Count = 1 + List[0] */
        magiwifi_wr16_le(out_buf + 14u, 1u);
        out_buf[16] = 0x00u;
        out_buf[17] = 0x0Fu;
        out_buf[18] = 0xACu;
        out_buf[19] = akm_suite;
        /* RSN Capabilities */
        magiwifi_wr16_le(out_buf + 20u, rsn_caps);
        off = 22u;
        if (include_pmkid) {
            magiwifi_wr16_le(out_buf + off, 1u); /* PMKID Count = 1 */
            off += 2u;
            memcpy(out_buf + off, pmkid, 16u);
            off += 16u;
        } else if (include_mgmt) {
            magiwifi_wr16_le(out_buf + off, 0u); /* PMKID Count = 0 */
            off += 2u;
        }
        if (include_mgmt) {
            out_buf[off++] = 0x00u;
            out_buf[off++] = 0x0Fu;
            out_buf[off++] = 0xACu;
            out_buf[off++] = mgmt_suite;
        }
        return total_len;
    }

    /* WPA1 Vendor IE (Element ID 221, OUI 00:50:F2:01): WPA (3) or WPA_PSK (4). */
    if (wdi_auth_algo == 3u || wdi_auth_algo == 4u) {
        size_t total_len = 24u;
        if (total_len > out_cap) {
            return 0u;
        }

        uc_suite = magiwifi_wdi_cipher_to_ie_suite(wdi_uc_cipher);
        if (uc_suite == 0u) {
            uc_suite = 2u; /* TKIP default for WPA1 */
        }
        mc_suite = magiwifi_wdi_cipher_to_ie_suite(wdi_mc_cipher);
        if (mc_suite == 0u) {
            mc_suite = uc_suite;
        }
        akm_suite = (wdi_auth_algo == 3u) ? 1u : 2u;

        out_buf[0]  = 221u; /* Vendor Specific */
        out_buf[1]  = 22u;
        out_buf[2]  = 0x00u;
        out_buf[3]  = 0x50u;
        out_buf[4]  = 0xF2u;
        out_buf[5]  = 0x01u;
        magiwifi_wr16_le(out_buf + 6u, 1u); /* Version = 1 */
        /* Multicast Cipher Suite */
        out_buf[8]  = 0x00u;
        out_buf[9]  = 0x50u;
        out_buf[10] = 0xF2u;
        out_buf[11] = mc_suite;
        /* Unicast Cipher Suite Count = 1 + List[0] */
        magiwifi_wr16_le(out_buf + 12u, 1u);
        out_buf[14] = 0x00u;
        out_buf[15] = 0x50u;
        out_buf[16] = 0xF2u;
        out_buf[17] = uc_suite;
        /* AKM Suite Count = 1 + List[0] */
        magiwifi_wr16_le(out_buf + 18u, 1u);
        out_buf[20] = 0x00u;
        out_buf[21] = 0x50u;
        out_buf[22] = 0xF2u;
        out_buf[23] = akm_suite;
        return total_len;
    }

    return 0u;
}

size_t magiwifi_build_security_ie(
    uint8_t *       out_buf,
    size_t          out_cap,
    uint32_t        wdi_auth_algo,
    uint32_t        wdi_uc_cipher,
    uint32_t        wdi_mc_cipher,
    bool            mfp_capable,
    const uint8_t * pmkid,
    size_t          pmkid_len)
{
    return magiwifi_build_security_ie_ex(
        out_buf,
        out_cap,
        wdi_auth_algo,
        0u,
        wdi_uc_cipher,
        wdi_mc_cipher,
        0u,
        mfp_capable,
        false,
        pmkid,
        pmkid_len);
}

bool magiwifi_ies_have_security_ie(const uint8_t * ies, size_t ies_len, bool want_rsn)
{
    size_t pos = 0u;

    if (!ies) {
        return false;
    }
    while (ies_len >= 2u && pos <= ies_len - 2u) {
        uint8_t id   = ies[pos];
        uint8_t elen = ies[pos + 1u];
        if ((size_t)elen > ies_len - (pos + 2u)) {
            break;
        }
        if (want_rsn) {
            if (id == 48u) {
                return true;
            }
        } else {
            if (id == 221u && elen >= 4u &&
                ies[pos + 2u] == 0x00u && ies[pos + 3u] == 0x50u &&
                ies[pos + 4u] == 0xF2u && ies[pos + 5u] == 0x01u) {
                return true;
            }
        }
        pos += 2u + (size_t)elen;
    }
    return false;
}

size_t magiwifi_build_assoc_req_body(
    uint8_t *       out_buf,
    size_t          out_cap,
    uint16_t        capability,
    uint16_t        listen_interval,
    bool            is_reassoc,
    const uint8_t * prev_bssid,
    const uint8_t * ssid,
    uint8_t         ssid_len,
    const uint8_t * ies,
    size_t          ies_len)
{
    size_t fixed_len = is_reassoc ? 10u : 4u;
    size_t slen      = (ssid && ssid_len <= 32u) ? (size_t)ssid_len : 0u;
    size_t need;
    size_t off = 0u;

    if (!out_buf) {
        return 0u;
    }
    if (is_reassoc && !prev_bssid) {
        return 0u;
    }
    if (ies_len > 0u && !ies) {
        return 0u;
    }
    if (ies_len > out_cap || fixed_len + 2u + slen > out_cap - ies_len) {
        return 0u;
    }
    need = fixed_len + 2u + slen + ies_len;

    magiwifi_wr16_le(out_buf + off, capability);
    off += 2u;
    magiwifi_wr16_le(out_buf + off, listen_interval);
    off += 2u;
    if (is_reassoc) {
        memcpy(out_buf + off, prev_bssid, 6u);
        off += 6u;
    }

    /* SSID IE (ID 0). */
    out_buf[off++] = 0u;
    out_buf[off++] = (uint8_t)slen;
    if (slen > 0u) {
        memcpy(out_buf + off, ssid, slen);
        off += slen;
    }

    if (ies_len > 0u) {
        memcpy(out_buf + off, ies, ies_len);
        off += ies_len;
    }

    return need;
}
