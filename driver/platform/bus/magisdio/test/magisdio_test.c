/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../magisdio.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            fprintf(stderr, "magisdio_test FAIL at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

static void test_cmd52_cmd53_and_cis(void)
{
    uint32_t c52 = magisdio_cmd52_arg(true, 0u, false, SKW_FN0_CP_DL_DONE_REG, 0x01u);
    CHECK((c52 & (1u << 31)) != 0u);
    CHECK(((c52 >> 28) & 7u) == 0u);
    CHECK((c52 & (1u << 27)) == 0u);
    CHECK(((c52 >> 9) & 0x1FFFFu) == 0x0160u);
    CHECK((c52 & 0xFFu) == 0x01u);

    /* CMD52 read, RAW flag, fn > 7 masking, reg_addr > 0x1FFFF masking */
    uint32_t c52_rd = magisdio_cmd52_arg(false, 9u, true, 0x3FFFFu, 0x5Au);
    CHECK((c52_rd & (1u << 31)) == 0u);
    CHECK(((c52_rd >> 28) & 7u) == 1u);
    CHECK((c52_rd & (1u << 27)) != 0u);
    CHECK(((c52_rd >> 9) & 0x1FFFFu) == 0x1FFFFu);
    CHECK((c52_rd & 0xFFu) == 0x5Au);

    uint32_t c53_sram = magisdio_cmd53_arg(true, 1u, true, true, SKW_FN1_SRAM_FIFO_REG, 32u);
    CHECK((c53_sram & (1u << 31)) != 0u);
    CHECK(((c53_sram >> 28) & 7u) == 1u);
    CHECK((c53_sram & (1u << 27)) != 0u);
    CHECK((c53_sram & (1u << 26)) != 0u);
    CHECK(((c53_sram >> 9) & 0x1FFFFu) == SKW_FN1_SRAM_FIFO_REG);
    CHECK((c53_sram & 0x1FFu) == 32u);

    /* CMD53 byte mode + 512-byte count encoding (0x200 -> 0 per SDIO 3.0 spec) */
    uint32_t c53_byte512 = magisdio_cmd53_arg(false, 1u, false, true, SKW_FN1_SRAM_FIFO_REG, 512u);
    CHECK((c53_byte512 & (1u << 31)) == 0u);
    CHECK((c53_byte512 & (1u << 27)) == 0u);
    CHECK((c53_byte512 & (1u << 26)) != 0u);
    CHECK((c53_byte512 & 0x1FFu) == 0u);

    uint32_t c53_sdma = magisdio_cmd53_arg(false, 1u, true, false, SKW_FN1_SDMA_FIFO_REG, 4u);
    CHECK((c53_sdma & (1u << 31)) == 0u);
    CHECK(((c53_sdma >> 28) & 7u) == 1u);
    CHECK((c53_sdma & (1u << 27)) != 0u);
    CHECK((c53_sdma & (1u << 26)) == 0u);
    CHECK(((c53_sdma >> 9) & 0x1FFFFu) == SKW_FN1_SDMA_FIFO_REG);
    CHECK((c53_sdma & 0x1FFu) == 4u);

    /* CMD53 overflow-bit masking (fn > 7, reg_addr > 0x1FFFF, count > 511) */
    uint32_t c53_mask = magisdio_cmd53_arg(true, 9u, true, true, 0x3FFFFu, 0xFFFFu);
    CHECK((c53_mask & (1u << 31)) != 0u);
    CHECK(((c53_mask >> 28) & 7u) == 1u);
    CHECK(((c53_mask >> 9) & 0x1FFFFu) == 0x1FFFFu);
    CHECK((c53_mask & 0x1FFu) == 0x1FFu);

    /* Valid CIS with CISTPL_MANFID (0x20): SeekWave 1FFE:6621 */
    const uint8_t cis_ok[] = {
        0x00u,
        0x21u, 0x02u, 0x0Cu, 0x00u,
        0x20u, 0x04u, 0xFEu, 0x1Fu, 0x21u, 0x66u,
        0xFFu
    };
    uint16_t vid = 0u, pid = 0u;
    CHECK(magisdio_parse_cis_manfid(cis_ok, sizeof(cis_ok), &vid, &pid));
    CHECK(vid == SKW6621S_SDIO_VENDOR_ID && pid == SKW6621S_SDIO_DEVICE_ID);

    /* Exact end-of-buffer MANFID + zero-length tuple skip + link > 4 MANFID */
    const uint8_t cis_exact[] = {
        0x15u, 0x00u,
        0x20u, 0x04u, 0xFEu, 0x1Fu, 0x21u, 0x66u
    };
    vid = 0u; pid = 0u;
    CHECK(magisdio_parse_cis_manfid(cis_exact, sizeof(cis_exact), &vid, &pid));
    CHECK(vid == SKW6621S_SDIO_VENDOR_ID && pid == SKW6621S_SDIO_DEVICE_ID);

    const uint8_t cis_manfid_extra[] = {
        0x20u, 0x06u, 0xFEu, 0x1Fu, 0x21u, 0x66u, 0xAAu, 0xBBu, 0xFFu
    };
    vid = 0u; pid = 0u;
    CHECK(magisdio_parse_cis_manfid(cis_manfid_extra, sizeof(cis_manfid_extra), &vid, &pid));
    CHECK(vid == SKW6621S_SDIO_VENDOR_ID && pid == SKW6621S_SDIO_DEVICE_ID);

    /* Truncated / short link / link==0xFF chain end / after CISTPL_END / NULL out pointers must fail closed */
    const uint8_t cis_trunc[] = { 0x20u, 0x04u, 0xFEu, 0x1Fu };
    const uint8_t cis_short_link[] = { 0x20u, 0x03u, 0xFEu, 0x1Fu, 0x21u, 0xFFu };
    const uint8_t cis_after_end[] = { 0xFFu, 0x20u, 0x04u, 0xFEu, 0x1Fu, 0x21u, 0x66u };
    const uint8_t cis_null_tail1[] = { 0x21u, 0x01u, 0x0Cu, 0x00u };
    const uint8_t cis_null_tail2[] = { 0x21u, 0x01u, 0x0Cu, 0x00u, 0x00u };
    const uint8_t cis_one[] = { 0x00u };
    const uint8_t cis_two[] = { 0x00u, 0x00u };
    uint8_t cis_link_ff[270];
    memset(cis_link_ff, 0, sizeof(cis_link_ff));
    cis_link_ff[0] = 0x21u;
    cis_link_ff[1] = 0xFFu;
    cis_link_ff[257] = 0x20u;
    cis_link_ff[258] = 0x04u;
    cis_link_ff[259] = 0xFEu;
    cis_link_ff[260] = 0x1Fu;
    cis_link_ff[261] = 0x21u;
    cis_link_ff[262] = 0x66u;
    CHECK(!magisdio_parse_cis_manfid(cis_trunc, sizeof(cis_trunc), &vid, &pid));
    CHECK(!magisdio_parse_cis_manfid(cis_short_link, sizeof(cis_short_link), &vid, &pid));
    CHECK(!magisdio_parse_cis_manfid(cis_after_end, sizeof(cis_after_end), &vid, &pid));
    CHECK(!magisdio_parse_cis_manfid(cis_null_tail1, sizeof(cis_null_tail1), &vid, &pid));
    CHECK(!magisdio_parse_cis_manfid(cis_null_tail2, sizeof(cis_null_tail2), &vid, &pid));
    CHECK(!magisdio_parse_cis_manfid(cis_link_ff, sizeof(cis_link_ff), &vid, &pid));
    CHECK(!magisdio_parse_cis_manfid(cis_one, 0u, &vid, &pid));
    CHECK(!magisdio_parse_cis_manfid(cis_one, sizeof(cis_one), &vid, &pid));
    CHECK(!magisdio_parse_cis_manfid(cis_two, sizeof(cis_two), &vid, &pid));
    CHECK(!magisdio_parse_cis_manfid(NULL, 0u, &vid, &pid));
    CHECK(!magisdio_parse_cis_manfid(cis_ok, sizeof(cis_ok), NULL, &pid));
    CHECK(!magisdio_parse_cis_manfid(cis_ok, sizeof(cis_ok), &vid, NULL));
}

static void test_port_isolation(void)
{
    /* Wi-Fi PDO may only access SV6160LITE ports 6, 7, 8 */
    CHECK(magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_WIFI_CMD));
    CHECK(magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_WIFI_DATA0));
    CHECK(magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_WIFI_DATA1));
    CHECK(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_BT_CMD));
    CHECK(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_BT_AUDIO));
    CHECK(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_BT_ISOC));
    CHECK(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_BT_DATA));
    CHECK(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_LOOPCHECK));
    CHECK(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_MAX_PORTS));
    CHECK(!magisdio_port_allowed(0xFFFFFFFFu, MAGI_SDIO_MAX_PORTS));
    CHECK(!magisdio_port_allowed(0xFFFFFFFFu, 255u));

    /* BT PDO may only access SV6160LITE ports 2, 3, 4, 5 */
    CHECK(magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_BT_CMD));
    CHECK(magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_BT_AUDIO));
    CHECK(magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_BT_ISOC));
    CHECK(magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_BT_DATA));
    CHECK(!magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_WIFI_CMD));
    CHECK(!magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_WIFI_DATA0));
    CHECK(!magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_WIFI_DATA1));
    CHECK(!magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_CP_LOG));
    CHECK((MAGI_SDIO_WIFI_PORT_MASK & MAGI_SDIO_BT_PORT_MASK) == 0u);

    /* UCOM ports (1..5) carry the 12-byte CP RX header; ports 0 and 6..12 do not */
    CHECK(!magisdio_is_ucom_port(0u));
    CHECK(magisdio_is_ucom_port(MAGI_SDIO_PORT_LOOPCHECK));
    CHECK(magisdio_is_ucom_port(MAGI_SDIO_PORT_BT_CMD));
    CHECK(magisdio_is_ucom_port(MAGI_SDIO_PORT_BT_AUDIO));
    CHECK(magisdio_is_ucom_port(MAGI_SDIO_PORT_BT_ISOC));
    CHECK(magisdio_is_ucom_port(MAGI_SDIO_PORT_BT_DATA));
    CHECK(!magisdio_is_ucom_port(MAGI_SDIO_PORT_WIFI_CMD));
    CHECK(!magisdio_is_ucom_port(MAGI_SDIO_PORT_WIFI_DATA0));
    CHECK(!magisdio_is_ucom_port(MAGI_SDIO_PORT_WIFI_DATA1));
    CHECK(!magisdio_is_ucom_port(MAGI_SDIO_PORT_CP_LOG));
    CHECK(!magisdio_is_ucom_port(MAGI_SDIO_MAX_PORTS));
}

