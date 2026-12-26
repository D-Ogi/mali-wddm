/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../../../../contract/magi_sdio_iface.h"
#include "../magiwifi_proto.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_wdi_tlv_codec(void)
{
    uint8_t               buf[128];
    magiwifi_tlv_writer_t w;
    magiwifi_tlv_reader_t r;
    magiwifi_tlv_view_t   v;
    size_t                cont_off = 0u;
    const uint8_t         mac[6] = { 0x10u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u };

    magiwifi_tlv_writer_init(&w, buf, sizeof(buf));
    assert(magiwifi_tlv_put_u32(&w, MAGI_WDI_TLV_CIPHER_KEY_ID, 0x12345678u));
    assert(magiwifi_tlv_begin_container(&w, MAGI_WDI_TLV_BSS_ENTRY, &cont_off));
    assert(magiwifi_tlv_put_raw(&w, MAGI_WDI_TLV_BSSID, mac, 6u));
    assert(magiwifi_tlv_put_u8(&w, MAGI_WDI_TLV_RADIO_STATE_PARAMETERS, 1u));
    assert(magiwifi_tlv_end_container(&w, cont_off));
    assert(!w.overflowed);
    assert(w.len == (4u + 4u) + (4u + (4u + 6u) + (4u + 1u)));

    magiwifi_tlv_reader_init(&r, buf, w.len);
    assert(magiwifi_tlv_next(&r, &v));
    assert(v.type == MAGI_WDI_TLV_CIPHER_KEY_ID && v.length == 4u);
    assert(magiwifi_rd32_le(v.value) == 0x12345678u);

    assert(magiwifi_tlv_next(&r, &v));
    assert(v.type == MAGI_WDI_TLV_BSS_ENTRY && v.length == 15u);
    {
        magiwifi_tlv_view_t inner;
        assert(magiwifi_tlv_find(v.value, v.length, MAGI_WDI_TLV_BSSID, &inner));
        assert(inner.length == 6u && memcmp(inner.value, mac, 6u) == 0);
    }
    assert(!magiwifi_tlv_next(&r, &v));

    /* Truncated / overflow TLV rejection. */
    uint8_t bad_tlv[6] = { 0x02u, 0x00u, 0xFFu, 0xFFu, 0xAAu, 0xBBu };
    magiwifi_tlv_reader_init(&r, bad_tlv, sizeof(bad_tlv));
    assert(!magiwifi_tlv_next(&r, &v));

    /* Writer overflow check. */
    uint8_t small_buf[6];
    magiwifi_tlv_writer_init(&w, small_buf, sizeof(small_buf));
    assert(!magiwifi_tlv_put_u32(&w, MAGI_WDI_TLV_STATUS, 0u));
    assert(w.overflowed);

    /* L2: magiwifi_tlv_end_container wraparound guard on huge hdr_offset. */
    magiwifi_tlv_writer_init(&w, buf, sizeof(buf));
    assert(!magiwifi_tlv_end_container(&w, (size_t)-2));
    assert(w.overflowed);
}

