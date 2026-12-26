/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room SeekWave SWT6621S SDIO Wi-Fi 6 wire protocol encoders/decoders,
 * WDI TLV reader/writer, 802.11 Beacon/ProbeResp parser, and TX/RX data
 * descriptor framing (pure C11, host unit-testable).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* SeekWave SWT6621S logical SDIO ports for Wi-Fi. */
#define SKW_PORT_WIFI_CMD           6u
#define SKW_PORT_WIFI_DATA0         7u
#define SKW_PORT_WIFI_DATA1         8u

/* SeekWave control message framing sizes. */
#define SKW_MSG_HDR_BYTES           8u
#define SKW_CMD_RX_CP_PREFIX_BYTES  12u
#define SKW_ACK_STATUS_BYTES        2u
#define SKW_ACK_HDR_BYTES           (SKW_MSG_HDR_BYTES + SKW_ACK_STATUS_BYTES)

/* SeekWave data descriptor framing sizes. */
#define SKW_TX_DESC_BYTES           8u
#define SKW_RX_DESC_MIN_BYTES       20u
#define SKW_RX_SRAM_OFFSET_BYTES    52u
#define SKW_RX_CREDIT_FLAG_MASK     0x80u
#define SKW_RX_ETH_FLAG_MASK        0x04u
#define SKW_ETH_HDR_BYTES           14u
#define SKW_ETH_MTU_BYTES           1480u
/* 14B Ethernet header + 1480B MTU = 1494B: fits both TX (8 + 1494 <= 1528) and RX (<=34 + 1494 <= 1528). */
#define SKW_ETH_MAX_FRAME_BYTES     1494u

/* SeekWave skw_msg message types (upper nibble of byte 0). */
#define SKW_MSG_TYPE_CMD            0u
#define SKW_MSG_TYPE_CMD_ACK        1u
#define SKW_MSG_TYPE_EVENT          2u
#define SKW_MSG_TYPE_EVENT_LOCAL    3u

/* SeekWave firmware command IDs. */
#define SKW_CMD_GET_INFO            0x01u
#define SKW_CMD_SYN_VERSION         0x02u
#define SKW_CMD_OPEN_DEV            0x03u
#define SKW_CMD_CLOSE_DEV           0x04u
#define SKW_CMD_START_SCAN          0x05u
#define SKW_CMD_STOP_SCAN           0x06u
#define SKW_CMD_JOIN                0x09u
#define SKW_CMD_AUTH                0x0Au
#define SKW_CMD_ASSOC               0x0Bu
#define SKW_CMD_ADD_KEY             0x0Cu
#define SKW_CMD_DEL_KEY             0x0Du
#define SKW_CMD_TX_DATA_FRAME       0x0Fu
#define SKW_CMD_DISCONNECT          0x11u

/* SeekWave firmware event IDs. */
#define SKW_EVT_NORMAL_SCAN_CMPL    0x00u
#define SKW_EVT_DISCONNECT          0x02u
#define SKW_EVT_RX_MGMT             0x04u
#define SKW_EVT_SCAN_REPORT         0x0Bu
#define SKW_EVT_CREDIT_UPDATE       0x10u

/* SeekWave open_dev interface modes. */
#define SKW_DEV_MODE_STA            0x0001u
#define SKW_DEV_MODE_AP             0x0002u

/* SeekWave band identifiers. */
#define SKW_BAND_2G                 0u
#define SKW_BAND_5G                 1u
#define SKW_BAND_6G                 2u

/* SeekWave channel bandwidth identifiers. */
#define SKW_BW_20MHZ                0u
#define SKW_BW_40MHZ                1u
#define SKW_BW_80MHZ                2u
#define SKW_BW_80P80MHZ             3u
#define SKW_BW_160MHZ               4u

/* SeekWave scan channel flags. */
#define SKW_SCAN_CH_FLAG_PASSIVE    0x80u

/* SeekWave authentication algorithm IDs (CMD_AUTH). */
#define SKW_AUTH_ALGO_OPEN          0u
#define SKW_AUTH_ALGO_SHARED        1u
#define SKW_AUTH_ALGO_FT            2u
#define SKW_AUTH_ALGO_SAE           3u