static void test_packet_framing_and_sdma_batch(void)
{
    uint8_t payload[5] = { 0x01u, 0x03u, 0x0Cu, 0x00u, 0xAAu };
    uint8_t frame[MAGI_SDIO_MAX_FRAME_BYTES];
    uint8_t rx_slot[64];
    uint8_t port = 0u, flags = 0u;
    const uint8_t * dec_payload = NULL;
    uint32_t dec_len = 0u;
    uint32_t enc_len;

    /* TX encode: 4B SDIO2 header + 8B aligned payload (5B + 3B zero pad) + 4B EOF trailer = 16B */
    memset(frame, 0xCC, sizeof(frame));
    enc_len = magisdio_frame_encode(
        MAGI_SDIO_PORT_WIFI_CMD,
        0u,
        payload,
        sizeof(payload),
        frame,
        sizeof(frame),
        false);
    CHECK(enc_len == 16u);
    CHECK(frame[0] == 8u && frame[1] == 0u && frame[2] == 0u && frame[3] == MAGI_SDIO_PORT_WIFI_CMD);
    CHECK(memcmp(frame + 4u, payload, sizeof(payload)) == 0);
    CHECK(frame[9] == 0u && frame[10] == 0u && frame[11] == 0u);
    CHECK(frame[12] == 0u && frame[13] == 0u && frame[14] == MAGI_SDIO_PKT_FLAG_EOF && frame[15] == 0u);

    /* Wi-Fi RX decode (no 12-byte ucom header strip) */
    CHECK(!magisdio_rx_slot_is_eof(frame, enc_len));
    CHECK(magisdio_frame_decode(frame, enc_len, &port, &flags, &dec_payload, &dec_len));
    CHECK(port == MAGI_SDIO_PORT_WIFI_CMD && flags == 0u && dec_len == 8u);
    CHECK(memcmp(dec_payload, payload, sizeof(payload)) == 0);

    /* EOF sentinel slot detection & rejection */
    CHECK(magisdio_rx_slot_is_eof(frame + 12u, 4u));
    CHECK(!magisdio_frame_decode(frame + 12u, 4u, &port, &flags, &dec_payload, &dec_len));

    /* Block-padded 512B TX encode */
    enc_len = magisdio_frame_encode(
        MAGI_SDIO_PORT_BT_CMD,
        0u,
        payload,
        sizeof(payload),
        frame,
        sizeof(frame),
        true);
    CHECK(enc_len == 512u);
    CHECK(frame[3] == MAGI_SDIO_PORT_BT_CMD);
    CHECK(frame[14] == MAGI_SDIO_PKT_FLAG_EOF && frame[511] == 0u);

    /* Wi-Fi Data Port 7 TX encode: 256B align_value (hdr_len=0x00FC) + 256B port-tagged EOF (0x078000FC) = 512B */
    memset(frame, 0xCC, sizeof(frame));
    enc_len = magisdio_frame_encode(
        MAGI_SDIO_PORT_WIFI_DATA0,
        0u,
        payload,
        sizeof(payload),
        frame,
        sizeof(frame),
        true);
    CHECK(enc_len == 512u);
    CHECK(frame[0] == 0xFCu && frame[1] == 0x00u && frame[2] == 0x00u && frame[3] == MAGI_SDIO_PORT_WIFI_DATA0);
    CHECK(memcmp(frame + 4u, payload, sizeof(payload)) == 0);
    CHECK(frame[256] == 0xFCu && frame[257] == 0x00u && frame[258] == MAGI_SDIO_PKT_FLAG_EOF && frame[259] == MAGI_SDIO_PORT_WIFI_DATA0);
    CHECK(frame[511] == 0u);

    /* UCOM / BT RX decode: strips 12-byte CP header on port 2 */
    memset(rx_slot, 0, sizeof(rx_slot));
    rx_slot[0] = 17u; /* 12B ucom header + 5B HCI event */
    rx_slot[1] = 0u;
    rx_slot[2] = 0u;
    rx_slot[3] = MAGI_SDIO_PORT_BT_CMD;
    memcpy(rx_slot + 16u, payload, sizeof(payload));
    CHECK(magisdio_frame_decode(rx_slot, sizeof(rx_slot), &port, &flags, &dec_payload, &dec_len));
    CHECK(port == MAGI_SDIO_PORT_BT_CMD && dec_len == 5u);
    CHECK(memcmp(dec_payload, payload, sizeof(payload)) == 0);

    /* UCOM 12-byte credit/ack frame decodes cleanly with 0 payload bytes */
    rx_slot[0] = 12u;
    CHECK(magisdio_frame_decode(rx_slot, sizeof(rx_slot), &port, &flags, &dec_payload, &dec_len));
    CHECK(port == MAGI_SDIO_PORT_BT_CMD && dec_len == 0u);

    /* UCOM truncated (< 12B) frame rejected */
    rx_slot[0] = 11u;
    CHECK(!magisdio_frame_decode(rx_slot, sizeof(rx_slot), &port, &flags, &dec_payload, &dec_len));

    /* Exact 4B-aligned TX payload + non-zero flags preservation + out_cap < 512 when pad_block_512=true */
    {
        uint8_t aligned4[4] = { 0x11u, 0x22u, 0x33u, 0x44u };
        enc_len = magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_CMD, 0x05u, aligned4, 4u, frame, sizeof(frame), false);
        CHECK(enc_len == 12u);
        CHECK(frame[0] == 4u && frame[1] == 0u && frame[2] == 0x05u && frame[3] == MAGI_SDIO_PORT_WIFI_CMD);
        CHECK(magisdio_frame_decode(frame, enc_len, &port, &flags, &dec_payload, &dec_len));
        CHECK(port == MAGI_SDIO_PORT_WIFI_CMD && flags == 0x05u && dec_len == 4u);
        CHECK(memcmp(dec_payload, aligned4, 4u) == 0);
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_CMD, 0u, aligned4, 4u, frame, 64u, true) == 0u);
    }

    /* UCOM / LOOPCHECK RX decode: strips 12-byte CP header on port 1 */
    memset(rx_slot, 0, sizeof(rx_slot));
    rx_slot[0] = 20u; /* 12B ucom header + 8B "BSPREADY" */
    rx_slot[3] = MAGI_SDIO_PORT_LOOPCHECK;
    memcpy(rx_slot + 16u, "BSPREADY", 8u);
    CHECK(magisdio_frame_decode(rx_slot, sizeof(rx_slot), &port, &flags, &dec_payload, &dec_len));
    CHECK(port == MAGI_SDIO_PORT_LOOPCHECK && dec_len == 8u);
    CHECK(memcmp(dec_payload, "BSPREADY", 8u) == 0);

    /* SDMA RX batch sizing, trailer next-packet extraction (multi-byte LE32 & 0xFFFFFFFF), and validation */
    CHECK(magisdio_rx_batch_bytes(0u) == 2048u);
    CHECK(magisdio_rx_batch_bytes(1u) == 2048u);
    CHECK(magisdio_rx_batch_bytes(2u) == 3584u);
    CHECK(magisdio_rx_batch_bytes(MAGI_SDIO_MAX_RX_BATCH) == MAGI_SDIO_RX_BUF_BYTES);
    CHECK(magisdio_rx_batch_bytes(99u) == MAGI_SDIO_RX_BUF_BYTES);
    CHECK(magisdio_rx_batch_bytes(UINT32_MAX) == MAGI_SDIO_RX_BUF_BYTES);

    memset(rx_slot, 0, sizeof(rx_slot));
    rx_slot[60] = 0x78u;
    rx_slot[61] = 0x56u;
    rx_slot[62] = 0x34u;
    rx_slot[63] = 0x12u;
    CHECK(magisdio_rx_batch_next_count(rx_slot, 64u) == 0x12345678u);
    memset(rx_slot + 60u, 0xFF, 4u);
    CHECK(magisdio_rx_batch_next_count(rx_slot, 64u) == 0xFFFFFFFFu);
    CHECK(magisdio_rx_batch_next_count(rx_slot, 3u) == 0u);
    CHECK(magisdio_rx_batch_next_count(NULL, 64u) == 0u);
    CHECK(magisdio_rx_next_count_valid(0u));
    CHECK(magisdio_rx_next_count_valid(1u));
    CHECK(magisdio_rx_next_count_valid(MAGI_SDIO_MAX_RX_BATCH));
    CHECK(!magisdio_rx_next_count_valid(MAGI_SDIO_MAX_RX_BATCH + 1u));
    CHECK(!magisdio_rx_next_count_valid(0xFFFFFFFFu));

    /* 512B block boundary (504B -> 512B exact vs 505B -> 1024B) and max 1528B encode/decode round-trip */
    {
        uint8_t big_payload[MAGI_SDIO_MAX_PACKET_BYTES];
        memset(big_payload, 0x5Au, sizeof(big_payload));
        /* Port 6 (cmd, 4B align): 504B -> 512B exact, 505B -> 1024B, 1528B -> 1536B round-trip. */
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_CMD, 0u, big_payload, 504u, frame, sizeof(frame), true) == 512u);
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_CMD, 0u, big_payload, 505u, frame, sizeof(frame), true) == 1024u);
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_CMD, 0u, big_payload, MAGI_SDIO_MAX_PACKET_BYTES, frame, sizeof(frame), true) == MAGI_SDIO_SDIO2_SLOT_BYTES);
        CHECK(frame[MAGI_SDIO_SDIO2_SLOT_BYTES - 2u] == MAGI_SDIO_PKT_FLAG_EOF);
        CHECK(magisdio_frame_decode(frame, MAGI_SDIO_SDIO2_SLOT_BYTES, &port, &flags, &dec_payload, &dec_len));
        CHECK(port == MAGI_SDIO_PORT_WIFI_CMD && dec_len == MAGI_SDIO_MAX_PACKET_BYTES);
        CHECK(memcmp(dec_payload, big_payload, MAGI_SDIO_MAX_PACKET_BYTES) == 0);
        /* Truncated frame_len where raw_len <= MAX_PACKET_BYTES (1528) but raw_len > frame_len - 4 */
        CHECK(!magisdio_frame_decode(frame, 100u, &port, &flags, &dec_payload, &dec_len));
        /* Port 7/8 (data, 256B align + 256B port-tagged EOF tail): exact 252B vs 253B, unpadded, Port 8, cap check */
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_DATA0, 0u, big_payload, 252u, frame, sizeof(frame), false) == 512u);
        CHECK(frame[0] == 0xFCu && frame[1] == 0x00u && frame[256u] == 0xFCu && frame[258u] == MAGI_SDIO_PKT_FLAG_EOF && frame[259u] == MAGI_SDIO_PORT_WIFI_DATA0);
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_DATA0, 0u, big_payload, 253u, frame, sizeof(frame), false) == 768u);
        CHECK(frame[0] == 0xFCu && frame[1] == 0x01u && frame[512u] == 0xFCu && frame[514u] == MAGI_SDIO_PKT_FLAG_EOF && frame[515u] == MAGI_SDIO_PORT_WIFI_DATA0);
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_DATA1, 0u, big_payload, 253u, frame, sizeof(frame), true) == 1024u);
        CHECK(frame[512u] == 0xFCu && frame[513u] == 0x00u && frame[514u] == MAGI_SDIO_PKT_FLAG_EOF && frame[515u] == MAGI_SDIO_PORT_WIFI_DATA1);
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_DATA0, 0u, big_payload, 504u, frame, sizeof(frame), true) == 1024u);
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_DATA0, 0u, big_payload, MAGI_SDIO_MAX_PACKET_BYTES, frame, sizeof(frame), false) == 1792u);
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_DATA0, 0u, big_payload, MAGI_SDIO_MAX_PACKET_BYTES, frame, 1791u, false) == 0u);
        CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_WIFI_DATA0, 0u, big_payload, MAGI_SDIO_MAX_PACKET_BYTES, frame, sizeof(frame), true) == MAGI_SDIO_MAX_FRAME_BYTES);
        CHECK(frame[1536u] == 0xFCu && frame[1537u] == 0x00u && frame[1538u] == MAGI_SDIO_PKT_FLAG_EOF && frame[1539u] == MAGI_SDIO_PORT_WIFI_DATA0);

        /* Isolated raw_len == MAGI_SDIO_MAX_PACKET_BYTES + 1 inside a full 1536B slot (1529 <= 1532) */
        frame[0] = (uint8_t)((MAGI_SDIO_MAX_PACKET_BYTES + 1u) & 0xFFu);
        frame[1] = (uint8_t)(((MAGI_SDIO_MAX_PACKET_BYTES + 1u) >> 8) & 0xFFu);
        frame[2] = 0u;
        frame[3] = MAGI_SDIO_PORT_WIFI_DATA0;
        CHECK(!magisdio_frame_decode(frame, MAGI_SDIO_SDIO2_SLOT_BYTES, &port, &flags, &dec_payload, &dec_len));

        /* Max-length UCOM RX decode (raw_len == 1528 -> 1516 payload after 12B strip) */
        memset(frame, 0x3Cu, sizeof(frame));
        frame[0] = (uint8_t)(MAGI_SDIO_MAX_PACKET_BYTES & 0xFFu);
        frame[1] = (uint8_t)((MAGI_SDIO_MAX_PACKET_BYTES >> 8) & 0xFFu);
        frame[2] = 0u;
        frame[3] = MAGI_SDIO_PORT_BT_DATA;
        CHECK(magisdio_frame_decode(frame, MAGI_SDIO_SDIO2_SLOT_BYTES, &port, &flags, &dec_payload, &dec_len));
        CHECK(port == MAGI_SDIO_PORT_BT_DATA && dec_len == (MAGI_SDIO_MAX_PACKET_BYTES - MAGI_SDIO_UCOM_HDR_BYTES));
        CHECK(dec_payload == (frame + MAGI_SDIO_PKT_HDR_BYTES + MAGI_SDIO_UCOM_HDR_BYTES));
    }

    /* Integrated multi-slot SDMA RX batch test (2 valid slots + EOF slot + LE32 next_count trailer) */
    {
        uint32_t batch_bytes = magisdio_rx_batch_bytes(3u);
        uint8_t  batch_buf[3u * MAGI_SDIO_SDIO2_SLOT_BYTES + MAGI_SDIO_BLOCK_BYTES];
        uint8_t * s0 = batch_buf + (0u * MAGI_SDIO_SDIO2_SLOT_BYTES);
        uint8_t * s1 = batch_buf + (1u * MAGI_SDIO_SDIO2_SLOT_BYTES);
        uint8_t * s2 = batch_buf + (2u * MAGI_SDIO_SDIO2_SLOT_BYTES);

        CHECK(batch_bytes == sizeof(batch_buf));
        memset(batch_buf, 0, sizeof(batch_buf));

        /* Slot 0: UCOM BT_CMD 12B hdr + 5B HCI event */
        s0[0] = 17u; s0[3] = MAGI_SDIO_PORT_BT_CMD;
        memcpy(s0 + 16u, payload, sizeof(payload));
        /* Slot 1: Wi-Fi DATA0 5B payload */
        s1[0] = 5u; s1[3] = MAGI_SDIO_PORT_WIFI_DATA0;
        memcpy(s1 + 4u, payload, sizeof(payload));
        /* Slot 2: EOF sentinel (0x00800000 LE) */
        s2[2] = MAGI_SDIO_PKT_FLAG_EOF;
        /* Trailer at batch_bytes - 4: next_count = 2 */
        batch_buf[batch_bytes - 4u] = 2u;

        CHECK(!magisdio_rx_slot_is_eof(s0, MAGI_SDIO_SDIO2_SLOT_BYTES));
        CHECK(magisdio_frame_decode(s0, MAGI_SDIO_SDIO2_SLOT_BYTES, &port, &flags, &dec_payload, &dec_len));
        CHECK(port == MAGI_SDIO_PORT_BT_CMD && dec_len == 5u && memcmp(dec_payload, payload, 5u) == 0);

        CHECK(!magisdio_rx_slot_is_eof(s1, MAGI_SDIO_SDIO2_SLOT_BYTES));
        CHECK(magisdio_frame_decode(s1, MAGI_SDIO_SDIO2_SLOT_BYTES, &port, &flags, &dec_payload, &dec_len));
        CHECK(port == MAGI_SDIO_PORT_WIFI_DATA0 && dec_len == 5u && memcmp(dec_payload, payload, 5u) == 0);

        CHECK(magisdio_rx_slot_is_eof(s2, MAGI_SDIO_SDIO2_SLOT_BYTES));
        CHECK(!magisdio_frame_decode(s2, MAGI_SDIO_SDIO2_SLOT_BYTES, &port, &flags, &dec_payload, &dec_len));
        CHECK(magisdio_rx_batch_next_count(batch_buf, batch_bytes) == 2u);
        CHECK(magisdio_rx_next_count_valid(2u));
    }

    /* Exact unaligned Wi-Fi RX length preservation in fixed 1536B SDMA RX slot */
    memset(rx_slot, 0, sizeof(rx_slot));
    rx_slot[0] = 5u;
    rx_slot[1] = 0u;
    rx_slot[2] = 0u;
    rx_slot[3] = MAGI_SDIO_PORT_WIFI_DATA0;
    memcpy(rx_slot + 4u, payload, sizeof(payload));
    CHECK(magisdio_frame_decode(rx_slot, sizeof(rx_slot), &port, &flags, &dec_payload, &dec_len));
    CHECK(port == MAGI_SDIO_PORT_WIFI_DATA0 && dec_len == 5u);
    CHECK(memcmp(dec_payload, payload, sizeof(payload)) == 0);

    /* Reject invalid / NULL encode & decode cases */
    CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_BT_CMD, 0u, NULL, 5u, frame, sizeof(frame), false) == 0u);
    CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_BT_CMD, 0u, payload, 5u, NULL, sizeof(frame), false) == 0u);
    CHECK(magisdio_frame_encode(MAGI_SDIO_MAX_PORTS, 0u, payload, 5u, frame, sizeof(frame), false) == 0u);
    CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_BT_CMD, MAGI_SDIO_PKT_FLAG_EOF, payload, 5u, frame, sizeof(frame), false) == 0u);
    CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_BT_CMD, (uint8_t)(MAGI_SDIO_PKT_FLAG_EOF | 0x01u), payload, 5u, frame, sizeof(frame), false) == 0u);
    CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_BT_CMD, 0u, payload, 0u, frame, sizeof(frame), false) == 0u);
    CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_BT_CMD, 0u, payload, MAGI_SDIO_MAX_PACKET_BYTES + 1u, frame, sizeof(frame), false) == 0u);
    CHECK(magisdio_frame_encode(MAGI_SDIO_PORT_BT_CMD, 0u, payload, 5u, frame, 12u, false) == 0u);

    CHECK(magisdio_rx_slot_is_eof(NULL, 4u));
    CHECK(magisdio_rx_slot_is_eof(rx_slot, 3u));
    CHECK(!magisdio_frame_decode(NULL, 16u, &port, &flags, &dec_payload, &dec_len));
    CHECK(!magisdio_frame_decode(rx_slot, 3u, &port, &flags, &dec_payload, &dec_len));
    CHECK(!magisdio_frame_decode(rx_slot, sizeof(rx_slot), NULL, &flags, &dec_payload, &dec_len));
    CHECK(!magisdio_frame_decode(rx_slot, sizeof(rx_slot), &port, NULL, &dec_payload, &dec_len));
    CHECK(!magisdio_frame_decode(rx_slot, sizeof(rx_slot), &port, &flags, NULL, &dec_len));
    CHECK(!magisdio_frame_decode(rx_slot, sizeof(rx_slot), &port, &flags, &dec_payload, NULL));

    frame[0] = 0x00u; frame[1] = 0x00u; frame[2] = 0u; frame[3] = MAGI_SDIO_PORT_WIFI_CMD;
    CHECK(!magisdio_frame_decode(frame, 16u, &port, &flags, &dec_payload, &dec_len));
    frame[0] = 0xFFu; frame[1] = 0x0Fu; frame[2] = 0u; frame[3] = MAGI_SDIO_PORT_WIFI_CMD;
    CHECK(!magisdio_frame_decode(frame, 16u, &port, &flags, &dec_payload, &dec_len));
    frame[0] = 0x04u; frame[1] = 0x00u; frame[2] = (uint8_t)(MAGI_SDIO_PKT_FLAG_EOF | 0x01u); frame[3] = MAGI_SDIO_PORT_WIFI_CMD;
    CHECK(magisdio_rx_slot_is_eof(frame, 16u));
    CHECK(!magisdio_frame_decode(frame, 16u, &port, &flags, &dec_payload, &dec_len));
    frame[0] = 0x04u; frame[1] = 0x00u; frame[2] = 0u; frame[3] = MAGI_SDIO_MAX_PORTS;
    CHECK(!magisdio_frame_decode(frame, 16u, &port, &flags, &dec_payload, &dec_len));
}