static void test_skw_cmd_encoders_and_ack_parser(void)
{
    uint8_t buf[512];
    size_t  n;

    /* CMD_GET_INFO (0x01) */
    n = skw_encode_get_info(buf, sizeof(buf), 0u, 7u, 0x1122334455667788ULL);
    assert(n == SKW_MSG_HDR_BYTES + 8u);
    assert(buf[0] == 0x00u && buf[1] == SKW_CMD_GET_INFO);
    assert(magiwifi_rd16_le(buf + 2u) == 7u);
    assert(magiwifi_rd16_le(buf + 4u) == n);
    assert(magiwifi_rd64_le(buf + 8u) == 0x1122334455667788ULL);

    /* CMD_SYN_VERSION (0x02) & CMD_CLOSE_DEV (0x04) & CMD_STOP_SCAN (0x06) */
    assert(skw_encode_syn_version(buf, sizeof(buf), 0u, 1u) == 8u);
    assert(buf[1] == SKW_CMD_SYN_VERSION);
    assert(skw_encode_close_dev(buf, sizeof(buf), 0u, 2u) == 8u);
    assert(buf[1] == SKW_CMD_CLOSE_DEV);
    assert(skw_encode_stop_scan(buf, sizeof(buf), 0u, 3u) == 8u);
    assert(buf[1] == SKW_CMD_STOP_SCAN);

    /* CMD_OPEN_DEV (0x03) */
    const uint8_t mac[6] = { 0x02u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u };
    n = skw_encode_open_dev(buf, sizeof(buf), 0u, 4u, SKW_DEV_MODE_STA, 0u, mac);
    assert(n == SKW_MSG_HDR_BYTES + SKW_OPEN_DEV_PAYLOAD_BYTES);
    assert(buf[1] == SKW_CMD_OPEN_DEV);
    assert(magiwifi_rd16_le(buf + 8u) == SKW_DEV_MODE_STA);
    assert(memcmp(buf + 12u, mac, 6u) == 0);

    /* CMD_START_SCAN (0x05) */
    skw_scan_channel_t chs[2] = { { 1u, SKW_BAND_2G, 0u }, { 36u, SKW_BAND_5G, SKW_SCAN_CH_FLAG_PASSIVE } };
    skw_scan_ssid_t    ssids[1];
    memset(&ssids[0], 0, sizeof(ssids[0]));
    memcpy(ssids[0].ssid, "MagiNet", 7u);
    ssids[0].ssid_len = 7u;
    n = skw_encode_start_scan(buf, sizeof(buf), 0u, 5u, chs, 2u, ssids, 1u, NULL, 0u);
    assert(n == SKW_MSG_HDR_BYTES + SKW_SCAN_HDR_BYTES + 6u + 33u);
    assert(buf[1] == SKW_CMD_START_SCAN);
    assert(magiwifi_rd32_le(buf + 8u + 0x08u) == 2u);
    assert(magiwifi_rd32_le(buf + 8u + 0x0Cu) == 32u);
    assert(buf[8u + 32u + 3u] == 36u && buf[8u + 32u + 4u] == SKW_BAND_5G && buf[8u + 32u + 5u] == 0x80u);
    assert(magiwifi_rd32_le(buf + 8u + 0x10u) == 1u);
    assert(magiwifi_rd32_le(buf + 8u + 0x14u) == 38u);
    assert(buf[8u + 38u + 32u] == 7u);

    /* L4: num_channels == 0 zeroes channels_offset */
    n = skw_encode_start_scan(buf, sizeof(buf), 0u, 6u, NULL, 0u, NULL, 0u, NULL, 0u);
    assert(n == SKW_MSG_HDR_BYTES + SKW_SCAN_HDR_BYTES);
    assert(magiwifi_rd32_le(buf + 8u + 0x08u) == 0u);
    assert(magiwifi_rd32_le(buf + 8u + 0x0Cu) == 0u);

    /* CMD_JOIN (0x09) verified 25-byte header */
    skw_join_params_t jp;
    const uint8_t     ap_bssid[6] = { 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu };
    const uint8_t     join_ie[4]  = { 0x00u, 0x02u, 'H', 'i' };
    memset(&jp, 0, sizeof(jp));
    jp.channel         = 6u;
    jp.center_chn1     = 6u;
    jp.bw              = SKW_BW_20MHZ;
    jp.band            = SKW_BAND_2G;
    jp.signal_mbm      = -5500;
    jp.beacon_interval = 100u;
    memcpy(jp.bssid, ap_bssid, 6u);
    jp.flags           = 1u;
    jp.ie              = join_ie;
    jp.ie_len          = sizeof(join_ie);
    n = skw_encode_join(buf, sizeof(buf), 0u, 9u, &jp);
    assert(n == SKW_MSG_HDR_BYTES + SKW_JOIN_HDR_BYTES + sizeof(join_ie));
    assert(buf[8u + 0x00u] == 6u);
    assert(buf[8u + 0x01u] == 6u);
    assert(buf[8u + 0x04u] == SKW_BAND_2G);
    assert((int32_t)magiwifi_rd32_le(buf + 8u + 0x05u) == -5500);
    assert(magiwifi_rd16_le(buf + 8u + 0x09u) == 100u);
    assert(memcmp(buf + 8u + 0x0Bu, ap_bssid, 6u) == 0);
    assert(magiwifi_rd16_le(buf + 8u + 0x11u) == 1u);
    assert(magiwifi_rd16_le(buf + 8u + 0x13u) == 25u);
    assert(magiwifi_rd32_le(buf + 8u + 0x15u) == 4u);
    assert(memcmp(buf + 8u + 25u, join_ie, 4u) == 0);

    /* CMD_AUTH (0x0A) verified 14-byte header (empty and with non-empty auth_data + ie) */
    skw_auth_params_t ap;
    memset(&ap, 0, sizeof(ap));
    ap.auth_algo = SKW_AUTH_ALGO_OPEN;
    n = skw_encode_auth(buf, sizeof(buf), 0u, 10u, &ap);
    assert(n == SKW_MSG_HDR_BYTES + SKW_AUTH_HDR_BYTES);
    assert(buf[1] == SKW_CMD_AUTH);
    assert(magiwifi_rd16_le(buf + 8u) == SKW_AUTH_ALGO_OPEN);
    assert(magiwifi_rd16_le(buf + 8u + 0x06u) == 0u && magiwifi_rd16_le(buf + 8u + 0x08u) == 0u);
    assert(magiwifi_rd16_le(buf + 8u + 0x0Au) == 0u && magiwifi_rd16_le(buf + 8u + 0x0Cu) == 0u);

    {
        const uint8_t auth_data[6] = { 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u };
        const uint8_t auth_ie[5]   = { 0xDDu, 0x03u, 0x00u, 0x50u, 0xF2u };
        skw_auth_params_t ap_full;
        memset(&ap_full, 0, sizeof(ap_full));
        ap_full.auth_algo     = SKW_AUTH_ALGO_SAE;
        ap_full.auth_data     = auth_data;
        ap_full.auth_data_len = sizeof(auth_data);
        ap_full.ie            = auth_ie;
        ap_full.ie_len        = sizeof(auth_ie);
        n = skw_encode_auth(buf, sizeof(buf), 0u, 10u, &ap_full);
        assert(n == SKW_MSG_HDR_BYTES + SKW_AUTH_HDR_BYTES + sizeof(auth_data) + sizeof(auth_ie));
        assert(magiwifi_rd16_le(buf + 8u + 0x00u) == SKW_AUTH_ALGO_SAE);
        assert(magiwifi_rd16_le(buf + 8u + 0x06u) == SKW_AUTH_HDR_BYTES);
        assert(magiwifi_rd16_le(buf + 8u + 0x08u) == sizeof(auth_data));
        assert(magiwifi_rd16_le(buf + 8u + 0x0Au) == SKW_AUTH_HDR_BYTES + sizeof(auth_data));
        assert(magiwifi_rd16_le(buf + 8u + 0x0Cu) == sizeof(auth_ie));
        assert(memcmp(buf + 8u + SKW_AUTH_HDR_BYTES, auth_data, sizeof(auth_data)) == 0);
        assert(memcmp(buf + 8u + SKW_AUTH_HDR_BYTES + sizeof(auth_data), auth_ie, sizeof(auth_ie)) == 0);
    }

    /* CMD_ASSOC (0x0B) verified 54-byte header */
    skw_assoc_params_t asp;
    const uint8_t      rsn[4] = { 0x30u, 0x02u, 0x01u, 0x00u };
    memset(&asp, 0, sizeof(asp));
    memcpy(asp.bssid, ap_bssid, 6u);
    asp.req_ie     = rsn;
    asp.req_ie_len = sizeof(rsn);
    n = skw_encode_assoc(buf, sizeof(buf), 0u, 11u, &asp);
    assert(n == SKW_MSG_HDR_BYTES + SKW_ASSOC_HDR_BYTES + sizeof(rsn));
    assert(buf[1] == SKW_CMD_ASSOC);
    assert(memcmp(buf + 8u + 0x26u, ap_bssid, 6u) == 0);
    assert(magiwifi_rd16_le(buf + 8u + 0x32u) == 54u);
    assert(magiwifi_rd16_le(buf + 8u + 0x34u) == 4u);
    assert(memcmp(buf + 8u + 54u, rsn, 4u) == 0);

    /* L4: req_ie_len == 0 zeroes req_ie_offset */
    asp.req_ie     = NULL;
    asp.req_ie_len = 0u;
    n = skw_encode_assoc(buf, sizeof(buf), 0u, 11u, &asp);
    assert(n == SKW_MSG_HDR_BYTES + SKW_ASSOC_HDR_BYTES);
    assert(magiwifi_rd16_le(buf + 8u + 0x32u) == 0u);
    assert(magiwifi_rd16_le(buf + 8u + 0x34u) == 0u);

    /* CMD_ADD_KEY (0x0C) & CMD_DEL_KEY (0x0D) verified 48-byte payload + cipher IDs */
    skw_key_params_t kp;
    memset(&kp, 0, sizeof(kp));
    memcpy(kp.mac, ap_bssid, 6u);
    kp.has_mac     = true;
    kp.key_type    = SKW_KEY_TYPE_PTK;
    kp.cipher_type = magiwifi_wdi_cipher_to_skw(0x04u); /* WDI_CIPHER_ALGO_CCMP -> 8 */
    assert(kp.cipher_type == SKW_CIPHER_CCMP);
    assert(magiwifi_wdi_cipher_to_skw(0x02u) == SKW_CIPHER_TKIP);
    assert(magiwifi_wdi_cipher_to_skw(0x08u) == SKW_CIPHER_GCMP);
    assert(magiwifi_wdi_cipher_to_skw(0x06u) == SKW_CIPHER_BIP_CMAC_128);
    kp.key_id  = 0u;
    kp.key_len = 16u;
    memset(kp.key, 0x5Au, 16u);
    n = skw_encode_add_key(buf, sizeof(buf), 0u, 12u, &kp);
    assert(n == SKW_MSG_HDR_BYTES + SKW_KEY_PAYLOAD_BYTES);
    assert(buf[1] == SKW_CMD_ADD_KEY);
    assert(memcmp(buf + 8u, ap_bssid, 6u) == 0);
    assert(buf[8u + 0x06u] == SKW_KEY_TYPE_PTK);
    assert(buf[8u + 0x07u] == SKW_CIPHER_CCMP);
    assert(buf[8u + 0x08u] == 0x01u);
    assert(buf[8u + 0x0Fu] == 16u);
    assert(buf[8u + 0x10u] == 0x5Au);

    n = skw_encode_del_key(buf, sizeof(buf), 0u, 13u, &kp);
    assert(n == SKW_MSG_HDR_BYTES + SKW_KEY_PAYLOAD_BYTES);
    assert(buf[1] == SKW_CMD_DEL_KEY);
    assert(buf[8u + 0x0Fu] == 0u);

    /* M9: TKIP MIC swap (swap_tkip_mic = true), GTK (has_mac = false), and has_pn = true */
    {
        skw_key_params_t tkip;
        const uint8_t    pn_bytes[6] = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u };
        const uint8_t    ff_mac[6]   = { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
        uint8_t          i;

        memset(&tkip, 0, sizeof(tkip));
        tkip.has_mac       = false; /* GTK broadcast MAC */
        tkip.key_type      = SKW_KEY_TYPE_GTK;
        tkip.cipher_type   = SKW_CIPHER_TKIP;
        tkip.key_id        = 1u;
        tkip.key_len       = 32u;
        tkip.has_pn        = true;
        tkip.swap_tkip_mic = true;
        memcpy(tkip.pn, pn_bytes, 6u);
        for (i = 0u; i < 32u; i++) {
            tkip.key[i] = (uint8_t)(0xA0u + i);
        }

        n = skw_encode_add_key(buf, sizeof(buf), 0u, 15u, &tkip);
        assert(n == SKW_MSG_HDR_BYTES + SKW_KEY_PAYLOAD_BYTES);
        assert(memcmp(buf + 8u + 0x00u, ff_mac, 6u) == 0);
        assert(buf[8u + 0x06u] == SKW_KEY_TYPE_GTK);
        assert(buf[8u + 0x07u] == SKW_CIPHER_TKIP);
        assert(memcmp(buf + 8u + 0x08u, pn_bytes, 6u) == 0);
        assert(buf[8u + 0x0Eu] == 1u);
        assert(buf[8u + 0x0Fu] == 32u);
        /* Bytes 0..15 unchanged, bytes 16..23 <-> bytes 24..31 swapped */
        assert(memcmp(buf + 8u + 0x10u, tkip.key + 0u, 16u) == 0);
        assert(memcmp(buf + 8u + 0x20u, tkip.key + 24u, 8u) == 0);
        assert(memcmp(buf + 8u + 0x28u, tkip.key + 16u, 8u) == 0);
    }

    /* H6: magiwifi_assemble_tkip_key for 16B BOTH, 8B INBOUND GTK, 8B OUTBOUND, and invalid inputs */
    {
        skw_key_params_t tkip;
        const uint8_t    tk[16]     = { 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u };
        const uint8_t    mic16[16]  = { 0x10u, 0x11u, 0x12u, 0x13u, 0x14u, 0x15u, 0x16u, 0x17u,
                                        0x20u, 0x21u, 0x22u, 0x23u, 0x24u, 0x25u, 0x26u, 0x27u };
        const uint8_t    mic8_rx[8] = { 0x30u, 0x31u, 0x32u, 0x33u, 0x34u, 0x35u, 0x36u, 0x37u };
        const uint8_t    mic8_tx[8] = { 0x40u, 0x41u, 0x42u, 0x43u, 0x44u, 0x45u, 0x46u, 0x47u };
        const uint8_t    zeros8[8]  = { 0 };

        /* 1. Bidirectional 16B MIC (RX[0..7] + TX[8..15]) -> CP gets TX at +0x20, RX at +0x28 */
        memset(&tkip, 0, sizeof(tkip));
        tkip.cipher_type   = SKW_CIPHER_TKIP;
        tkip.key_type      = SKW_KEY_TYPE_PTK;
        tkip.swap_tkip_mic = true;
        assert(magiwifi_assemble_tkip_key(&tkip, tk, sizeof(tk), mic16, sizeof(mic16), 3u));
        assert(tkip.key_len == 32u);
        n = skw_encode_add_key(buf, sizeof(buf), 0u, 16u, &tkip);
        assert(n == SKW_MSG_HDR_BYTES + SKW_KEY_PAYLOAD_BYTES);
        assert(memcmp(buf + 8u + 0x10u, tk, 16u) == 0);
        assert(memcmp(buf + 8u + 0x20u, mic16 + 8u, 8u) == 0); /* CP TX MIC */
        assert(memcmp(buf + 8u + 0x28u, mic16 + 0u, 8u) == 0); /* CP RX MIC */

        /* 2. Receive-only 8B TKIP GTK (INBOUND=1) -> CP gets 0 at +0x20 (TX), mic8_rx at +0x28 (RX) */
        memset(&tkip, 0, sizeof(tkip));
        tkip.cipher_type   = SKW_CIPHER_TKIP;
        tkip.key_type      = SKW_KEY_TYPE_GTK;
        tkip.swap_tkip_mic = true;
        assert(magiwifi_assemble_tkip_key(&tkip, tk, sizeof(tk), mic8_rx, sizeof(mic8_rx), 1u));
        assert(tkip.key_len == 32u);
        n = skw_encode_add_key(buf, sizeof(buf), 0u, 17u, &tkip);
        assert(n == SKW_MSG_HDR_BYTES + SKW_KEY_PAYLOAD_BYTES);
        assert(memcmp(buf + 8u + 0x10u, tk, 16u) == 0);
        assert(memcmp(buf + 8u + 0x20u, zeros8, 8u) == 0);
        assert(memcmp(buf + 8u + 0x28u, mic8_rx, 8u) == 0);

        /* 3. Outbound 8B TKIP MIC (OUTBOUND=2) -> CP gets mic8_tx at +0x20 (TX), 0 at +0x28 (RX) */
        memset(&tkip, 0, sizeof(tkip));
        tkip.cipher_type   = SKW_CIPHER_TKIP;
        tkip.key_type      = SKW_KEY_TYPE_GTK;
        tkip.swap_tkip_mic = true;
        assert(magiwifi_assemble_tkip_key(&tkip, tk, sizeof(tk), mic8_tx, sizeof(mic8_tx), 2u));
        assert(tkip.key_len == 32u);
        n = skw_encode_add_key(buf, sizeof(buf), 0u, 18u, &tkip);
        assert(n == SKW_MSG_HDR_BYTES + SKW_KEY_PAYLOAD_BYTES);
        assert(memcmp(buf + 8u + 0x20u, mic8_tx, 8u) == 0);
        assert(memcmp(buf + 8u + 0x28u, zeros8, 8u) == 0);

        /* 4. Missing TKIP_KEY or invalid MIC length rejected cleanly */
        assert(!magiwifi_assemble_tkip_key(&tkip, NULL, 0u, mic16, sizeof(mic16), 3u));
        assert(!magiwifi_assemble_tkip_key(&tkip, tk, 15u, mic16, sizeof(mic16), 3u));
        assert(!magiwifi_assemble_tkip_key(&tkip, tk, sizeof(tk), mic16, 12u, 3u));
        assert(!magiwifi_assemble_tkip_key(&tkip, tk, sizeof(tk), NULL, 0u, 3u));
    }

    /* CMD_DISCONNECT (0x11) verified 8-byte payload */
    n = skw_encode_disconnect(buf, sizeof(buf), 0u, 14u, 0u, 3u);
    assert(n == SKW_MSG_HDR_BYTES + SKW_DISCONNECT_PAYLOAD_BYTES);
    assert(buf[1] == SKW_CMD_DISCONNECT);
    assert(buf[8u + 0u] == 0u && buf[8u + 1u] == 1u && magiwifi_rd16_le(buf + 8u + 2u) == 3u);

    /* Port 6 RX with 12-byte CP prefix + CMD_GET_INFO ACK (MAC at +0x40) */
    uint8_t rx_ack[12u + SKW_ACK_HDR_BYTES + 0x50u];
    memset(rx_ack, 0, sizeof(rx_ack));
    rx_ack[12u + 0u] = (uint8_t)((SKW_MSG_TYPE_CMD_ACK << 4) | 0u);
    rx_ack[12u + 1u] = SKW_CMD_GET_INFO;
    magiwifi_wr16_le(rx_ack + 12u + 2u, 7u);
    magiwifi_wr16_le(rx_ack + 12u + 4u, (uint16_t)(SKW_ACK_HDR_BYTES + 0x50u));
    magiwifi_wr16_le(rx_ack + 12u + 8u, 0u);
    memcpy(rx_ack + 12u + SKW_ACK_HDR_BYTES + SKW_GET_INFO_ACK_MAC_OFFSET, mac, 6u);

    skw_msg_parsed_t parsed;
    assert(skw_parse_cmd_rx(rx_ack, sizeof(rx_ack), true, &parsed));
    assert(parsed.msg_type == SKW_MSG_TYPE_CMD_ACK);
    assert(parsed.id == SKW_CMD_GET_INFO && parsed.seq == 7u && parsed.ack_status == 0u);
    uint8_t decoded_mac[6] = { 0 };
    assert(skw_decode_get_info_ack(parsed.payload, parsed.payload_len, decoded_mac));
    assert(memcmp(decoded_mac, mac, 6u) == 0);

    /* L5: skw_decode_get_info_ack rejects zero, broadcast, multicast MACs and short payload */
    {
        uint8_t bad_info[SKW_GET_INFO_ACK_MIN_BYTES];
        memset(bad_info, 0, sizeof(bad_info));
        assert(!skw_decode_get_info_ack(bad_info, sizeof(bad_info), decoded_mac));
        memset(bad_info + SKW_GET_INFO_ACK_MAC_OFFSET, 0xFF, 6u);
        assert(!skw_decode_get_info_ack(bad_info, sizeof(bad_info), decoded_mac));
        bad_info[SKW_GET_INFO_ACK_MAC_OFFSET] = 0x01u;
        assert(!skw_decode_get_info_ack(bad_info, sizeof(bad_info), decoded_mac));
        memcpy(bad_info + SKW_GET_INFO_ACK_MAC_OFFSET, mac, 6u);
        assert(!skw_decode_get_info_ack(bad_info, SKW_GET_INFO_ACK_MIN_BYTES - 1u, decoded_mac));
    }

    /* M9/H5: 12-byte CP-only frame rejected with has_cp_prefix=true; unprefixed parsing tested */
    uint8_t cp_only[12];
    memset(cp_only, 0, sizeof(cp_only));
    cp_only[0] = (uint8_t)(SKW_MSG_TYPE_EVENT << 4);
    magiwifi_wr16_le(cp_only + 4u, 8u);
    assert(!skw_parse_cmd_rx(cp_only, sizeof(cp_only), true, &parsed));
    assert(skw_parse_cmd_rx(cp_only, sizeof(cp_only), false, &parsed));
    assert(parsed.msg_type == SKW_MSG_TYPE_EVENT && parsed.total_len == 8u);

    /* M9: skw_decode_join_ack, skw_decode_disconnect_evt, skw_decode_rx_mgmt */
    {
        const uint8_t  join_payload[4] = { 3u, 1u, 0u, 7u };
        skw_join_ack_t jack;
        assert(skw_decode_join_ack(join_payload, sizeof(join_payload), &jack));
        assert(jack.peer_idx == 3u && jack.lmac_id == 1u && jack.bc_mc_peer_idx == 7u);
        assert(!skw_decode_join_ack(join_payload, 3u, &jack));

        uint8_t              disc_payload[8];
        skw_disconnect_evt_t devt;
        magiwifi_wr16_le(disc_payload + 0u, 7u);
        memcpy(disc_payload + 2u, ap_bssid, 6u);
        assert(skw_decode_disconnect_evt(disc_payload, sizeof(disc_payload), &devt));
        assert(devt.reason_code == 7u && memcmp(devt.bssid, ap_bssid, 6u) == 0);
        assert(!skw_decode_disconnect_evt(disc_payload, 7u, &devt));

        uint8_t       mgmt_payload[SKW_RX_MGMT_HDR_BYTES + 32u];
        skw_rx_mgmt_t mgmt;
        memset(mgmt_payload, 0, sizeof(mgmt_payload));
        mgmt_payload[0u] = 44u;
        mgmt_payload[1u] = SKW_BAND_5G;
        magiwifi_wr16_le(mgmt_payload + 2u, (uint16_t)(int16_t)-49);
        magiwifi_wr16_le(mgmt_payload + 4u, 32u);
        magiwifi_wr16_le(mgmt_payload + 8u, 0x0010u); /* AssocResp */
        assert(skw_decode_rx_mgmt(mgmt_payload, sizeof(mgmt_payload), &mgmt));
        assert(mgmt.channel == 44u && mgmt.band == SKW_BAND_5G && mgmt.rssi_dbm == -49 && mgmt.frame_len == 32u);
        assert(mgmt.frame == mgmt_payload + SKW_RX_MGMT_HDR_BYTES);
        /* Reject truncated mgmt frame */
        assert(!skw_decode_rx_mgmt(mgmt_payload, SKW_RX_MGMT_HDR_BYTES + 31u, &mgmt));
    }
    /* L3: skw_encode_* bounds and capacity rejections */
    {
        uint8_t tiny[4];
        assert(skw_build_cmd(NULL, sizeof(buf), 0u, SKW_CMD_SYN_VERSION, 1u, NULL, 0u) == 0u);
        assert(skw_build_cmd(buf, sizeof(buf), 0u, SKW_CMD_SYN_VERSION, 1u, NULL, 4u) == 0u);
        assert(skw_build_cmd(tiny, sizeof(tiny), 0u, SKW_CMD_SYN_VERSION, 1u, NULL, 0u) == 0u);
        assert(skw_encode_get_info(tiny, sizeof(tiny), 0u, 1u, 0ULL) == 0u);
        assert(skw_encode_open_dev(buf, sizeof(buf), 0u, 1u, SKW_DEV_MODE_STA, 0u, NULL) == 0u);
        assert(skw_encode_open_dev(tiny, sizeof(tiny), 0u, 1u, SKW_DEV_MODE_STA, 0u, mac) == 0u);
        assert(skw_encode_start_scan(NULL, sizeof(buf), 0u, 1u, NULL, 0u, NULL, 0u, NULL, 0u) == 0u);
        assert(skw_encode_start_scan(buf, sizeof(buf), 0u, 1u, NULL, 1u, NULL, 0u, NULL, 0u) == 0u);
        assert(skw_encode_start_scan(buf, sizeof(buf), 0u, 1u, NULL, 0u, NULL, 1u, NULL, 0u) == 0u);
        assert(skw_encode_start_scan(buf, sizeof(buf), 0u, 1u, NULL, 0u, NULL, 0u, NULL, 1u) == 0u);
        assert(skw_encode_start_scan(buf, sizeof(buf), 0u, 1u, chs, 129u, NULL, 0u, NULL, 0u) == 0u);
        assert(skw_encode_start_scan(buf, sizeof(buf), 0u, 1u, chs, 1u, ssids, 17u, NULL, 0u) == 0u);
        assert(skw_encode_start_scan(buf, sizeof(buf), 0u, 1u, chs, 1u, NULL, 0u, join_ie, 513u) == 0u);
        assert(skw_encode_start_scan(tiny, sizeof(tiny), 0u, 1u, NULL, 0u, NULL, 0u, NULL, 0u) == 0u);
        assert(skw_encode_join(buf, sizeof(buf), 0u, 1u, NULL) == 0u);
        {
            skw_join_params_t bad_jp = jp;
            bad_jp.ie     = NULL;
            bad_jp.ie_len = 4u;
            assert(skw_encode_join(buf, sizeof(buf), 0u, 1u, &bad_jp) == 0u);
            bad_jp.ie     = join_ie;
            bad_jp.ie_len = 1025u;
            assert(skw_encode_join(buf, sizeof(buf), 0u, 1u, &bad_jp) == 0u);
            assert(skw_encode_join(tiny, sizeof(tiny), 0u, 1u, &jp) == 0u);
        }
        assert(skw_encode_auth(buf, sizeof(buf), 0u, 1u, NULL) == 0u);
        {
            skw_auth_params_t bad_ap;
            memset(&bad_ap, 0, sizeof(bad_ap));
            bad_ap.auth_data_len = 4u;
            assert(skw_encode_auth(buf, sizeof(buf), 0u, 1u, &bad_ap) == 0u);
            bad_ap.auth_data     = join_ie;
            bad_ap.auth_data_len = 600u;
            bad_ap.ie            = join_ie;
            bad_ap.ie_len        = 500u;
            assert(skw_encode_auth(buf, sizeof(buf), 0u, 1u, &bad_ap) == 0u);
            assert(skw_encode_auth(tiny, sizeof(tiny), 0u, 1u, &ap) == 0u);
        }
        assert(skw_encode_assoc(buf, sizeof(buf), 0u, 1u, NULL) == 0u);
        {
            skw_assoc_params_t bad_asp = asp;
            bad_asp.req_ie     = NULL;
            bad_asp.req_ie_len = 4u;
            assert(skw_encode_assoc(buf, sizeof(buf), 0u, 1u, &bad_asp) == 0u);
            bad_asp.req_ie     = rsn;
            bad_asp.req_ie_len = 1025u;
            assert(skw_encode_assoc(buf, sizeof(buf), 0u, 1u, &bad_asp) == 0u);
            assert(skw_encode_assoc(tiny, sizeof(tiny), 0u, 1u, &asp) == 0u);
        }
        assert(skw_encode_add_key(buf, sizeof(buf), 0u, 1u, NULL) == 0u);
        {
            skw_key_params_t bad_kp = kp;
            bad_kp.key_len = 33u;
            assert(skw_encode_add_key(buf, sizeof(buf), 0u, 1u, &bad_kp) == 0u);
            assert(skw_encode_add_key(tiny, sizeof(tiny), 0u, 1u, &kp) == 0u);
        }
        assert(skw_encode_del_key(buf, sizeof(buf), 0u, 1u, NULL) == 0u);
        assert(skw_encode_del_key(tiny, sizeof(tiny), 0u, 1u, &kp) == 0u);
        assert(skw_encode_disconnect(tiny, sizeof(tiny), 0u, 1u, 0u, 3u) == 0u);
    }

    /* L3: skw_parse_cmd_rx invalid type, short ACK header, bad length, EVENT_LOCAL */
    {
        uint8_t bad_rx[16];
        memset(bad_rx, 0, sizeof(bad_rx));
        /* CMD type (0) is TX-only and must be rejected on RX */
        bad_rx[0] = (uint8_t)(SKW_MSG_TYPE_CMD << 4);
        magiwifi_wr16_le(bad_rx + 4u, 8u);
        assert(!skw_parse_cmd_rx(bad_rx, sizeof(bad_rx), false, &parsed));
        /* Unknown msg_type (5) rejected */
        bad_rx[0] = (uint8_t)(5u << 4);
        assert(!skw_parse_cmd_rx(bad_rx, sizeof(bad_rx), false, &parsed));
        /* Short ACK header (total_len = 8 < SKW_ACK_HDR_BYTES = 10) rejected */
        bad_rx[0] = (uint8_t)(SKW_MSG_TYPE_CMD_ACK << 4);
        magiwifi_wr16_le(bad_rx + 4u, 8u);
        assert(!skw_parse_cmd_rx(bad_rx, sizeof(bad_rx), false, &parsed));
        /* Valid minimal ACK header (total_len = 10, payload_len = 0) accepted */
        magiwifi_wr16_le(bad_rx + 4u, 10u);
        magiwifi_wr16_le(bad_rx + 8u, 0x0002u);
        assert(skw_parse_cmd_rx(bad_rx, sizeof(bad_rx), false, &parsed));
        assert(parsed.msg_type == SKW_MSG_TYPE_CMD_ACK && parsed.ack_status == 2u &&
               parsed.payload == NULL && parsed.payload_len == 0u);
        /* total_len < SKW_MSG_HDR_BYTES or > avail rejected */
        magiwifi_wr16_le(bad_rx + 4u, 4u);
        assert(!skw_parse_cmd_rx(bad_rx, sizeof(bad_rx), false, &parsed));
        magiwifi_wr16_le(bad_rx + 4u, 32u);
        assert(!skw_parse_cmd_rx(bad_rx, sizeof(bad_rx), false, &parsed));
        /* SKW_MSG_TYPE_EVENT_LOCAL accepted */
        bad_rx[0] = (uint8_t)(SKW_MSG_TYPE_EVENT_LOCAL << 4);
        bad_rx[1] = 0x05u;
        magiwifi_wr16_le(bad_rx + 4u, 10u);
        assert(skw_parse_cmd_rx(bad_rx, sizeof(bad_rx), false, &parsed));
        assert(parsed.msg_type == SKW_MSG_TYPE_EVENT_LOCAL && parsed.id == 0x05u && parsed.payload_len == 2u);
    }
}