/* SeekWave cipher type IDs (CMD_ADD_KEY / CMD_DEL_KEY). */
#define SKW_CIPHER_NONE             0u
#define SKW_CIPHER_WEP40            1u
#define SKW_CIPHER_WEP104           2u
#define SKW_CIPHER_TKIP             3u
#define SKW_CIPHER_SMS4             4u
#define SKW_CIPHER_CCMP             8u
#define SKW_CIPHER_CCMP_256         9u
#define SKW_CIPHER_GCMP             10u
#define SKW_CIPHER_GCMP_256         11u
#define SKW_CIPHER_BIP_CMAC_128     12u
#define SKW_CIPHER_BIP_CMAC_256     13u
#define SKW_CIPHER_BIP_GMAC_128     14u
#define SKW_CIPHER_BIP_GMAC_256     15u

/* SeekWave key type IDs (CMD_ADD_KEY / CMD_DEL_KEY). */
#define SKW_KEY_TYPE_PTK            0u
#define SKW_KEY_TYPE_GTK            1u
#define SKW_KEY_TYPE_IGTK           2u
#define SKW_KEY_TYPE_BIGTK          3u

/* SeekWave payload header sizes. */
#define SKW_OPEN_DEV_PAYLOAD_BYTES      10u
#define SKW_GET_INFO_PAYLOAD_BYTES      8u
#define SKW_GET_INFO_ACK_MAC_OFFSET     0x40u
#define SKW_GET_INFO_ACK_MIN_BYTES      (SKW_GET_INFO_ACK_MAC_OFFSET + 6u)
#define SKW_SCAN_HDR_BYTES              32u
#define SKW_SCAN_CH_ENTRY_BYTES         3u
#define SKW_SCAN_SSID_ENTRY_BYTES       33u
#define SKW_JOIN_HDR_BYTES              25u
#define SKW_JOIN_ACK_BYTES              4u
#define SKW_AUTH_HDR_BYTES              14u
#define SKW_ASSOC_HDR_BYTES             54u
#define SKW_KEY_PAYLOAD_BYTES           48u
#define SKW_DISCONNECT_PAYLOAD_BYTES    8u
#define SKW_SCAN_REPORT_HDR_BYTES       8u
#define SKW_RX_MGMT_HDR_BYTES           8u
#define SKW_DISCONNECT_EVT_BYTES        8u