static void test_service_refcounting(void)
{
    magisdio_svc_state_t st;
    bool hw_toggle = false, hw_en = false;

    memset(&st, 0, sizeof(st));
    CHECK(magisdio_svc_mask(&st) == 0u);

    /* Silicon Fn0 0x01B0 command bytes & 0x0164 memory selectors */
    CHECK(magisdio_svc_cmd_byte(MagiSdioServiceWifi, true)  == SKW_CP_SVC_CMD_WIFI_START);
    CHECK(magisdio_svc_cmd_byte(MagiSdioServiceWifi, false) == SKW_CP_SVC_CMD_WIFI_STOP);
    CHECK(magisdio_svc_cmd_byte(MagiSdioServiceBt, true)    == SKW_CP_SVC_CMD_BT_START);
    CHECK(magisdio_svc_cmd_byte(MagiSdioServiceBt, false)   == SKW_CP_SVC_CMD_BT_STOP);
    CHECK(magisdio_svc_cmd_byte(MagiSdioServiceCount, true) == 0u);
    CHECK(magisdio_svc_mem_sel(MagiSdioServiceWifi)  == SKW_CP_MEM_SEL_WIFI);
    CHECK(magisdio_svc_mem_sel(MagiSdioServiceBt)    == SKW_CP_MEM_SEL_BT);
    CHECK(magisdio_svc_mem_sel(MagiSdioServiceCount) == 0u);

    /* Underflow rejected */
    CHECK(!magisdio_svc_update(&st, MagiSdioServiceWifi, false, &hw_toggle, &hw_en));

    /* Wi-Fi 0 -> 1 toggles HW on */
    CHECK(magisdio_svc_update(&st, MagiSdioServiceWifi, true, &hw_toggle, &hw_en));
    CHECK(hw_toggle && hw_en);
    CHECK(magisdio_svc_mask(&st) == SKW_CP_SVC_BIT_WIFI);

    /* Wi-Fi 1 -> 2 does not re-toggle HW */
    CHECK(magisdio_svc_update(&st, MagiSdioServiceWifi, true, &hw_toggle, &hw_en));
    CHECK(!hw_toggle && hw_en);

    /* BT 0 -> 1 toggles BT on independently */
    CHECK(magisdio_svc_update(&st, MagiSdioServiceBt, true, &hw_toggle, &hw_en));
    CHECK(hw_toggle && hw_en);
    CHECK(magisdio_svc_mask(&st) == (SKW_CP_SVC_BIT_WIFI | SKW_CP_SVC_BIT_BT));

    /* BT 1 -> 0 turns BT off while Wi-Fi remains enabled */
    CHECK(magisdio_svc_update(&st, MagiSdioServiceBt, false, &hw_toggle, &hw_en));
    CHECK(hw_toggle && !hw_en);
    CHECK(magisdio_svc_mask(&st) == SKW_CP_SVC_BIT_WIFI);

    /* Wi-Fi 2 -> 1 keeps Wi-Fi on; 1 -> 0 turns Wi-Fi off */
    CHECK(magisdio_svc_update(&st, MagiSdioServiceWifi, false, &hw_toggle, &hw_en));
    CHECK(!hw_toggle && hw_en);
    CHECK(magisdio_svc_update(&st, MagiSdioServiceWifi, false, &hw_toggle, &hw_en));
    CHECK(hw_toggle && !hw_en);
    CHECK(magisdio_svc_mask(&st) == 0u);

    /* Overflow, invalid service, and NULL argument rejection */
    st.refcount[MagiSdioServiceWifi] = UINT32_MAX;
    CHECK(!magisdio_svc_update(&st, MagiSdioServiceWifi, true, &hw_toggle, &hw_en));
    CHECK(st.refcount[MagiSdioServiceWifi] == UINT32_MAX);
    CHECK(!magisdio_svc_update(&st, MagiSdioServiceCount, true, &hw_toggle, &hw_en));
    CHECK(!magisdio_svc_update(NULL, MagiSdioServiceWifi, true, &hw_toggle, &hw_en));
    CHECK(!magisdio_svc_update(&st, MagiSdioServiceWifi, true, NULL, &hw_en));
    CHECK(!magisdio_svc_update(&st, MagiSdioServiceWifi, true, &hw_toggle, NULL));
    CHECK(magisdio_svc_mask(NULL) == 0u);
}