static void test_security_ie_and_assoc_req_builder(void)
{
    uint8_t       ie_buf[64];
    uint8_t       body_buf[128];
    const uint8_t pmkid[16] = { 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u };
    const uint8_t prev_bssid[6] = { 0xAAu, 0xBBu, 0xCCu, 0x01u, 0x02u, 0x03u };
    size_t        n;

    /* Open auth -> no security IE */
    assert(magiwifi_build_security_ie(ie_buf, sizeof(ie_buf), 1u, 0u, 0u, false, NULL, 0u) == 0u);
    assert(magiwifi_build_security_ie(NULL, sizeof(ie_buf), 7u, 4u, 4u, false, NULL, 0u) == 0u);

    /* WPA2-PSK (RSNA_PSK = 7) with CCMP (4) without MFP and without PMKID */
    n = magiwifi_build_security_ie(ie_buf, sizeof(ie_buf), 7u, 4u, 4u, false, NULL, 0u);
    assert(n == 22u);
    assert(ie_buf[0] == 48u && ie_buf[1] == 20u);
    assert(magiwifi_rd16_le(ie_buf + 2u) == 1u);
    assert(ie_buf[4] == 0x00u && ie_buf[5] == 0x0Fu && ie_buf[6] == 0xACu && ie_buf[7] == 4u);
    assert(ie_buf[10] == 0x00u && ie_buf[11] == 0x0Fu && ie_buf[12] == 0xACu && ie_buf[13] == 4u);
    assert(ie_buf[16] == 0x00u && ie_buf[17] == 0x0Fu && ie_buf[18] == 0xACu && ie_buf[19] == 2u);
    assert(magiwifi_rd16_le(ie_buf + 20u) == 0x0000u); /* MFPC=0 */
    assert(magiwifi_ies_have_security_ie(ie_buf, n, true));
    assert(!magiwifi_ies_have_security_ie(ie_buf, n, false));

    /* WPA2-PSK with MFP capable (MFPC=1) and 16-byte PMKID */
    n = magiwifi_build_security_ie(ie_buf, sizeof(ie_buf), 7u, 4u, 2u, true, pmkid, sizeof(pmkid));
    assert(n == 40u);
    assert(ie_buf[0] == 48u && ie_buf[1] == 38u);
    assert(ie_buf[7] == 2u); /* group TKIP */
    assert(ie_buf[13] == 4u); /* pairwise CCMP */
    assert(magiwifi_rd16_le(ie_buf + 20u) == 0x0080u); /* MFPC=1 */
    assert(magiwifi_rd16_le(ie_buf + 22u) == 1u);
    assert(memcmp(ie_buf + 24u, pmkid, 16u) == 0);

    /* L3: RSNA (802.1X = 6), WPA3-SAE (9), OWE (10), WPA3-ENT-192 (8), and overflow checks */
    n = magiwifi_build_security_ie(ie_buf, sizeof(ie_buf), 6u, 4u, 4u, true, NULL, 0u);
    assert(n == 22u && ie_buf[19] == 1u && magiwifi_rd16_le(ie_buf + 20u) == 0x0080u);

    n = magiwifi_build_security_ie(ie_buf, sizeof(ie_buf), 9u, 4u, 4u, false, NULL, 0u);
    assert(n == 22u && ie_buf[19] == 8u && magiwifi_rd16_le(ie_buf + 20u) == 0x00C0u); /* MFPC|MFPR */

    n = magiwifi_build_security_ie(ie_buf, sizeof(ie_buf), 10u, 4u, 4u, false, NULL, 0u);
    assert(n == 22u && ie_buf[19] == 18u && magiwifi_rd16_le(ie_buf + 20u) == 0x00C0u);

    n = magiwifi_build_security_ie(ie_buf, sizeof(ie_buf), 8u, 9u, 9u, false, NULL, 0u);
    assert(n == 22u && ie_buf[7] == 9u && ie_buf[13] == 9u && ie_buf[19] == 12u &&
           magiwifi_rd16_le(ie_buf + 20u) == 0x00C0u);

    assert(magiwifi_build_security_ie(ie_buf, 21u, 7u, 4u, 4u, false, NULL, 0u) == 0u);
    assert(magiwifi_build_security_ie(ie_buf, 39u, 7u, 4u, 4u, false, pmkid, sizeof(pmkid)) == 0u);
    assert(magiwifi_build_security_ie(ie_buf, 23u, 4u, 2u, 2u, false, NULL, 0u) == 0u);

    /* WPA1 (3) and WPA1-PSK (4) with TKIP (2) */
    n = magiwifi_build_security_ie(ie_buf, sizeof(ie_buf), 3u, 2u, 2u, false, NULL, 0u);
    assert(n == 24u && ie_buf[23] == 1u);

    n = magiwifi_build_security_ie(ie_buf, sizeof(ie_buf), 4u, 2u, 2u, false, NULL, 0u);
    assert(n == 24u);
    assert(ie_buf[0] == 221u && ie_buf[1] == 22u);
    assert(ie_buf[2] == 0x00u && ie_buf[3] == 0x50u && ie_buf[4] == 0xF2u && ie_buf[5] == 0x01u);
    assert(ie_buf[11] == 2u && ie_buf[17] == 2u && ie_buf[23] == 2u);
    assert(magiwifi_ies_have_security_ie(ie_buf, n, false));
    assert(!magiwifi_ies_have_security_ie(ie_buf, n, true));

    /* 802.11 AssocReq body and ReassocReq body */
    n = magiwifi_build_assoc_req_body(body_buf, sizeof(body_buf), 0x0411u, 10u, false, NULL,
                                      (const uint8_t *)"TestAP", 6u, ie_buf, 24u);
    assert(n == 4u + 2u + 6u + 24u);
    assert(magiwifi_rd16_le(body_buf) == 0x0411u && magiwifi_rd16_le(body_buf + 2u) == 10u);
    assert(body_buf[4] == 0u && body_buf[5] == 6u && memcmp(body_buf + 6u, "TestAP", 6u) == 0);
    assert(memcmp(body_buf + 12u, ie_buf, 24u) == 0);

    n = magiwifi_build_assoc_req_body(body_buf, sizeof(body_buf), 0x0411u, 10u, true, prev_bssid,
                                      (const uint8_t *)"TestAP", 6u, ie_buf, 24u);
    assert(n == 10u + 2u + 6u + 24u);
    assert(memcmp(body_buf + 4u, prev_bssid, 6u) == 0);
    assert(body_buf[10] == 0u && body_buf[11] == 6u);

    /* L3: magiwifi_build_assoc_req_body error paths */
    assert(magiwifi_build_assoc_req_body(NULL, sizeof(body_buf), 0x0411u, 10u, false, NULL,
                                         (const uint8_t *)"TestAP", 6u, NULL, 0u) == 0u);
    assert(magiwifi_build_assoc_req_body(body_buf, sizeof(body_buf), 0x0411u, 10u, true, NULL,
                                         (const uint8_t *)"TestAP", 6u, NULL, 0u) == 0u);
    assert(magiwifi_build_assoc_req_body(body_buf, sizeof(body_buf), 0x0411u, 10u, false, NULL,
                                         (const uint8_t *)"TestAP", 6u, NULL, 8u) == 0u);
    assert(magiwifi_build_assoc_req_body(body_buf, 11u, 0x0411u, 10u, false, NULL,
                                         (const uint8_t *)"TestAP", 6u, NULL, 0u) == 0u);
    assert(magiwifi_build_assoc_req_body(body_buf, 20u, 0x0411u, 10u, false, NULL,
                                         (const uint8_t *)"TestAP", 6u, ie_buf, 24u) == 0u);
}