/* WDI TLV header size and common TLV type IDs (mirrors dot11wificxtypes.hpp). */
#define MAGI_WDI_TLV_HDR_BYTES                      4u
#define MAGI_WDI_TLV_STATUS                         0x0001u
#define MAGI_WDI_TLV_BSSID                          0x0002u
#define MAGI_WDI_TLV_SSID_LIST                      0x0003u
#define MAGI_WDI_TLV_CHANNEL_LIST                   0x0004u
#define MAGI_WDI_TLV_VENDOR_SPECIFIC_IE             0x0005u
#define MAGI_WDI_TLV_SCAN_MODE                      0x0006u
#define MAGI_WDI_TLV_BSS_ENTRY                      0x0008u
#define MAGI_WDI_TLV_PROBE_RESPONSE_FRAME           0x0009u
#define MAGI_WDI_TLV_BEACON_FRAME                   0x000Au
#define MAGI_WDI_TLV_BSS_ENTRY_SIGNAL_INFO          0x000Bu
#define MAGI_WDI_TLV_PHY_TYPE_LIST                  0x0019u
#define MAGI_WDI_TLV_CREATE_PORT_PARAMETERS         0x0028u
#define MAGI_WDI_TLV_PORT_ATTRIBUTES                0x0029u
#define MAGI_WDI_TLV_CANCEL_PARAMETERS              0x002Bu
#define MAGI_WDI_TLV_BAND_CHANNEL                   0x002Cu
#define MAGI_WDI_TLV_ASSOCIATION_RESULT_PARAMETERS  0x002Du
#define MAGI_WDI_TLV_ASSOCIATION_REQUEST_FRAME      0x002Eu
#define MAGI_WDI_TLV_ASSOCIATION_RESPONSE_FRAME     0x002Fu
#define MAGI_WDI_TLV_BEACON_PROBE_RESPONSE          0x0030u
#define MAGI_WDI_TLV_CONNECT_PARAMETERS             0x0033u
#define MAGI_WDI_TLV_CONNECT_BSS_ENTRY              0x0034u
#define MAGI_WDI_TLV_ASSOCIATION_RESULT             0x0035u
#define MAGI_WDI_TLV_DISCONNECT_PARAMETERS          0x0036u
#define MAGI_WDI_TLV_BANDID                         0x0039u
#define MAGI_WDI_TLV_BSS_ENTRY_CHANNEL_INFO         0x003Au
#define MAGI_WDI_TLV_SSID                           0x003Bu
#define MAGI_WDI_TLV_AUTH_ALGO_LIST                 0x003Cu
#define MAGI_WDI_TLV_MULTICAST_CIPHER_ALGO_LIST     0x003Du
#define MAGI_WDI_TLV_UNICAST_CIPHER_ALGO_LIST       0x003Eu
#define MAGI_WDI_TLV_CONNECTION_SETTINGS            0x003Fu
#define MAGI_WDI_TLV_EXTRA_ASSOC_REQUEST_IES        0x0040u
#define MAGI_WDI_TLV_CHANNEL_INFO_LIST              0x0041u
#define MAGI_WDI_TLV_PRIVACY_EXEMPTION_ENTRY        0x0048u
#define MAGI_WDI_TLV_CIPHER_KEY_TKIP_KEY            0x0049u
#define MAGI_WDI_TLV_CIPHER_KEY_TKIP_MIC            0x004Au
#define MAGI_WDI_TLV_CIPHER_KEY_TKIP_INFO           0x004Bu
#define MAGI_WDI_TLV_PEER_MAC_ADDRESS               0x004Cu
#define MAGI_WDI_TLV_CIPHER_KEY_ID                  0x004Du
#define MAGI_WDI_TLV_CIPHER_KEY_TYPE_INFO           0x004Eu
#define MAGI_WDI_TLV_CIPHER_KEY_RSC                 0x004Fu
#define MAGI_WDI_TLV_CIPHER_KEY_CCMP_KEY            0x0050u
#define MAGI_WDI_TLV_CIPHER_KEY_BIP_KEY             0x0051u
#define MAGI_WDI_TLV_SET_CIPHER_KEY_INFO            0x0052u
#define MAGI_WDI_TLV_DELETE_CIPHER_KEY_INFO         0x0053u
#define MAGI_WDI_TLV_CIPHER_KEY_WEP_KEY             0x0058u
#define MAGI_WDI_TLV_PMKID                          0x009Fu
#define MAGI_WDI_TLV_RADIO_STATE_PARAMETERS         0x00A0u
#define MAGI_WDI_TLV_RADIO_STATE                    0x00A1u
#define MAGI_WDI_TLV_BSS_ENTRY_AGE_INFO             0x00BAu
#define MAGI_WDI_TLV_DISASSOC_IND_PARAMETERS        0x00BCu
#define MAGI_WDI_TLV_CREATE_PORT_MAC_ADDRESS        0x00D9u
#define MAGI_WDI_TLV_AUTHENTICATION_RESPONSE_FRAME  0x0124u
#define MAGI_WDI_TLV_CIPHER_KEY_GCMP_KEY            0x012Fu
#define MAGI_WDI_TLV_CIPHER_KEY_GCMP_256_KEY        0x0164u
#define MAGI_WDI_TLV_CIPHER_KEY_BIP_GMAC_256_KEY    0x0165u
#define MAGI_WDI_TLV_BAND_CHANNEL_LIST              0x016Eu