static void test_iram_nv_patching(void)
{
    uint8_t iram[0x120];
    uint8_t nv[0x40];
    uint32_t i;

    memset(iram, 0xAA, sizeof(iram));
    /* Place LE 0x4E565354 ("TSVN") at 0xC8 and LE 0x4E564544 ("DEVN") at 0xE8 (28-byte slot). */
    iram[0xC8] = 0x54u; iram[0xC9] = 0x53u; iram[0xCA] = 0x56u; iram[0xCB] = 0x4Eu;
    iram[0xE8] = 0x44u; iram[0xE9] = 0x45u; iram[0xEA] = 0x56u; iram[0xEB] = 0x4Eu;

    memset(nv, 0, sizeof(nv));
    nv[8]  = 0x20u; /* nv_off = 0x20 */
    nv[12] = 0x1Cu; /* nv_sz  = 28   */
    for (i = 0u; i < 0x1Cu; i++) {
        nv[0x20u + i] = (uint8_t)(0x30u + i);
    }

    CHECK(magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));
    for (i = 0u; i < 0x1Cu; i++) {
        CHECK(iram[0xCCu + i] == (uint8_t)(0x30u + i));
    }
    /* Neighboring sentinels untouched */
    CHECK(iram[0xC8] == 0x54u && iram[0xE8] == 0x44u);

    /* Smaller valid NV payload (< 28 B) clears tail of slot */
    nv[12] = 0x04u;
    CHECK(magisdio_patch_iram_nv(iram, sizeof(iram), nv, 0x24u));
    CHECK(iram[0xCC] == 0x30u && iram[0xCF] == 0x33u && iram[0xD0] == 0x00u && iram[0xE7] == 0x00u);

    /* Reject malformed headers, overflow, truncated NV, missing/inverted/adjacent sentinels */
    nv[0] = 1u;
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));
    nv[0] = 0u; nv[4] = 1u;
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));
    nv[4] = 0u; nv[8] = 0x10u; /* nv_off < 0x20 */
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));
    nv[8] = 0x20u; nv[12] = 0x20u; /* nv_sz > 28-byte slotCap */
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));
    nv[12] = 0x00u; /* nv_sz == 0 */
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));
    nv[12] = 0x10u; /* nv_off + nv_sz > nv_len */
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, 0x28u));
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, 0x1Fu));
    CHECK(!magisdio_patch_iram_nv(NULL, sizeof(iram), nv, sizeof(nv)));
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), NULL, sizeof(nv)));

    /* Adjacent sentinels (zero-byte slot) rejected */
    memset(iram, 0, sizeof(iram));
    iram[0x20] = 0x54u; iram[0x21] = 0x53u; iram[0x22] = 0x56u; iram[0x23] = 0x4Eu;
    iram[0x24] = 0x44u; iram[0x25] = 0x45u; iram[0x26] = 0x56u; iram[0x27] = 0x4Eu;
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));

    /* Inverted sentinels (DEVN before TSVN) rejected */
    memset(iram, 0, sizeof(iram));
    iram[0x20] = 0x44u; iram[0x21] = 0x45u; iram[0x22] = 0x56u; iram[0x23] = 0x4Eu;
    iram[0x40] = 0x54u; iram[0x41] = 0x53u; iram[0x42] = 0x56u; iram[0x43] = 0x4Eu;
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));

    /* Adjacent TSVN+DEVN followed by a second DEVN inside 0x200 MUST fail closed without corrupting IRAM */
    memset(iram, 0x5Au, sizeof(iram));
    iram[0x20] = 0x54u; iram[0x21] = 0x53u; iram[0x22] = 0x56u; iram[0x23] = 0x4Eu;
    iram[0x24] = 0x44u; iram[0x25] = 0x45u; iram[0x26] = 0x56u; iram[0x27] = 0x4Eu;
    iram[0x40] = 0x44u; iram[0x41] = 0x45u; iram[0x42] = 0x56u; iram[0x43] = 0x4Eu;
    nv[8] = 0x20u; nv[9] = 0u; nv[10] = 0u; nv[11] = 0u;
    nv[12] = 0x10u; nv[13] = 0u; nv[14] = 0u; nv[15] = 0u;
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));
    CHECK(iram[0x24] == 0x44u && iram[0x28] == 0x5Au);

    /* Integer wraparound/overflow and out-of-range nv_off / nv_sz rejected */
    memset(iram, 0, sizeof(iram));
    iram[0xC8] = 0x54u; iram[0xC9] = 0x53u; iram[0xCA] = 0x56u; iram[0xCB] = 0x4Eu;
    iram[0xE8] = 0x44u; iram[0xE9] = 0x45u; iram[0xEA] = 0x56u; iram[0xEB] = 0x4Eu;
    nv[8] = 0x80u; nv[12] = 0x04u; /* nv_off > nv_len */
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));
    nv[8] = 0xFFu; nv[9] = 0xFFu; nv[10] = 0xFFu; nv[11] = 0xFFu; /* nv_off = UINT32_MAX */
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));
    nv[8] = 0x20u; nv[9] = 0u; nv[10] = 0u; nv[11] = 0u;
    nv[12] = 0xFFu; nv[13] = 0xFFu; nv[14] = 0xFFu; nv[15] = 0xFFu; /* nv_sz = UINT32_MAX */
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv)));

    /* Truncated IRAM (< 12 bytes), missing TSVN, missing DEVN, and sentinels past 0x200 rejected */
    nv[12] = 0x04u; nv[13] = 0u; nv[14] = 0u; nv[15] = 0u;
    CHECK(!magisdio_patch_iram_nv(iram, 8u, nv, sizeof(nv)));
    memset(iram, 0, sizeof(iram));
    iram[0xE8] = 0x44u; iram[0xE9] = 0x45u; iram[0xEA] = 0x56u; iram[0xEB] = 0x4Eu;
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv))); /* missing TSVN */
    memset(iram, 0, sizeof(iram));
    iram[0xC8] = 0x54u; iram[0xC9] = 0x53u; iram[0xCA] = 0x56u; iram[0xCB] = 0x4Eu;
    CHECK(!magisdio_patch_iram_nv(iram, sizeof(iram), nv, sizeof(nv))); /* missing DEVN */
    {
        uint8_t big_iram[0x240];
        memset(big_iram, 0, sizeof(big_iram));
        big_iram[0x200] = 0x54u; big_iram[0x201] = 0x53u; big_iram[0x202] = 0x56u; big_iram[0x203] = 0x4Eu;
        big_iram[0x220] = 0x44u; big_iram[0x221] = 0x45u; big_iram[0x222] = 0x56u; big_iram[0x223] = 0x4Eu;
        CHECK(!magisdio_patch_iram_nv(big_iram, sizeof(big_iram), nv, sizeof(nv)));

        /* Exact 0x200 scan window upper boundary: DEVN at 0x1FC accepted; DEVN at 0x200 rejected */
        memset(big_iram, 0, sizeof(big_iram));
        big_iram[0x1F0] = 0x54u; big_iram[0x1F1] = 0x53u; big_iram[0x1F2] = 0x56u; big_iram[0x1F3] = 0x4Eu;
        big_iram[0x1FC] = 0x44u; big_iram[0x1FD] = 0x45u; big_iram[0x1FE] = 0x56u; big_iram[0x1FF] = 0x4Eu;
        CHECK(magisdio_patch_iram_nv(big_iram, sizeof(big_iram), nv, sizeof(nv)));
        CHECK(big_iram[0x1F4] == 0x30u && big_iram[0x1F7] == 0x33u);

        memset(big_iram, 0, sizeof(big_iram));
        big_iram[0x1F0] = 0x54u; big_iram[0x1F1] = 0x53u; big_iram[0x1F2] = 0x56u; big_iram[0x1F3] = 0x4Eu;
        big_iram[0x200] = 0x44u; big_iram[0x201] = 0x45u; big_iram[0x202] = 0x56u; big_iram[0x203] = 0x4Eu;
        CHECK(!magisdio_patch_iram_nv(big_iram, sizeof(big_iram), nv, sizeof(nv)));
    }

    /* Minimum valid iram_len == 12 (TSVN@0, 4B slot, DEVN@8) and non-4B-aligned iram_len == 14 */
    {
        uint8_t tiny_iram[14];
        memset(tiny_iram, 0xCC, sizeof(tiny_iram));
        tiny_iram[0] = 0x54u; tiny_iram[1] = 0x53u; tiny_iram[2] = 0x56u; tiny_iram[3] = 0x4Eu;
        tiny_iram[8] = 0x44u; tiny_iram[9] = 0x45u; tiny_iram[10] = 0x56u; tiny_iram[11] = 0x4Eu;
        CHECK(magisdio_patch_iram_nv(tiny_iram, 12u, nv, sizeof(nv)));
        CHECK(tiny_iram[4] == 0x30u && tiny_iram[7] == 0x33u);
        /* Non-default nv_off > 0x20 (0x28) with non-4B-aligned iram_len == 14 */
        nv[8] = 0x28u; nv[12] = 0x04u;
        nv[0x28] = 0xA1u; nv[0x29] = 0xB2u; nv[0x2A] = 0xC3u; nv[0x2B] = 0xD4u;
        CHECK(magisdio_patch_iram_nv(tiny_iram, 14u, nv, sizeof(nv)));
        CHECK(tiny_iram[4] == 0xA1u && tiny_iram[7] == 0xD4u && tiny_iram[12] == 0xCCu);
        /* Exact nv_off == nv_len (0x20 == 0x20) with nv_sz == 1 rejected */
        nv[8] = 0x20u; nv[12] = 0x01u;
        CHECK(!magisdio_patch_iram_nv(tiny_iram, 12u, nv, 0x20u));
    }
}