static void test_wdi_scan_channels_and_sec_intersection(void)
{
    /* H1 / L3: WDI_TLV_BAND_CHANNEL with WDI_TLV_CHANNEL_INFO_LIST (0x0041) */
    {
        uint8_t               buf[128];
        uint8_t               ch_arr[12];
        magiwifi_tlv_writer_t w;
        uint32_t              band = 0u;
        uint8_t               out_ch[16];
        size_t                num_ch = 0u;
        bool                  has_list = false;

        magiwifi_wr32_le(ch_arr + 0u, 36u);
        magiwifi_wr32_le(ch_arr + 4u, 44u);
        magiwifi_wr32_le(ch_arr + 8u, 149u);

        magiwifi_tlv_writer_init(&w, buf, sizeof(buf));
        assert(magiwifi_tlv_put_u32(&w, MAGI_WDI_TLV_BANDID, 2u)); /* WDI_BAND_ID_5000 */
        assert(magiwifi_tlv_put_raw(&w, MAGI_WDI_TLV_CHANNEL_INFO_LIST, ch_arr, sizeof(ch_arr)));
        assert(magiwifi_parse_wdi_band_channel_tlv(buf, w.len, &band, out_ch, 16u, &num_ch, &has_list));
        assert(band == 2u && has_list && num_ch == 3u);
        assert(out_ch[0] == 36u && out_ch[1] == 44u && out_ch[2] == 149u);

        /* Verify legacy TLV 0x0004 is NOT mistaken for 0x0041 inside WDI_TLV_BAND_CHANNEL */
        magiwifi_tlv_writer_init(&w, buf, sizeof(buf));
        assert(magiwifi_tlv_put_u32(&w, MAGI_WDI_TLV_BANDID, 1u));
        assert(magiwifi_tlv_put_raw(&w, MAGI_WDI_TLV_CHANNEL_LIST, ch_arr, sizeof(ch_arr)));
        assert(magiwifi_parse_wdi_band_channel_tlv(buf, w.len, &band, out_ch, 16u, &num_ch, &has_list));
        assert(band == 1u && !has_list && num_ch == 0u);

        /* WDI_TLV_BAND_CHANNEL_LIST (0x016E) flat 12-byte entries */
        uint8_t flat[24];
        magiwifi_band_channel_entry_t entries[4];
        magiwifi_wr32_le(flat + 0u, 1u);     /* 2.4 GHz */
        magiwifi_wr32_le(flat + 4u, 6u);     /* ch 6 */
        magiwifi_wr32_le(flat + 8u, 2437u);
        magiwifi_wr32_le(flat + 12u, 2u);    /* 5 GHz */
        magiwifi_wr32_le(flat + 16u, 52u);   /* ch 52 */
        magiwifi_wr32_le(flat + 20u, 5260u);
        assert(magiwifi_parse_wdi_band_channel_list_tlv(flat, sizeof(flat), entries, 4u) == 2u);
        assert(entries[0].wdi_band == 1u && entries[0].channel == 6u);
        assert(entries[1].wdi_band == 2u && entries[1].channel == 52u);
        assert(magiwifi_parse_wdi_band_channel_list_tlv(flat, 11u, entries, 4u) == 0u);
    }

    /* H2 / L3: RSN/WPA Beacon IE parser + multi-cipher intersection + AP-driven MFP */
    {
        /* 1. Mixed WPA2-PSK AP (group TKIP, pairwise {TKIP, CCMP}, AKM PSK, MFPC=0) + WPA1 IE */
        const uint8_t mixed_ies[] = {
            /* RSN IE (ID 48, len 24): ver=1, group=TKIP, pairwise={TKIP, CCMP}, akm={PSK}, caps=0x0000 */
            48u, 24u,
            0x01u, 0x00u,
            0x00u, 0x0Fu, 0xACu, 0x02u,
            0x02u, 0x00u,
            0x00u, 0x0Fu, 0xACu, 0x02u,
            0x00u, 0x0Fu, 0xACu, 0x04u,
            0x01u, 0x00u,
            0x00u, 0x0Fu, 0xACu, 0x02u,
            0x00u, 0x00u,
            /* WPA1 IE (ID 221, len 22): OUI 00:50:F2:01, ver=1, group=TKIP, uc={TKIP}, akm={PSK} */
            221u, 22u,
            0x00u, 0x50u, 0xF2u, 0x01u,
            0x01u, 0x00u,
            0x00u, 0x50u, 0xF2u, 0x02u,
            0x01u, 0x00u,
            0x00u, 0x50u, 0xF2u, 0x02u,
            0x01u, 0x00u,
            0x00u, 0x50u, 0xF2u, 0x02u
        };
        magiwifi_sec_ie_info_t   sec;
        magiwifi_sec_selection_t sel;
        const uint32_t           wdi_auths[2] = { 7u, 4u };     /* RSNA_PSK, WPA_PSK */
        const uint32_t           wdi_ucs[2]   = { 2u, 4u };     /* TKIP first, CCMP second */
        const uint32_t           wdi_mcs[2]   = { 4u, 2u };     /* CCMP first, TKIP second */

        assert(magiwifi_parse_sec_ies(mixed_ies, sizeof(mixed_ies), &sec));
        assert(sec.has_rsn && sec.has_wpa);
        assert(sec.rsn_group_cipher == 2u && sec.rsn_pairwise_count == 2u && sec.rsn_akm_count == 1u);
        assert(!sec.rsn_mfpc && !sec.rsn_mfpr);
        assert(sec.wpa_group_cipher == 2u && sec.wpa_pairwise_count == 1u && sec.wpa_akm_count == 1u);

        /* Intersection prefers CCMP unicast (stronger), matches AP's TKIP group cipher, disables MFP */
        magiwifi_select_security_suites(wdi_auths, 2u, wdi_ucs, 2u, wdi_mcs, 2u, &sec, true, &sel);
        assert(sel.auth_algo == 7u && sel.uc_cipher == 4u && sel.mc_cipher == 2u);
        assert(!sel.use_mfp && !sel.mfp_mismatch && sel.mgmt_cipher == 0u);

        /* When OS only asks for WPA1-PSK (4), selects WPA1 + TKIP */
        const uint32_t wpa1_only[1] = { 4u };
        magiwifi_select_security_suites(wpa1_only, 1u, wdi_ucs, 2u, wdi_mcs, 2u, &sec, true, &sel);
        assert(sel.auth_algo == 4u && sel.uc_cipher == 2u && sel.mc_cipher == 2u);
        assert(!sel.use_mfp && !sel.mfp_mismatch && sel.mgmt_cipher == 0u);

        /* 2. Wi-Fi 6 / WPA2-WPA3 transition AP (MFPC=1, AKM={PSK, SAE}, group/pairwise CCMP) */
        const uint8_t transition_ies[] = {
            48u, 24u,
            0x01u, 0x00u,
            0x00u, 0x0Fu, 0xACu, 0x04u,
            0x01u, 0x00u,
            0x00u, 0x0Fu, 0xACu, 0x04u,
            0x02u, 0x00u,
            0x00u, 0x0Fu, 0xACu, 0x02u,
            0x00u, 0x0Fu, 0xACu, 0x08u,
            0x80u, 0x00u /* MFPC=1, MFPR=0 */
        };
        assert(magiwifi_parse_sec_ies(transition_ies, sizeof(transition_ies), &sec));
        assert(sec.has_rsn && sec.rsn_mfpc && !sec.rsn_mfpr && sec.rsn_group_mgmt_cipher == 0x06u);
        const uint32_t psk_only[1] = { 7u };
        magiwifi_select_security_suites(psk_only, 1u, wdi_ucs, 2u, wdi_mcs, 2u, &sec, true, &sel);
        assert(sel.auth_algo == 7u && sel.uc_cipher == 4u && sel.mc_cipher == 4u);
        assert(sel.use_mfp && !sel.mfp_mismatch && sel.mgmt_cipher == 0x06u); /* WDI_CIPHER_ALGO_BIP */

        /* H1 regression: MFPEnabled=false against MFPC=1/MFPR=0 AP MUST suppress MFP cleanly */
        magiwifi_select_security_suites(psk_only, 1u, wdi_ucs, 2u, wdi_mcs, 2u, &sec, false, &sel);
        assert(sel.auth_algo == 7u && sel.uc_cipher == 4u && sel.mc_cipher == 4u);
        assert(!sel.use_mfp && !sel.mfp_required && !sel.mfp_mismatch && sel.mgmt_cipher == 0u);

        /* 3. Fallback with NULL ap_sec picks index 0 and disables MFP for RSNA_PSK */
        magiwifi_select_security_suites(wdi_auths, 2u, wdi_ucs, 2u, wdi_mcs, 2u, NULL, true, &sel);
        assert(sel.auth_algo == 7u && sel.uc_cipher == 2u && sel.mc_cipher == 4u);
        assert(!sel.use_mfp && !sel.mfp_mismatch && sel.mgmt_cipher == 0u);

        /* 4. Malformed RSN IE (absurd pairwise count) rejected */
        const uint8_t bad_rsn[] = { 48u, 8u, 0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u, 0xFFu, 0x00u };
        assert(!magiwifi_parse_sec_ies(bad_rsn, sizeof(bad_rsn), &sec));

        /* 5. M3 regression: mid-field truncated RSN & WPA IEs rejected and leave output clean */
        {
            const uint8_t trunc_rsn_4b[] = { 48u, 4u, 0x01u, 0x00u, 0x00u, 0x00u };
            const uint8_t trunc_rsn_5b[] = { 48u, 5u, 0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu };
            const uint8_t trunc_rsn_caps[] = {
                48u, 19u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x02u,
                0x80u /* truncated 1-byte RSN caps */
            };
            const uint8_t trunc_rsn_mgmt[] = {
                48u, 24u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x06u,
                0xC0u, 0x00u,
                0x00u, 0x00u, /* PMKID count = 0 */
                0x00u, 0x0Fu  /* truncated 2-byte Group Mgmt Cipher */
            };
            const uint8_t trunc_wpa_4b[] = {
                221u, 8u,
                0x00u, 0x50u, 0xF2u, 0x01u,
                0x01u, 0x00u, 0x00u, 0x00u
            };
            const uint8_t trunc_rsn_plus_valid_wpa[] = {
                /* Truncated RSN (must not dirty rsn_* fields) followed by valid WPA1 */
                48u, 10u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, /* truncated pairwise suite */
                221u, 22u,
                0x00u, 0x50u, 0xF2u, 0x01u,
                0x01u, 0x00u,
                0x00u, 0x50u, 0xF2u, 0x02u,
                0x01u, 0x00u, 0x00u, 0x50u, 0xF2u, 0x02u,
                0x01u, 0x00u, 0x00u, 0x50u, 0xF2u, 0x02u
            };

            assert(!magiwifi_parse_sec_ies(trunc_rsn_4b, sizeof(trunc_rsn_4b), &sec));
            assert(!sec.has_rsn && sec.rsn_group_cipher == 0u && sec.rsn_pairwise_count == 0u);
            assert(!magiwifi_parse_sec_ies(trunc_rsn_5b, sizeof(trunc_rsn_5b), &sec));
            assert(!magiwifi_parse_sec_ies(trunc_rsn_caps, sizeof(trunc_rsn_caps), &sec));
            assert(!sec.has_rsn && sec.rsn_akm_count == 0u);
            assert(!magiwifi_parse_sec_ies(trunc_rsn_mgmt, sizeof(trunc_rsn_mgmt), &sec));
            assert(!sec.has_rsn && !sec.rsn_mfpr && sec.rsn_group_mgmt_cipher == 0u);
            assert(!magiwifi_parse_sec_ies(trunc_wpa_4b, sizeof(trunc_wpa_4b), &sec));
            assert(!sec.has_wpa && sec.wpa_group_cipher == 0u);

            assert(magiwifi_parse_sec_ies(trunc_rsn_plus_valid_wpa, sizeof(trunc_rsn_plus_valid_wpa), &sec));
            assert(!sec.has_rsn && sec.rsn_group_cipher == 0u && sec.rsn_pairwise_count == 0u);
            assert(sec.has_wpa && sec.wpa_group_cipher == 2u && sec.wpa_akm_count == 1u);
        }

        /* 6. M4 regression: MFPR=1 + SHA-256 AKM (00:0F:AC:06 / 05) + BIP-GMAC-256 negotiation & IE builder */
        {
            const uint8_t mfpr_sha256_ies[] = {
                /* RSN IE: group CCMP, pairwise CCMP, AKM {PSK-SHA256 (06)}, caps MFPC|MFPR (0x00C0),
                 * PMKID count 0, Group Mgmt Cipher BIP-GMAC-256 (00:0F:AC:0C). */
                48u, 26u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x06u,
                0xC0u, 0x00u,
                0x00u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x0Cu
            };
            const uint32_t wdi_psk[1] = { 7u };
            const uint32_t wdi_ccmp[1] = { 4u };
            uint8_t        built_ie[64];
            size_t         built_len;
            const uint8_t  pmkid16[16] = { 0xAAu, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u };

            assert(magiwifi_parse_sec_ies(mfpr_sha256_ies, sizeof(mfpr_sha256_ies), &sec));
            assert(sec.has_rsn && sec.rsn_mfpc && sec.rsn_mfpr);
            assert(sec.rsn_akm_count == 1u && sec.rsn_akms[0] == 7u && sec.rsn_akm_suites[0] == 6u);
            assert(sec.rsn_group_mgmt_cipher == 0x0Cu); /* WDI_CIPHER_ALGO_BIP_GMAC_256 */

            magiwifi_select_security_suites(wdi_psk, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, &sec, true, &sel);
            assert(sel.auth_algo == 7u && sel.akm_suite == 6u);
            assert(sel.use_mfp && sel.mfp_required && !sel.mfp_mismatch && sel.mgmt_cipher == 0x0Cu);

            /* H1 regression: MFPEnabled=false against MFPR=1 AP MUST reject with mfp_mismatch */
            {
                magiwifi_sec_selection_t badSel;
                magiwifi_select_security_suites(wdi_psk, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, &sec, false, &badSel);
                assert(!badSel.use_mfp && !badSel.mfp_required && badSel.mfp_mismatch && badSel.mgmt_cipher == 0u);
            }

            /* Build RSN IE without PMKID -> must emit AKM 06, caps 0x00C0, PMKID count 0, mgmt suite 0x0C */
            built_len = magiwifi_build_security_ie_ex(
                built_ie, sizeof(built_ie),
                sel.auth_algo, sel.akm_suite, sel.uc_cipher, sel.mc_cipher, sel.mgmt_cipher,
                sel.use_mfp, sel.mfp_required, NULL, 0u);
            assert(built_len == 28u);
            assert(built_ie[0] == 48u && built_ie[1] == 26u);
            assert(built_ie[19] == 6u); /* PSK-SHA256 */
            assert(magiwifi_rd16_le(built_ie + 20u) == 0x00C0u); /* MFPC | MFPR */
            assert(magiwifi_rd16_le(built_ie + 22u) == 0u);      /* PMKID count = 0 */
            assert(built_ie[24] == 0x00u && built_ie[25] == 0x0Fu && built_ie[26] == 0xACu && built_ie[27] == 12u);

            /* Round-trip parse of built RSN IE with PMKID + BIP-GMAC-256 */
            built_len = magiwifi_build_security_ie_ex(
                built_ie, sizeof(built_ie),
                sel.auth_algo, sel.akm_suite, sel.uc_cipher, sel.mc_cipher, sel.mgmt_cipher,
                sel.use_mfp, sel.mfp_required, pmkid16, sizeof(pmkid16));
            assert(built_len == 44u);
            assert(magiwifi_rd16_le(built_ie + 22u) == 1u);
            assert(memcmp(built_ie + 24u, pmkid16, 16u) == 0);
            assert(built_ie[40] == 0x00u && built_ie[41] == 0x0Fu && built_ie[42] == 0xACu && built_ie[43] == 12u);
            {
                magiwifi_sec_ie_info_t rt;
                assert(magiwifi_parse_sec_ies(built_ie, built_len, &rt));
                assert(rt.has_rsn && rt.rsn_mfpc && rt.rsn_mfpr && rt.rsn_akm_suites[0] == 6u);
                assert(rt.rsn_group_mgmt_cipher == 0x0Cu);
            }

            /* 802.1X AP advertising both SHA1 (01) and SHA256 (05) with MFPR=1 -> selects SHA256 (05) */
            const uint8_t ent_dual_mfpr[] = {
                48u, 24u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x02u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x01u,
                0x00u, 0x0Fu, 0xACu, 0x05u,
                0xC0u, 0x00u
            };
            const uint32_t wdi_ent[1] = { 6u };
            assert(magiwifi_parse_sec_ies(ent_dual_mfpr, sizeof(ent_dual_mfpr), &sec));
            assert(sec.rsn_akm_count == 2u);
            magiwifi_select_security_suites(wdi_ent, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, &sec, true, &sel);
            assert(sel.auth_algo == 6u && sel.akm_suite == 5u && sel.use_mfp && sel.mfp_required && !sel.mfp_mismatch);
        }

        /* 7. M5 / L12 regression: 802.11r FT AKMs (03, 04, 09) filtered out */
        {
            /* AP advertising {FT-PSK (04), PSK-SHA256 (06)} with MFPR=1 -> selects 06, never 04 */
            const uint8_t ft_psk_sha256_ies[] = {
                48u, 24u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x02u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u, /* FT-PSK (unsupported) */
                0x00u, 0x0Fu, 0xACu, 0x06u, /* PSK-SHA256 (supported) */
                0xC0u, 0x00u
            };
            /* AP advertising {FT-PSK (04), PSK (02)} -> selects 02, never 04 */
            const uint8_t ft_psk_sha1_ies[] = {
                48u, 24u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x02u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u, /* FT-PSK */
                0x00u, 0x0Fu, 0xACu, 0x02u, /* PSK */
                0x80u, 0x00u
            };
            /* AP advertising {FT-PSK (04)} alone -> rejected (no supported AKM) */
            const uint8_t ft_psk_only_ies[] = {
                48u, 20u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u, /* FT-PSK only */
                0x80u, 0x00u
            };
            /* AP advertising {FT-802.1X (03), FT-SAE (09)} alone -> both filtered out */
            const uint8_t ft_ent_sae_only_ies[] = {
                48u, 24u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x02u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x03u, /* FT-802.1X */
                0x00u, 0x0Fu, 0xACu, 0x09u, /* FT-SAE */
                0xC0u, 0x00u
            };
            /* AP advertising {FT-SAE (09), SAE (08)} -> selects 08 */
            const uint8_t ft_sae_mixed_ies[] = {
                48u, 24u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x02u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x09u, /* FT-SAE */
                0x00u, 0x0Fu, 0xACu, 0x08u, /* SAE */
                0xC0u, 0x00u
            };
            const uint32_t wdi_psk[1]  = { 7u };
            const uint32_t wdi_sae[1]  = { 9u };
            const uint32_t wdi_ccmp[1] = { 4u };
            uint8_t        built_ie[64];
            size_t         built_len;

            assert(magiwifi_parse_sec_ies(ft_psk_sha256_ies, sizeof(ft_psk_sha256_ies), &sec));
            assert(sec.has_rsn && sec.rsn_akm_count == 1u && sec.rsn_akm_suites[0] == 6u);
            magiwifi_select_security_suites(wdi_psk, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, &sec, true, &sel);
            assert(sel.auth_algo == 7u && sel.akm_suite == 6u && sel.use_mfp && sel.mfp_required && !sel.mfp_mismatch);

            assert(magiwifi_parse_sec_ies(ft_psk_sha1_ies, sizeof(ft_psk_sha1_ies), &sec));
            assert(sec.has_rsn && sec.rsn_akm_count == 1u && sec.rsn_akm_suites[0] == 2u);
            magiwifi_select_security_suites(wdi_psk, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, &sec, true, &sel);
            assert(sel.auth_algo == 7u && sel.akm_suite == 2u && sel.use_mfp && !sel.mfp_required && !sel.mfp_mismatch);

            assert(magiwifi_parse_sec_ies(ft_psk_only_ies, sizeof(ft_psk_only_ies), &sec));
            assert(sec.has_rsn && sec.rsn_akm_count == 0u);
            magiwifi_select_security_suites(wdi_psk, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, &sec, true, &sel);
            assert(sel.akm_suite == 0u && !sel.use_mfp && !sel.mfp_mismatch);

            assert(magiwifi_parse_sec_ies(ft_ent_sae_only_ies, sizeof(ft_ent_sae_only_ies), &sec));
            assert(sec.has_rsn && sec.rsn_akm_count == 0u);

            assert(magiwifi_parse_sec_ies(ft_sae_mixed_ies, sizeof(ft_sae_mixed_ies), &sec));
            assert(sec.has_rsn && sec.rsn_akm_count == 1u && sec.rsn_akm_suites[0] == 8u);
            magiwifi_select_security_suites(wdi_sae, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, &sec, true, &sel);
            assert(sel.auth_algo == 9u && sel.akm_suite == 8u && sel.use_mfp && sel.mfp_required && !sel.mfp_mismatch);
            magiwifi_select_security_suites(wdi_sae, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, &sec, false, &sel);
            assert(!sel.use_mfp && sel.mfp_mismatch);

            /* Defensive guard: build_security_ie_ex ignores FT override 04 and emits non-FT suite */
            built_len = magiwifi_build_security_ie_ex(
                built_ie, sizeof(built_ie), 7u, 4u, 4u, 4u, 0u, false, false, NULL, 0u);
            assert(built_len == 22u && built_ie[19] == 2u);
        }

        /* 8. L10 / L12 regression: WDI_AUTH_ALGO_WPA3_ENT (11) mandatory MFP + SHA-256 AKM 05 */
        {
            const uint8_t ent_mixed_mfpc[] = {
                48u, 24u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x02u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x01u, /* 802.1X SHA-1 */
                0x00u, 0x0Fu, 0xACu, 0x05u, /* 802.1X SHA-256 */
                0x80u, 0x00u                /* MFPC=1, MFPR=0 */
            };
            const uint8_t ent_sha1_only[] = {
                48u, 20u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
                0x01u, 0x00u,
                0x00u, 0x0Fu, 0xACu, 0x01u, /* 802.1X SHA-1 only */
                0x00u, 0x00u
            };
            const uint32_t wdi_wpa3_ent[1]      = { 11u };
            const uint32_t wdi_wpa3_then_rsna[2] = { 11u, 6u };
            const uint32_t wdi_ccmp[1]          = { 4u };
            uint8_t        built_ie[64];
            size_t         built_len;

            /* Against mixed AP (MFPR=0), WPA3-ENT (11) enforces MFPC|MFPR and SHA-256 (05) when MFP enabled */
            assert(magiwifi_parse_sec_ies(ent_mixed_mfpc, sizeof(ent_mixed_mfpc), &sec));
            magiwifi_select_security_suites(wdi_wpa3_ent, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, &sec, true, &sel);
            assert(sel.auth_algo == 11u && sel.akm_suite == 5u);
            assert(sel.use_mfp && sel.mfp_required && !sel.mfp_mismatch && sel.mgmt_cipher == 0x06u);

            /* Against SHA-1-only AP, WPA3-ENT (11) is skipped in favor of RSNA (6) with AKM 01 */
            assert(magiwifi_parse_sec_ies(ent_sha1_only, sizeof(ent_sha1_only), &sec));
            magiwifi_select_security_suites(wdi_wpa3_then_rsna, 2u, wdi_ccmp, 1u, wdi_ccmp, 1u, &sec, true, &sel);
            assert(sel.auth_algo == 6u && sel.akm_suite == 1u && !sel.use_mfp && !sel.mfp_required && !sel.mfp_mismatch);

            /* Fallback without beacon IE: WPA3-ENT (11) forces MFP + SHA-256 (05) when enabled, rejects when disabled */
            magiwifi_select_security_suites(wdi_wpa3_ent, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, NULL, true, &sel);
            assert(sel.auth_algo == 11u && sel.akm_suite == 5u);
            assert(sel.use_mfp && sel.mfp_required && !sel.mfp_mismatch && sel.mgmt_cipher == 0x06u);
            magiwifi_select_security_suites(wdi_wpa3_ent, 1u, wdi_ccmp, 1u, wdi_ccmp, 1u, NULL, false, &sel);
            assert(!sel.use_mfp && sel.mfp_mismatch);

            /* IE builder for WPA3-ENT (11) forces MFPC|MFPR (0x00C0) and AKM 05 even with mfp flags false */
            built_len = magiwifi_build_security_ie(built_ie, sizeof(built_ie), 11u, 4u, 4u, false, NULL, 0u);
            assert(built_len == 22u);
            assert(built_ie[19] == 5u);
            assert(magiwifi_rd16_le(built_ie + 20u) == 0x00C0u);
        }
    }
}