/* Little-endian unaligned helpers. */
uint16_t magiwifi_rd16_le(const uint8_t * p);
uint32_t magiwifi_rd32_le(const uint8_t * p);
uint64_t magiwifi_rd64_le(const uint8_t * p);
void     magiwifi_wr16_le(uint8_t * p, uint16_t v);
void     magiwifi_wr32_le(uint8_t * p, uint32_t v);
void     magiwifi_wr64_le(uint8_t * p, uint64_t v);

/* ==================== WDI TLV Reader & Writer ==================== */

typedef struct magiwifi_tlv_view {
    uint16_t        type;
    uint16_t        length;
    const uint8_t * value;
} magiwifi_tlv_view_t;

typedef struct magiwifi_tlv_reader {
    const uint8_t * base;
    size_t          total_len;
    size_t          offset;
} magiwifi_tlv_reader_t;

typedef struct magiwifi_tlv_writer {
    uint8_t * buf;
    size_t    cap;
    size_t    len;
    bool      overflowed;
} magiwifi_tlv_writer_t;

void magiwifi_tlv_reader_init(magiwifi_tlv_reader_t * r, const uint8_t * buf, size_t len);
bool magiwifi_tlv_next(magiwifi_tlv_reader_t * r, magiwifi_tlv_view_t * out_tlv);
bool magiwifi_tlv_find(const uint8_t * buf, size_t len, uint16_t target_type, magiwifi_tlv_view_t * out_tlv);

void magiwifi_tlv_writer_init(magiwifi_tlv_writer_t * w, uint8_t * buf, size_t cap);
bool magiwifi_tlv_put_raw(magiwifi_tlv_writer_t * w, uint16_t type, const void * data, uint16_t len);
bool magiwifi_tlv_put_u8(magiwifi_tlv_writer_t * w, uint16_t type, uint8_t v);
bool magiwifi_tlv_put_u16(magiwifi_tlv_writer_t * w, uint16_t type, uint16_t v);
bool magiwifi_tlv_put_u32(magiwifi_tlv_writer_t * w, uint16_t type, uint32_t v);
bool magiwifi_tlv_begin_container(magiwifi_tlv_writer_t * w, uint16_t type, size_t * out_hdr_offset);
bool magiwifi_tlv_end_container(magiwifi_tlv_writer_t * w, size_t hdr_offset);

/* ==================== SeekWave skw_msg Structures ==================== */

typedef struct skw_msg_parsed {
    uint8_t         inst_id;
    uint8_t         msg_type;
    uint8_t         id;
    uint16_t        seq;
    uint16_t        total_len;
    uint16_t        ack_status;
    const uint8_t * payload;
    uint16_t        payload_len;
} skw_msg_parsed_t;

typedef struct skw_scan_channel {
    uint8_t channel;
    uint8_t band;
    uint8_t flags;
} skw_scan_channel_t;

typedef struct skw_scan_ssid {
    uint8_t ssid[32];
    uint8_t ssid_len;
} skw_scan_ssid_t;

typedef struct skw_join_params {
    uint8_t         channel;
    uint8_t         center_chn1;
    uint8_t         center_chn2;
    uint8_t         bw;
    uint8_t         band;
    int32_t         signal_mbm;
    uint16_t        beacon_interval;
    uint8_t         bssid[6];
    uint16_t        flags;
    const uint8_t * ie;
    uint32_t        ie_len;
} skw_join_params_t;

typedef struct skw_join_ack {
    uint8_t peer_idx;
    uint8_t lmac_id;
    uint8_t bc_mc_peer_idx;
} skw_join_ack_t;

typedef struct skw_auth_params {
    uint16_t        auth_algo;
    const uint8_t * auth_data;
    uint16_t        auth_data_len;
    const uint8_t * ie;
    uint16_t        ie_len;
} skw_auth_params_t;

typedef struct skw_assoc_params {
    uint8_t         bssid[6];
    uint8_t         prev_bssid[6];
    const uint8_t * req_ie;
    uint16_t        req_ie_len;
} skw_assoc_params_t;