static void test_sram_dt_and_chip_id(void)
{
    uint32_t head_len = 0u;
    bool     check_tail = false;
    uint32_t tail_off = 0u;
    uint32_t tail_len = 0u;
    uint32_t off;
    uint32_t steps;

    /* Chip-ID validation (H3) */
    {
        const uint8_t ok_sv[16]    = { 'S','V','6','1','6','0','L','I','T','E',0,0,0,0,0,0 };
        const uint8_t ok_sw[16]    = { 'S','W','T','6','6','2','1','S',' ',0,0,0,0,0,0,0 };
        const uint8_t all_zero[16] = { 0 };
        const uint8_t all_ff[16]   = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
        const uint8_t bad_pfx[16]  = { 'X','Y','1','2','3','4',0 };
        const uint8_t too_short[16]= { 'S','V','6',0 };
        const uint8_t bad_chr[16]  = { 'S','V','6',0x01,'0',0 };

        CHECK(!magisdio_validate_chip_id(NULL, 16u));
        CHECK(!magisdio_validate_chip_id(ok_sv, 3u));
        CHECK(magisdio_validate_chip_id(ok_sv, sizeof(ok_sv)));
        CHECK(magisdio_validate_chip_id(ok_sw, sizeof(ok_sw)));
        CHECK(!magisdio_validate_chip_id(all_zero, sizeof(all_zero)));
        CHECK(!magisdio_validate_chip_id(all_ff, sizeof(all_ff)));
        CHECK(!magisdio_validate_chip_id(bad_pfx, sizeof(bad_pfx)));
        CHECK(!magisdio_validate_chip_id(too_short, sizeof(too_short)));
        CHECK(!magisdio_validate_chip_id(bad_chr, sizeof(bad_chr)));
    }

    /* AHB SRAM range alignment & overflow bounds (M1, L1) */
    CHECK(magisdio_sram_range_valid(SKW_SRAM_DRAM_ADDR, 192996u));
    CHECK(magisdio_sram_range_valid(SKW_SRAM_IRAM_ADDR, 360336u));
    CHECK(magisdio_sram_range_valid(0x00000000u, 0xFFFFFFFCu));
    CHECK(!magisdio_sram_range_valid(0x20200000u, 0u));
    CHECK(!magisdio_sram_range_valid(0x20200002u, 16u));
    CHECK(!magisdio_sram_range_valid(0x20200000u, 14u));
    CHECK(!magisdio_sram_range_valid(0xFFFFFFF0u, 20u));
    CHECK(magisdio_sram_range_valid(0xFFFFFFECu, 16u));

    /* Byte-mode chunk stepping (M1): no wraparound near 0xFFFFFFFC and exact DRAM/IRAM tail chunks */
    CHECK(magisdio_sram_next_chunk(192996u, 0u) == 512u);
    CHECK(magisdio_sram_next_chunk(192996u, 376u * 512u) == 484u);
    CHECK(magisdio_sram_next_chunk(192996u, 192996u) == 0u);
    CHECK(magisdio_sram_next_chunk(360336u, 703u * 512u) == 400u);
    CHECK(magisdio_sram_next_chunk(0xFFFFFFFCu, 0xFFFFFE00u) == 0x1FCu);
    off = 0xFFFFFC00u;
    steps = 0u;
    while (off < 0xFFFFFFFCu) {
        uint32_t c = magisdio_sram_next_chunk(0xFFFFFFFCu, off);
        CHECK(c > 0u && c <= MAGI_SDIO_BLOCK_BYTES);
        off += c;
        steps++;
        CHECK(steps <= 4u);
    }
    CHECK(off == 0xFFFFFFFCu && steps == 2u);

    /* Post-download readback bounds (M2): <16, ==16, >16, invalid */
    CHECK(!magisdio_sram_readback_bounds(0u, 16u, &head_len, &check_tail, &tail_off, &tail_len));
    CHECK(!magisdio_sram_readback_bounds(6u, 16u, &head_len, &check_tail, &tail_off, &tail_len));
    CHECK(!magisdio_sram_readback_bounds(16u, 0u, &head_len, &check_tail, &tail_off, &tail_len));
    CHECK(!magisdio_sram_readback_bounds(16u, 16u, NULL, &check_tail, &tail_off, &tail_len));

    CHECK(magisdio_sram_readback_bounds(4u, 16u, &head_len, &check_tail, &tail_off, &tail_len));
    CHECK(head_len == 4u && !check_tail);
    CHECK(magisdio_sram_readback_bounds(12u, 16u, &head_len, &check_tail, &tail_off, &tail_len));
    CHECK(head_len == 12u && !check_tail);
    CHECK(magisdio_sram_readback_bounds(16u, 16u, &head_len, &check_tail, &tail_off, &tail_len));
    CHECK(head_len == 16u && !check_tail);
    CHECK(magisdio_sram_readback_bounds(512u, 16u, &head_len, &check_tail, &tail_off, &tail_len));
    CHECK(head_len == 16u && check_tail && tail_off == 496u && tail_len == 16u);
    CHECK(magisdio_sram_readback_bounds(192996u, 16u, &head_len, &check_tail, &tail_off, &tail_len));
    CHECK(head_len == 16u && check_tail && tail_off == 192980u && tail_len == 16u);


    /* Additional boundary cases (L3): exact 32-bit wrap-to-zero, offset > total_len / total_len == 0,
     * unaligned window_bytes, all NULL out-pointers, overlapping head/tail (raw_len=20, win=16),
     * and chip-ID 4-byte non-NUL / short space-terminated / dash-underscore-lowercase inputs. */
    {
        const uint8_t ok_exact4[4] = { 'S','V','6','1' };
        const uint8_t ok_punct[16] = { 'S','W','t','6','-','a','_','1',0 };
        const uint8_t short_sp[16] = { 'S','V','6',' ','0','0',0 };

        CHECK(magisdio_validate_chip_id(ok_exact4, sizeof(ok_exact4)));
        CHECK(magisdio_validate_chip_id(ok_punct, sizeof(ok_punct)));
        CHECK(!magisdio_validate_chip_id(short_sp, sizeof(short_sp)));

        CHECK(!magisdio_sram_range_valid(0xFFFFFFF0u, 16u));
        CHECK(magisdio_sram_next_chunk(0u, 0u) == 0u);
        CHECK(magisdio_sram_next_chunk(16u, 20u) == 0u);

        CHECK(!magisdio_sram_readback_bounds(16u, 6u, &head_len, &check_tail, &tail_off, &tail_len));
        CHECK(!magisdio_sram_readback_bounds(16u, 16u, &head_len, NULL, &tail_off, &tail_len));
        CHECK(!magisdio_sram_readback_bounds(16u, 16u, &head_len, &check_tail, NULL, &tail_len));
        CHECK(!magisdio_sram_readback_bounds(16u, 16u, &head_len, &check_tail, &tail_off, NULL));

        CHECK(magisdio_sram_readback_bounds(20u, 16u, &head_len, &check_tail, &tail_off, &tail_len));
        CHECK(head_len == 16u && check_tail && tail_off == 4u && tail_len == 16u);
    }

    /* CCCR IEN / INT_EXT / SRAM ADDR CMD52 encodings */
    CHECK(magisdio_cmd52_arg(true, 0u, false, SKW_FN0_CCCR_IEN_REG, 0x03u) == 0x80000803u);
    CHECK(magisdio_cmd52_arg(true, 0u, false, SKW_FN0_CCCR_INT_EXT_REG, 0x02u) == 0x80002C02u);
    CHECK(magisdio_cmd52_arg(true, 0u, false, SKW_FN0_SRAM_ADDR0_REG, 0x00u) == 0x8002B800u);
    CHECK(magisdio_cmd52_arg(true, 0u, false, SKW_FN0_SRAM_ADDR3_REG, 0x20u) == 0x8002BE20u);
}

int main(void)
{
    test_cmd52_cmd53_and_cis();
    test_port_isolation();
    test_packet_framing_and_sdma_batch();
    test_service_refcounting();
    test_iram_nv_patching();
    test_sram_dt_and_chip_id();
    printf("magisdio_test: PASS\n");
    return 0;
}