static void test_rssi_and_mac_edge_cases(void)
{
    /* L3: magiwifi_rssi_to_link_quality clamping boundaries */
    assert(magiwifi_rssi_to_link_quality(-120) == 0u);
    assert(magiwifi_rssi_to_link_quality(-100) == 0u);
    assert(magiwifi_rssi_to_link_quality(-99) == 2u);
    assert(magiwifi_rssi_to_link_quality(-75) == 50u);
    assert(magiwifi_rssi_to_link_quality(-51) == 98u);
    assert(magiwifi_rssi_to_link_quality(-50) == 100u);
    assert(magiwifi_rssi_to_link_quality(-20) == 100u);
    assert(magiwifi_rssi_to_link_quality(0) == 100u);

    /* L3: magiwifi_mac_is_valid_unicast edge cases */
    const uint8_t zero_mac[6]  = { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    const uint8_t bcast_mac[6] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
    const uint8_t mcast_mac[6] = { 0x01u, 0x00u, 0x5Eu, 0x00u, 0x00u, 0x01u };
    const uint8_t local_mac[6] = { 0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    const uint8_t glob_mac[6]  = { 0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u };
    assert(!magiwifi_mac_is_valid_unicast(NULL));
    assert(!magiwifi_mac_is_valid_unicast(zero_mac));
    assert(!magiwifi_mac_is_valid_unicast(bcast_mac));
    assert(!magiwifi_mac_is_valid_unicast(mcast_mac));
    assert(magiwifi_mac_is_valid_unicast(local_mac));
    assert(magiwifi_mac_is_valid_unicast(glob_mac));

    /* L5: magiwifi_skw_band_to_wdi / magiwifi_wdi_band_to_skw across all bands */
    assert(magiwifi_skw_band_to_wdi(SKW_BAND_2G) == 1u);
    assert(magiwifi_skw_band_to_wdi(SKW_BAND_5G) == 2u);
    assert(magiwifi_skw_band_to_wdi(SKW_BAND_6G) == 5u);
    assert(magiwifi_skw_band_to_wdi(99u) == 1u);

    assert(magiwifi_wdi_band_to_skw(1u) == SKW_BAND_2G);
    assert(magiwifi_wdi_band_to_skw(2u) == SKW_BAND_5G);
    assert(magiwifi_wdi_band_to_skw(5u) == SKW_BAND_6G);
    assert(magiwifi_wdi_band_to_skw(0u) == SKW_BAND_2G);
    assert(magiwifi_wdi_band_to_skw(99u) == SKW_BAND_2G);
}

static void test_scan_report_and_beacon_tlv(void)
{
    /* Synthetic 802.11 Beacon frame: 24B hdr + 12B fixed + SSID IE + RSN IE */
    uint8_t beacon_frame[24u + 12u + 9u + 6u];
    memset(beacon_frame, 0, sizeof(beacon_frame));
    magiwifi_wr16_le(beacon_frame + 0u, 0x0080u); /* Beacon */
    const uint8_t bssid[6] = { 0x12u, 0x34u, 0x56u, 0x78u, 0x9Au, 0xBCu };
    memcpy(beacon_frame + 16u, bssid, 6u);
    magiwifi_wr64_le(beacon_frame + 24u, 0x0000112233445566ULL);
    magiwifi_wr16_le(beacon_frame + 32u, 100u);
    magiwifi_wr16_le(beacon_frame + 34u, 0x0411u);
    /* SSID IE: "MagiAP6" (len 7) */
    beacon_frame[36u] = 0u;
    beacon_frame[37u] = 7u;
    memcpy(beacon_frame + 38u, "MagiAP6", 7u);
    /* RSN IE */
    beacon_frame[45u] = 48u;
    beacon_frame[46u] = 4u;
    beacon_frame[47u] = 1u;

    /* Wrap in port 6 RX 12B CP prefix + skw_msg EVT_SCAN_REPORT (0x0B) */
    uint8_t rx_evt[12u + SKW_MSG_HDR_BYTES + SKW_SCAN_REPORT_HDR_BYTES + sizeof(beacon_frame)];
    memset(rx_evt, 0, sizeof(rx_evt));
    rx_evt[12u + 0u] = (uint8_t)((SKW_MSG_TYPE_EVENT << 4) | 0u);
    rx_evt[12u + 1u] = SKW_EVT_SCAN_REPORT;
    magiwifi_wr16_le(rx_evt + 12u + 4u, (uint16_t)(SKW_MSG_HDR_BYTES + SKW_SCAN_REPORT_HDR_BYTES + sizeof(beacon_frame)));
    uint8_t * evp = rx_evt + 12u + SKW_MSG_HDR_BYTES;
    evp[0u] = 36u;
    evp[1u] = SKW_BAND_5G;
    magiwifi_wr16_le(evp + 2u, (uint16_t)(int16_t)-58);
    magiwifi_wr16_le(evp + 4u, (uint16_t)sizeof(beacon_frame));
    memcpy(evp + 8u, beacon_frame, sizeof(beacon_frame));

    skw_msg_parsed_t       msg;
    skw_scan_report_t      rep;
    magiwifi_beacon_info_t info;
    assert(skw_parse_cmd_rx(rx_evt, sizeof(rx_evt), true, &msg));
    assert(msg.msg_type == SKW_MSG_TYPE_EVENT && msg.id == SKW_EVT_SCAN_REPORT);
    assert(skw_decode_scan_report(msg.payload, msg.payload_len, &rep));
    assert(rep.channel == 36u && rep.band == SKW_BAND_5G && rep.rssi_dbm == -58);
    assert(magiwifi_parse_beacon_frame(rep.frame, rep.frame_len, &info));
    assert(!info.is_probe_resp);
    assert(memcmp(info.bssid, bssid, 6u) == 0);
    assert(info.ssid_len == 7u && memcmp(info.ssid, "MagiAP6", 7u) == 0);
    assert(info.rsn_ie != NULL && info.rsn_ie_len == 6u);

    /* Build WDI_TLV_BSS_ENTRY and verify inner TLVs */
    uint8_t               tlv_buf[256];
    magiwifi_tlv_writer_t w;
    magiwifi_tlv_view_t   outer;
    magiwifi_tlv_view_t   inner;

    magiwifi_tlv_writer_init(&w, tlv_buf, sizeof(tlv_buf));
    assert(magiwifi_build_wdi_bss_entry_tlv(&w, &info, rep.channel, rep.band, rep.rssi_dbm, 9999ULL));
    assert(magiwifi_tlv_find(tlv_buf, w.len, MAGI_WDI_TLV_BSS_ENTRY, &outer));
    assert(magiwifi_tlv_find(outer.value, outer.length, MAGI_WDI_TLV_BSSID, &inner));
    assert(inner.length == 6u && memcmp(inner.value, bssid, 6u) == 0);
    assert(magiwifi_tlv_find(outer.value, outer.length, MAGI_WDI_TLV_BEACON_FRAME, &inner));
    assert(inner.length == info.body_len);
    assert(magiwifi_tlv_find(outer.value, outer.length, MAGI_WDI_TLV_BSS_ENTRY_CHANNEL_INFO, &inner));
    assert(inner.length == 8u && magiwifi_rd32_le(inner.value) == 36u && magiwifi_rd32_le(inner.value + 4u) == 2u);
    /* L3: Verify Signal Info and Age Info TLV payloads */
    assert(magiwifi_tlv_find(outer.value, outer.length, MAGI_WDI_TLV_BSS_ENTRY_SIGNAL_INFO, &inner));
    assert(inner.length == 8u && (int32_t)magiwifi_rd32_le(inner.value) == -58 &&
           magiwifi_rd32_le(inner.value + 4u) == 84u);
    assert(magiwifi_tlv_find(outer.value, outer.length, MAGI_WDI_TLV_BSS_ENTRY_AGE_INFO, &inner));
    assert(inner.length == 9u && magiwifi_rd64_le(inner.value) == 9999ULL && inner.value[8] == 0u);

    /* L3: Verify magiwifi_build_wdi_bss_entry_tlv overflow and invalid argument handling */
    {
        uint8_t               tiny_tlv[32];
        magiwifi_beacon_info_t empty_beacon;
        magiwifi_tlv_writer_init(&w, tiny_tlv, sizeof(tiny_tlv));
        assert(!magiwifi_build_wdi_bss_entry_tlv(&w, &info, rep.channel, rep.band, rep.rssi_dbm, 9999ULL));
        assert(w.overflowed);
        memset(&empty_beacon, 0, sizeof(empty_beacon));
        magiwifi_tlv_writer_init(&w, tlv_buf, sizeof(tlv_buf));
        assert(!magiwifi_build_wdi_bss_entry_tlv(&w, &empty_beacon, 1u, SKW_BAND_2G, -60, 0ULL));
        assert(!magiwifi_build_wdi_bss_entry_tlv(NULL, &info, 1u, SKW_BAND_2G, -60, 0ULL));
    }

    /* M9: ProbeResp + DS-channel + WPA-IE + trailing truncated IE parsing */
    {
        uint8_t probe_frame[24u + 12u + 6u + 3u + 8u + 3u];
        size_t  off = 36u;
        memset(probe_frame, 0, sizeof(probe_frame));
        magiwifi_wr16_le(probe_frame + 0u, 0x0050u); /* ProbeResp (subtype 5) */
        memcpy(probe_frame + 16u, bssid, 6u);
        /* SSID "Wifi" */
        probe_frame[off++] = 0u;
        probe_frame[off++] = 4u;
        memcpy(probe_frame + off, "Wifi", 4u);
        off += 4u;
        /* DS Parameter Set (ID 3, len 1, ch 11) */
        probe_frame[off++] = 3u;
        probe_frame[off++] = 1u;
        probe_frame[off++] = 11u;
        /* WPA1 Vendor IE (ID 221, len 6, OUI 00:50:F2:01 + version) */
        probe_frame[off++] = 221u;
        probe_frame[off++] = 6u;
        probe_frame[off++] = 0x00u;
        probe_frame[off++] = 0x50u;
        probe_frame[off++] = 0xF2u;
        probe_frame[off++] = 0x01u;
        probe_frame[off++] = 0x01u;
        probe_frame[off++] = 0x00u;
        /* Truncated trailing IE (claims len 20 with only 1 byte remaining) */
        probe_frame[off++] = 221u;
        probe_frame[off++] = 20u;
        probe_frame[off++] = 0xAAu;
        assert(off == sizeof(probe_frame));

        assert(magiwifi_parse_beacon_frame(probe_frame, sizeof(probe_frame), &info));
        assert(info.is_probe_resp);
        assert(info.ssid_len == 4u && memcmp(info.ssid, "Wifi", 4u) == 0);
        assert(info.has_ds_channel && info.ds_channel == 11u);
        assert(info.wpa_ie != NULL && info.wpa_ie_len == 8u);
        assert(info.rsn_ie == NULL);

        /* Verify ProbeResp emits MAGI_WDI_TLV_PROBE_RESPONSE_FRAME */
        magiwifi_tlv_writer_init(&w, tlv_buf, sizeof(tlv_buf));
        assert(magiwifi_build_wdi_bss_entry_tlv(&w, &info, info.ds_channel, SKW_BAND_2G, -62, 1234ULL));
        assert(magiwifi_tlv_find(tlv_buf, w.len, MAGI_WDI_TLV_BSS_ENTRY, &outer));
        assert(magiwifi_tlv_find(outer.value, outer.length, MAGI_WDI_TLV_PROBE_RESPONSE_FRAME, &inner));
        assert(inner.length == info.body_len);
    }

    /* L5: Reject non-beacon frames (AssocResp, Auth, Data) and accept hidden SSID (ssid_len == 0) */
    {
        uint8_t non_beacon[48];
        memset(non_beacon, 0, sizeof(non_beacon));
        magiwifi_wr16_le(non_beacon, 0x0010u); /* AssocResp (ftype=0, subtype=1) */
        assert(!magiwifi_parse_beacon_frame(non_beacon, sizeof(non_beacon), &info));
        magiwifi_wr16_le(non_beacon, 0x00B0u); /* Auth (ftype=0, subtype=0xB) */
        assert(!magiwifi_parse_beacon_frame(non_beacon, sizeof(non_beacon), &info));
        magiwifi_wr16_le(non_beacon, 0x0008u); /* Data frame (ftype=2) */
        assert(!magiwifi_parse_beacon_frame(non_beacon, sizeof(non_beacon), &info));

        /* Hidden SSID beacon (SSID IE with length 0) */
        uint8_t hidden_beacon[24u + 12u + 2u + 3u];
        memset(hidden_beacon, 0, sizeof(hidden_beacon));
        magiwifi_wr16_le(hidden_beacon, 0x0080u); /* Beacon */
        memcpy(hidden_beacon + 16u, bssid, 6u);
        hidden_beacon[36u] = 0u; /* SSID IE */
        hidden_beacon[37u] = 0u; /* len 0 = hidden */
        hidden_beacon[38u] = 3u; /* DS Parameter Set */
        hidden_beacon[39u] = 1u;
        hidden_beacon[40u] = 6u;
        assert(magiwifi_parse_beacon_frame(hidden_beacon, sizeof(hidden_beacon), &info));
        assert(!info.is_probe_resp && info.ssid_len == 0u && info.has_ds_channel && info.ds_channel == 6u);
    }

    /* M5: Beacon body > 1024 bytes clamped strictly on last complete IE boundary */
    {
        uint8_t big_body[1100];
        size_t  pos = 12u;
        memset(big_body, 0, sizeof(big_body));
        /* Add 10 IEs of 100 bytes each (total = 12 + 1000 = 1012 bytes) */
        while (pos + 100u <= 1012u) {
            big_body[pos]      = 221u;
            big_body[pos + 1u] = 98u;
            pos += 100u;
        }
        assert(pos == 1012u);
        /* Add final 50-byte IE spanning 1012..1062 (straddles 1024!) */
        big_body[pos]      = 221u;
        big_body[pos + 1u] = 48u;
        pos += 50u;
        assert(magiwifi_clamp_beacon_body_ie_boundary(big_body, pos, 1024u) == 1012u);
        assert(magiwifi_clamp_beacon_body_ie_boundary(big_body, 1012u, 1024u) == 1012u);
        assert(magiwifi_clamp_beacon_body_ie_boundary(big_body, 12u, 1024u) == 12u);
    }

    /* L3: magiwifi_derive_wdi_phy_type across HE, VHT, HT, OFDM, ERP, HRDSSS */
    {
        const uint8_t he_ies[]    = { 45u, 2u, 0u, 0u, 255u, 2u, 35u, 0u };
        const uint8_t vht_ies[]   = { 45u, 2u, 0u, 0u, 191u, 2u, 0u, 0u };
        const uint8_t ht_ies[]    = { 45u, 2u, 0u, 0u };
        const uint8_t erp_ie[]    = { 42u, 1u, 0u };
        const uint8_t erp_rates[] = { 1u, 4u, 0x82u, 0x84u, 0x8Bu, 0x30u }; /* 24 Mbps -> ERP */
        const uint8_t b_rates[]   = { 1u, 4u, 0x82u, 0x84u, 0x8Bu, 0x96u }; /* max 11 Mbps -> HRDSSS */

        assert(magiwifi_derive_wdi_phy_type(he_ies, sizeof(he_ies), SKW_BAND_5G) == 10u);
        assert(magiwifi_derive_wdi_phy_type(he_ies, sizeof(he_ies), SKW_BAND_2G) == 10u);
        assert(magiwifi_derive_wdi_phy_type(vht_ies, sizeof(vht_ies), SKW_BAND_5G) == 8u);
        assert(magiwifi_derive_wdi_phy_type(vht_ies, sizeof(vht_ies), SKW_BAND_2G) == 7u); /* 2.4G caps VHT to HT */
        assert(magiwifi_derive_wdi_phy_type(ht_ies, sizeof(ht_ies), SKW_BAND_2G) == 7u);
        assert(magiwifi_derive_wdi_phy_type(ht_ies, sizeof(ht_ies), SKW_BAND_5G) == 7u);
        assert(magiwifi_derive_wdi_phy_type(b_rates, sizeof(b_rates), SKW_BAND_5G) == 4u);  /* 11a OFDM */
        assert(magiwifi_derive_wdi_phy_type(erp_ie, sizeof(erp_ie), SKW_BAND_2G) == 6u);    /* 11g ERP */
        assert(magiwifi_derive_wdi_phy_type(erp_rates, sizeof(erp_rates), SKW_BAND_2G) == 6u);
        assert(magiwifi_derive_wdi_phy_type(b_rates, sizeof(b_rates), SKW_BAND_2G) == 5u);  /* 11b HRDSSS */
        assert(magiwifi_derive_wdi_phy_type(NULL, 0u, SKW_BAND_5G) == 4u);
        assert(magiwifi_derive_wdi_phy_type(NULL, 0u, SKW_BAND_2G) == 5u);
    }
}

static void test_tx_rx_data_descriptors(void)
{
    uint8_t eth[64];
    uint8_t wrapped[128];
    skw_tx_desc_meta_t meta;

    memset(eth, 0xAB, sizeof(eth));
    eth[0] = 0x00u; /* unicast */
    eth[12] = 0x08u;
    eth[13] = 0x00u; /* IPv4 */

    memset(&meta, 0, sizeof(meta));
    meta.inst_id  = 0u;
    meta.lmac_id  = 1u;
    meta.peer_idx = 3u;
    meta.tid      = 0u;
    meta.fix_rate = false;

    size_t wlen = skw_tx_wrap_eth_frame(wrapped, sizeof(wrapped), &meta, eth, sizeof(eth));
    assert(wlen == SKW_TX_DESC_BYTES + sizeof(eth));
    uint32_t word0 = magiwifi_rd32_le(wrapped);
    assert(((word0 >> 8) & 0x1Fu) == 3u);
    assert(((word0 >> 14) & 1u) == 0u);
    assert(((word0 >> 15) & 1u) == 0u);
    assert(((word0 >> 16) & 0x0FFFu) == sizeof(eth));
    assert(((word0 >> 28) & 0x03u) == 1u);
    assert(wrapped[4] == 0x08u && wrapped[5] == 0x00u);
    assert(wrapped[6] == 0x00u && wrapped[7] == 0x00u);
    assert(memcmp(wrapped + SKW_TX_DESC_BYTES, eth, sizeof(eth)) == 0);

    /* H1 / L12: TX descriptor encry_dis (word0 bit 14) set/clear + combined with fix_rate */
    {
        uint8_t eapol[64];
        memset(eapol, 0x33, sizeof(eapol));
        eapol[0]  = 0x00u; /* unicast */
        eapol[12] = 0x88u;
        eapol[13] = 0x8Eu; /* IEEE 802.1X EAPOL */

        meta.encry_dis = true;
        meta.fix_rate  = false;
        wlen = skw_tx_wrap_eth_frame(wrapped, sizeof(wrapped), &meta, eapol, sizeof(eapol));
        assert(wlen == SKW_TX_DESC_BYTES + sizeof(eapol));
        word0 = magiwifi_rd32_le(wrapped);
        assert(((word0 >> 8) & 0x1Fu) == 3u);
        assert(((word0 >> 14) & 1u) == 1u);
        assert(((word0 >> 15) & 1u) == 0u);
        assert(((word0 >> 16) & 0x0FFFu) == sizeof(eapol));
        assert(wrapped[4] == 0x88u && wrapped[5] == 0x8Eu);

        meta.encry_dis = true;
        meta.fix_rate  = true;
        wlen = skw_tx_wrap_eth_frame(wrapped, sizeof(wrapped), &meta, eapol, sizeof(eapol));
        assert(wlen == SKW_TX_DESC_BYTES + sizeof(eapol));
        word0 = magiwifi_rd32_le(wrapped);
        assert(((word0 >> 8) & 0x1Fu) == 3u);
        assert(((word0 >> 14) & 1u) == 1u);
        assert(((word0 >> 15) & 1u) == 1u);
        assert(((word0 >> 16) & 0x0FFFu) == sizeof(eapol));

        meta.encry_dis = false;
        meta.fix_rate  = false;
    }

    /* H1 / L5: STA multicast/broadcast peer_idx selection & fix_rate (bit 15 = ARP only) */
    {
        uint8_t bcast_dhcp[64];
        uint8_t bcast_arp[64];
        memset(bcast_dhcp, 0xFF, 6u);
        memset(bcast_dhcp + 6u, 0x22, sizeof(bcast_dhcp) - 6u);
        bcast_dhcp[12] = 0x08u;
        bcast_dhcp[13] = 0x00u; /* IPv4 broadcast (DHCP Discover) */

        memcpy(bcast_arp, bcast_dhcp, sizeof(bcast_arp));
        bcast_arp[12] = 0x08u;
        bcast_arp[13] = 0x06u; /* ARP Request */

        assert(skw_sta_tx_peer_idx(3u, 7u, eth, sizeof(eth)) == 3u);
        assert(skw_sta_tx_peer_idx(3u, 7u, bcast_dhcp, sizeof(bcast_dhcp)) == 7u);
        assert(skw_sta_tx_peer_idx(3u, 0xFFu, bcast_dhcp, sizeof(bcast_dhcp)) == 3u);
        assert(!skw_sta_tx_needs_fix_rate(eth, sizeof(eth)));
        assert(!skw_sta_tx_needs_fix_rate(bcast_dhcp, sizeof(bcast_dhcp)));
        assert(skw_sta_tx_needs_fix_rate(bcast_arp, sizeof(bcast_arp)));

        /* Verify skw_tx_wrap_eth_frame keeps bit 15 clear on multicast DA when fix_rate == false */
        meta.peer_idx = skw_sta_tx_peer_idx(3u, 7u, bcast_dhcp, sizeof(bcast_dhcp));
        meta.fix_rate = skw_sta_tx_needs_fix_rate(bcast_dhcp, sizeof(bcast_dhcp));
        wlen = skw_tx_wrap_eth_frame(wrapped, sizeof(wrapped), &meta, bcast_dhcp, sizeof(bcast_dhcp));
        assert(wlen == SKW_TX_DESC_BYTES + sizeof(bcast_dhcp));
        word0 = magiwifi_rd32_le(wrapped);
        assert(((word0 >> 8) & 0x1Fu) == 7u);
        assert(((word0 >> 15) & 1u) == 0u);

        /* Verify bit 15 is set for ARP when fix_rate == true */
        meta.peer_idx = skw_sta_tx_peer_idx(3u, 7u, bcast_arp, sizeof(bcast_arp));
        meta.fix_rate = skw_sta_tx_needs_fix_rate(bcast_arp, sizeof(bcast_arp));
        wlen = skw_tx_wrap_eth_frame(wrapped, sizeof(wrapped), &meta, bcast_arp, sizeof(bcast_arp));
        assert(wlen == SKW_TX_DESC_BYTES + sizeof(bcast_arp));
        word0 = magiwifi_rd32_le(wrapped);
        assert(((word0 >> 8) & 0x1Fu) == 7u);
        assert(((word0 >> 15) & 1u) == 1u);
        assert(wrapped[4] == 0x08u && wrapped[5] == 0x06u);

        meta.peer_idx = 3u;
        meta.fix_rate = false;
    }

    /* Reject undersized Ethernet frame */
    assert(skw_tx_wrap_eth_frame(wrapped, sizeof(wrapped), &meta, eth, 13u) == 0u);

    /* Valid RX data descriptor (20B skw_rx_desc + 4B pad -> raw_off = 52 + 24 = 76) */
    uint8_t rx_pkt[24u + sizeof(eth)];
    memset(rx_pkt, 0, sizeof(rx_pkt));
    magiwifi_wr16_le(rx_pkt + 2u, (uint16_t)(sizeof(eth) - 6u));
    rx_pkt[4u]    = SKW_RX_ETH_FLAG_MASK;
    rx_pkt[0x12u] = (uint8_t)(SKW_RX_SRAM_OFFSET_BYTES + 24u);
    memcpy(rx_pkt + 24u, eth, sizeof(eth));

    const uint8_t * out_eth = NULL;
    size_t          out_len = 0u;
    assert(skw_rx_unwrap_eth_frame(rx_pkt, sizeof(rx_pkt), &out_eth, &out_len) == SKW_RX_UNWRAP_OK);
    assert(out_eth == rx_pkt + 24u && out_len == sizeof(eth));

    /* Credit/special frame filtering (buf[4] & 0x80) */
    rx_pkt[4u] |= SKW_RX_CREDIT_FLAG_MASK;
    assert(skw_rx_unwrap_eth_frame(rx_pkt, sizeof(rx_pkt), &out_eth, &out_len) == SKW_RX_UNWRAP_CREDIT_OR_SPECIAL);

    /* SWT6621S snap_match == 0 (rx_buf[4] == 0x00) must still deliver valid Ethernet/EAPOL MSDUs */
    rx_pkt[4u] = 0x00u;
    assert(skw_rx_unwrap_eth_frame(rx_pkt, sizeof(rx_pkt), &out_eth, &out_len) == SKW_RX_UNWRAP_OK);
    assert(out_eth == rx_pkt + 24u && out_len == sizeof(eth));

    /* Control-plane TX routing (SKW_CMD_TX_DATA_FRAME 0x0F over Port 6): EAPOL + DHCP */
    {
        uint8_t eapol[64];
        uint8_t cmd_frame[128];
        memset(eapol, 0, sizeof(eapol));
        eapol[12] = 0x88u;
        eapol[13] = 0x8Eu;
        assert(skw_tx_needs_cmd_channel(eapol, sizeof(eapol)));
        assert(!skw_tx_needs_cmd_channel(eth, sizeof(eth)));
        size_t clen = skw_encode_tx_data_frame(cmd_frame, sizeof(cmd_frame), 0u, 77u, &meta, eapol, sizeof(eapol));
        assert(clen == SKW_MSG_HDR_BYTES + SKW_TX_DESC_BYTES + sizeof(eapol));
        assert(cmd_frame[1] == SKW_CMD_TX_DATA_FRAME);
        assert(magiwifi_rd16_le(cmd_frame + 2u) == 77u);
        assert(magiwifi_rd16_le(cmd_frame + 4u) == (uint16_t)clen);
        assert(cmd_frame[SKW_MSG_HDR_BYTES + 4u] == 0x88u && cmd_frame[SKW_MSG_HDR_BYTES + 5u] == 0x8Eu);

        /* WAPI (0x88B4), TDLS (0x890D), 802.3 (<0x0600) -> Port 6 */
        eapol[12] = 0x88u; eapol[13] = 0xB4u;
        assert(skw_tx_needs_cmd_channel(eapol, sizeof(eapol)));
        eapol[12] = 0x89u; eapol[13] = 0x0Du;
        assert(skw_tx_needs_cmd_channel(eapol, sizeof(eapol)));
        eapol[12] = 0x00u; eapol[13] = 0x40u;
        assert(skw_tx_needs_cmd_channel(eapol, sizeof(eapol)));

        /* IPv4 DHCP (UDP 67/68), non-first IPv4 fragment negative, bad IHL negative */
        uint8_t dhcp4[14 + 20 + 8];
        memset(dhcp4, 0, sizeof(dhcp4));
        dhcp4[12] = 0x08u; dhcp4[13] = 0x00u;
        dhcp4[14] = 0x45u; dhcp4[23] = 17u; /* IPv4 IHL=20, proto=UDP */
        dhcp4[34] = 0x00u; dhcp4[35] = 68u; /* sport=68 */
        dhcp4[36] = 0x00u; dhcp4[37] = 67u; /* dport=67 */
        assert(skw_tx_needs_cmd_channel(dhcp4, sizeof(dhcp4)));
        dhcp4[21] = 0x01u; /* non-zero fragment offset must NOT route over Port 6 */
        assert(!skw_tx_needs_cmd_channel(dhcp4, sizeof(dhcp4)));
        dhcp4[21] = 0x00u; dhcp4[14] = 0x44u; /* bad IHL=16 (<20) */
        assert(!skw_tx_needs_cmd_channel(dhcp4, sizeof(dhcp4)));

        /* IPv6 DHCPv6 (UDP 546/547) */
        uint8_t dhcp6[14 + 40 + 8];
        memset(dhcp6, 0, sizeof(dhcp6));
        dhcp6[12] = 0x86u; dhcp6[13] = 0xDDu;
        dhcp6[14] = 0x60u; dhcp6[20] = 17u; /* IPv6 next=UDP */
        dhcp6[54] = 0x02u; dhcp6[55] = 0x22u; /* sport=546 */
        dhcp6[56] = 0x02u; dhcp6[57] = 0x23u; /* dport=547 */
        assert(skw_tx_needs_cmd_channel(dhcp6, sizeof(dhcp6)));
        dhcp6[55] = 0x00u; dhcp6[57] = 0x00u;
        assert(!skw_tx_needs_cmd_channel(dhcp6, sizeof(dhcp6)));

        /* Error and max-MTU (1494B -> 1510B <= 1528B) checks for skw_encode_tx_data_frame */
        assert(skw_encode_tx_data_frame(cmd_frame, SKW_MSG_HDR_BYTES, 0u, 1u, &meta, eapol, sizeof(eapol)) == 0u);
        assert(skw_encode_tx_data_frame(NULL, sizeof(cmd_frame), 0u, 1u, &meta, eapol, sizeof(eapol)) == 0u);
        uint8_t max_eth[SKW_ETH_MAX_FRAME_BYTES];
        uint8_t max_cmd[SKW_MSG_HDR_BYTES + SKW_TX_DESC_BYTES + SKW_ETH_MAX_FRAME_BYTES];
        memset(max_eth, 0xA5, sizeof(max_eth));
        max_eth[12] = 0x88u; max_eth[13] = 0x8Eu;
        assert(skw_encode_tx_data_frame(max_cmd, sizeof(max_cmd), 0u, 99u, &meta, max_eth, sizeof(max_eth)) == sizeof(max_cmd));
    }

    /* Overflow / out-of-bounds rejection */
    rx_pkt[4u] = SKW_RX_ETH_FLAG_MASK;
    magiwifi_wr16_le(rx_pkt + 2u, 1500u);
    assert(skw_rx_unwrap_eth_frame(rx_pkt, sizeof(rx_pkt), &out_eth, &out_len) == SKW_RX_UNWRAP_INVALID);

    /* Invalid raw_off < 52 + 20 rejection */
    magiwifi_wr16_le(rx_pkt + 2u, (uint16_t)(sizeof(eth) - 6u));
    rx_pkt[0x12u] = 40u;
    assert(skw_rx_unwrap_eth_frame(rx_pkt, sizeof(rx_pkt), &out_eth, &out_len) == SKW_RX_UNWRAP_INVALID);

    /* C3 / M9: Full-MTU (1494B) TX and RX (msdu_offset=24 and 34) fit within MAGI_SDIO_MAX_PACKET_BYTES (1528) */
    {
        uint8_t full_eth[SKW_ETH_MAX_FRAME_BYTES];
        uint8_t full_tx[MAGI_SDIO_MAX_PACKET_BYTES];
        uint8_t full_rx[MAGI_SDIO_MAX_PACKET_BYTES];

        assert(SKW_ETH_MTU_BYTES == 1480u);
        assert(SKW_ETH_MAX_FRAME_BYTES == 1494u);
        memset(full_eth, 0x55, sizeof(full_eth));
        full_eth[0]  = 0x02u;
        full_eth[12] = 0x08u;
        full_eth[13] = 0x00u;

        /* TX: 8B desc + 1494B eth = 1502B <= 1528B */
        size_t full_tx_len = skw_tx_wrap_eth_frame(full_tx, sizeof(full_tx), &meta, full_eth, sizeof(full_eth));
        assert(full_tx_len == SKW_TX_DESC_BYTES + SKW_ETH_MAX_FRAME_BYTES);
        assert(full_tx_len <= MAGI_SDIO_MAX_PACKET_BYTES);

        /* Reject oversized Ethernet frame (> 1494B) */
        assert(skw_tx_wrap_eth_frame(full_tx, sizeof(full_tx), &meta, full_eth, SKW_ETH_MAX_FRAME_BYTES + 1u) == 0u);

        /* RX with msdu_offset = 24: 24 + 1494 = 1518B <= 1528B */
        memset(full_rx, 0, sizeof(full_rx));
        magiwifi_wr16_le(full_rx + 2u, (uint16_t)(SKW_ETH_MAX_FRAME_BYTES - 6u));
        full_rx[4u]    = SKW_RX_ETH_FLAG_MASK;
        full_rx[0x12u] = (uint8_t)(SKW_RX_SRAM_OFFSET_BYTES + 24u);
        memcpy(full_rx + 24u, full_eth, sizeof(full_eth));
        assert(skw_rx_unwrap_eth_frame(full_rx, 24u + sizeof(full_eth), &out_eth, &out_len) == SKW_RX_UNWRAP_OK);
        assert(out_eth == full_rx + 24u && out_len == SKW_ETH_MAX_FRAME_BYTES);

        /* RX with max msdu_offset = 34: 34 + 1494 = 1528B == MAGI_SDIO_MAX_PACKET_BYTES */
        memset(full_rx, 0, sizeof(full_rx));
        magiwifi_wr16_le(full_rx + 2u, (uint16_t)(SKW_ETH_MAX_FRAME_BYTES - 6u));
        full_rx[4u]    = SKW_RX_ETH_FLAG_MASK;
        full_rx[0x12u] = (uint8_t)(SKW_RX_SRAM_OFFSET_BYTES + 34u);
        memcpy(full_rx + 34u, full_eth, sizeof(full_eth));
        assert(skw_rx_unwrap_eth_frame(full_rx, sizeof(full_rx), &out_eth, &out_len) == SKW_RX_UNWRAP_OK);
        assert(out_eth == full_rx + 34u && out_len == SKW_ETH_MAX_FRAME_BYTES);
    }
}

int main(void)
{
    test_wdi_tlv_codec();
    test_skw_cmd_encoders_and_ack_parser();
    test_security_ie_and_assoc_req_builder();
    test_wdi_scan_channels_and_sec_intersection();
    test_rssi_and_mac_edge_cases();
    test_scan_report_and_beacon_tlv();
    test_tx_rx_data_descriptors();

    printf("magiwifi_test: PASS\n");
    return 0;
}