typedef struct skw_key_params {
    uint8_t         mac[6];
    bool            has_mac;
    uint8_t         key_type;
    uint8_t         cipher_type;
    uint8_t         key_id;
    uint8_t         key_len;
    uint8_t         key[32];
    uint8_t         pn[6];
    bool            has_pn;
    bool            swap_tkip_mic;
} skw_key_params_t;

typedef struct skw_scan_report {
    uint8_t         channel;
    uint8_t         band;
    int16_t         rssi_dbm;
    uint16_t        frame_len;
    const uint8_t * frame;
} skw_scan_report_t;

typedef struct skw_disconnect_evt {
    uint16_t reason_code;
    uint8_t  bssid[6];
} skw_disconnect_evt_t;

typedef struct skw_rx_mgmt {
    uint8_t         channel;
    uint8_t         band;
    int16_t         rssi_dbm;
    uint16_t        frame_len;
    const uint8_t * frame;
} skw_rx_mgmt_t;

/* Core skw_msg TX builder (port 6 TX has NO 12-byte CP prefix) and RX parser. */
size_t skw_build_cmd(
    uint8_t *       out_buf,
    size_t          out_cap,
    uint8_t         inst_id,
    uint8_t         cmd_id,
    uint16_t        seq,
    const uint8_t * payload,
    uint16_t        payload_len);

bool skw_parse_cmd_rx(
    const uint8_t *    rx_buf,
    size_t             rx_len,
    bool               has_cp_prefix,
    skw_msg_parsed_t * out_msg);

/* Individual SeekWave command encoders (return total skw_msg bytes written, or 0 on error). */
size_t skw_encode_get_info(uint8_t * out_buf, size_t out_cap, uint8_t inst_id, uint16_t seq, uint64_t timestamp_ms);
size_t skw_encode_syn_version(uint8_t * out_buf, size_t out_cap, uint8_t inst_id, uint16_t seq);
size_t skw_encode_open_dev(
    uint8_t *       out_buf,
    size_t          out_cap,
    uint8_t         inst_id,
    uint16_t        seq,
    uint16_t        mode,
    uint16_t        flags,
    const uint8_t   mac[6]);
size_t skw_encode_close_dev(uint8_t * out_buf, size_t out_cap, uint8_t inst_id, uint16_t seq);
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
    uint32_t                   ie_len);
size_t skw_encode_stop_scan(uint8_t * out_buf, size_t out_cap, uint8_t inst_id, uint16_t seq);
size_t skw_encode_join(
    uint8_t *                 out_buf,
    size_t                    out_cap,
    uint8_t                   inst_id,
    uint16_t                  seq,
    const skw_join_params_t * params);
size_t skw_encode_auth(
    uint8_t *                 out_buf,
    size_t                    out_cap,
    uint8_t                   inst_id,
    uint16_t                  seq,
    const skw_auth_params_t * params);
size_t skw_encode_assoc(
    uint8_t *                  out_buf,
    size_t                     out_cap,
    uint8_t                    inst_id,
    uint16_t                   seq,
    const skw_assoc_params_t * params);
size_t skw_encode_add_key(
    uint8_t *                out_buf,
    size_t                   out_cap,
    uint8_t                  inst_id,
    uint16_t                 seq,
    const skw_key_params_t * params);
size_t skw_encode_del_key(
    uint8_t *                out_buf,
    size_t                   out_cap,
    uint8_t                  inst_id,
    uint16_t                 seq,
    const skw_key_params_t * params);
/*
 * Assemble TKIP key material (16-byte TK + 16-byte RX/TX MIC or 8-byte unidirectional MIC
 * placed per WDI_CIPHER_KEY_DIRECTION: 1=INBOUND, 2=OUTBOUND, 3=BOTH) into skw_key_params_t.
 */
bool magiwifi_assemble_tkip_key(
    skw_key_params_t * kp,
    const uint8_t *    tkip_key,
    size_t             tkip_key_len,
    const uint8_t *    tkip_mic,
    size_t             tkip_mic_len,
    uint32_t           wdi_dir);
size_t skw_encode_disconnect(
    uint8_t * out_buf,
    size_t    out_cap,
    uint8_t   inst_id,
    uint16_t  seq,
    uint8_t   type,
    uint16_t  reason_code);

/* ACK and Event decoders. */
bool skw_decode_get_info_ack(const uint8_t * payload, size_t payload_len, uint8_t out_mac[6]);
bool skw_decode_join_ack(const uint8_t * payload, size_t payload_len, skw_join_ack_t * out_ack);
bool skw_decode_scan_report(const uint8_t * payload, size_t payload_len, skw_scan_report_t * out_rep);
bool skw_decode_disconnect_evt(const uint8_t * payload, size_t payload_len, skw_disconnect_evt_t * out_evt);
bool skw_decode_rx_mgmt(const uint8_t * payload, size_t payload_len, skw_rx_mgmt_t * out_mgmt);

/* ==================== TX / RX Data Descriptor Framing ==================== */

typedef struct skw_tx_desc_meta {
    uint8_t inst_id;
    uint8_t lmac_id;
    uint8_t peer_idx;
    uint8_t tid;
    bool    encry_dis;
    bool    fix_rate;
} skw_tx_desc_meta_t;

uint8_t skw_sta_tx_peer_idx(
    uint8_t         unicast_peer_idx,
    uint8_t         multicast_peer_idx,
    const uint8_t * eth_frame,
    size_t          eth_len);

bool skw_sta_tx_needs_fix_rate(
    const uint8_t * eth_frame,
    size_t          eth_len);

bool skw_tx_needs_cmd_channel(
    const uint8_t * eth_frame,
    size_t          eth_len);

size_t skw_encode_tx_data_frame(
    uint8_t *                  out_buf,
    size_t                     out_cap,
    uint8_t                    inst_id,
    uint16_t                   seq,
    const skw_tx_desc_meta_t * meta,
    const uint8_t *            eth_frame,
    size_t                     eth_len);

typedef enum skw_rx_unwrap_status {
    SKW_RX_UNWRAP_OK = 0,
    SKW_RX_UNWRAP_CREDIT_OR_SPECIAL = 1,
    SKW_RX_UNWRAP_INVALID = 2
} skw_rx_unwrap_status_t;

size_t skw_tx_wrap_eth_frame(
    uint8_t *                  out_buf,
    size_t                     out_cap,
    const skw_tx_desc_meta_t * meta,
    const uint8_t *            eth_frame,
    size_t                     eth_len);

skw_rx_unwrap_status_t skw_rx_unwrap_eth_frame(
    const uint8_t *  rx_buf,
    size_t           rx_len,
    const uint8_t ** out_eth,
    size_t *         out_eth_len);

/* ==================== 802.11 Beacon/ProbeResp & WDI Helpers ==================== */

typedef struct magiwifi_beacon_info {
    uint8_t         bssid[6];
    uint64_t        timestamp;
    uint16_t        beacon_interval;
    uint16_t        capability;
    bool            is_probe_resp;
    uint8_t         ssid[32];
    uint8_t         ssid_len;
    uint8_t         ds_channel;
    bool            has_ds_channel;
    const uint8_t * body;
    size_t          body_len;
    const uint8_t * ies;
    size_t          ies_len;
    const uint8_t * rsn_ie;
    size_t          rsn_ie_len;
    const uint8_t * wpa_ie;
    size_t          wpa_ie_len;
} magiwifi_beacon_info_t;

bool     magiwifi_parse_beacon_frame(const uint8_t * frame, size_t frame_len, magiwifi_beacon_info_t * out_info);
size_t   magiwifi_clamp_beacon_body_ie_boundary(const uint8_t * body, size_t body_len, size_t max_len);
uint32_t magiwifi_derive_wdi_phy_type(const uint8_t * ies, size_t ies_len, uint8_t skw_band);
uint32_t magiwifi_rssi_to_link_quality(int32_t rssi_dbm);
uint32_t magiwifi_skw_band_to_wdi(uint8_t skw_band);
uint8_t  magiwifi_wdi_band_to_skw(uint32_t wdi_band);
uint8_t  magiwifi_wdi_cipher_to_skw(uint32_t wdi_cipher);
bool     magiwifi_mac_is_valid_unicast(const uint8_t mac[6]);

bool magiwifi_build_wdi_bss_entry_tlv(
    magiwifi_tlv_writer_t *        w,
    const magiwifi_beacon_info_t * beacon,
    uint8_t                        channel,
    uint8_t                        skw_band,
    int32_t                        rssi_dbm,
    uint64_t                       host_timestamp);

/* ==================== WDI Scan Channel List & Security IE Helpers ==================== */

#define MAGI_SEC_MAX_SUITES 8u

typedef struct magiwifi_band_channel_entry {
    uint32_t wdi_band;
    uint8_t  channel;
} magiwifi_band_channel_entry_t;

typedef struct magiwifi_sec_ie_info {
    bool     has_rsn;
    bool     has_wpa;
    uint32_t rsn_group_cipher;
    uint32_t rsn_pairwise_ciphers[MAGI_SEC_MAX_SUITES];
    uint8_t  rsn_pairwise_count;
    uint32_t rsn_akms[MAGI_SEC_MAX_SUITES];
    uint8_t  rsn_akm_suites[MAGI_SEC_MAX_SUITES];
    uint8_t  rsn_akm_count;
    uint16_t rsn_caps;
    bool     rsn_mfpc;
    bool     rsn_mfpr;
    uint32_t rsn_group_mgmt_cipher;
    uint32_t wpa_group_cipher;
    uint32_t wpa_pairwise_ciphers[MAGI_SEC_MAX_SUITES];
    uint8_t  wpa_pairwise_count;
    uint32_t wpa_akms[MAGI_SEC_MAX_SUITES];
    uint8_t  wpa_akm_count;
} magiwifi_sec_ie_info_t;

typedef struct magiwifi_sec_selection {
    uint32_t auth_algo;
    uint8_t  akm_suite;
    uint32_t uc_cipher;
    uint32_t mc_cipher;
    uint32_t mgmt_cipher;
    bool     use_mfp;
    bool     mfp_required;
    bool     mfp_mismatch;
} magiwifi_sec_selection_t;

bool magiwifi_parse_wdi_band_channel_tlv(
    const uint8_t * val,
    size_t          val_len,
    uint32_t *      out_wdi_band,
    uint8_t *       out_channels,
    size_t          max_channels,
    size_t *        out_num_channels,
    bool *          out_has_channel_list);

size_t magiwifi_parse_wdi_band_channel_list_tlv(
    const uint8_t *                 val,
    size_t                          val_len,
    magiwifi_band_channel_entry_t * out_entries,
    size_t                          max_entries);

bool magiwifi_parse_sec_ies(
    const uint8_t *          ies,
    size_t                   ies_len,
    magiwifi_sec_ie_info_t * out_info);

void magiwifi_select_security_suites(
    const uint32_t *               auth_list,
    size_t                         auth_count,
    const uint32_t *               uc_list,
    size_t                         uc_count,
    const uint32_t *               mc_list,
    size_t                         mc_count,
    const magiwifi_sec_ie_info_t * ap_sec,
    bool                           mfp_enabled,
    magiwifi_sec_selection_t *     out_sel);

/* Build IEEE 802.11 RSN IE (ID 48) or WPA1 vendor IE (ID 221) from WDI auth/cipher IDs. */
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
    size_t          pmkid_len);

size_t magiwifi_build_security_ie(
    uint8_t *       out_buf,
    size_t          out_cap,
    uint32_t        wdi_auth_algo,
    uint32_t        wdi_uc_cipher,
    uint32_t        wdi_mc_cipher,
    bool            mfp_capable,
    const uint8_t * pmkid,
    size_t          pmkid_len);

/* Check whether an IE buffer already contains an RSN (ID 48) or WPA1 (ID 221 00:50:F2:01) IE. */
bool magiwifi_ies_have_security_ie(const uint8_t * ies, size_t ies_len, bool want_rsn);

/* Build 802.11 Association/Reassociation Request body (starting at Capability Info). */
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
    size_t          ies_len);
