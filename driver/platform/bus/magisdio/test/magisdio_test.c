/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../magisdio.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_cmd52_cmd53_and_cis(void)
{
    uint32_t c52 = magisdio_cmd52_arg(true, 1u, false, 0x0161u, 0x01u);
    assert((c52 & (1u << 31)) != 0u);
    assert(((c52 >> 28) & 7u) == 1u);
    assert(((c52 >> 9) & 0x1FFFFu) == 0x0161u);
    assert((c52 & 0xFFu) == 0x01u);

    uint32_t c53 = magisdio_cmd53_arg(true, 1u, true, false, SKW_FN1_DATA_FIFO_REG, 32u);
    assert((c53 & (1u << 31)) != 0u);
    assert(((c53 >> 28) & 7u) == 1u);
    assert((c53 & (1u << 27)) != 0u);
    assert((c53 & (1u << 26)) == 0u);
    assert(((c53 >> 9) & 0x1FFFFu) == SKW_FN1_DATA_FIFO_REG);
    assert((c53 & 0x1FFu) == 32u);

    /* Valid CIS with CISTPL_MANFID (0x20): SeekWave 1FFE:6621 */
    const uint8_t cis_ok[] = {
        0x00u,
        0x21u, 0x02u, 0x0Cu, 0x00u,
        0x20u, 0x04u, 0xFEu, 0x1Fu, 0x21u, 0x66u,
        0xFFu
    };
    uint16_t vid = 0u, pid = 0u;
    assert(magisdio_parse_cis_manfid(cis_ok, sizeof(cis_ok), &vid, &pid));
    assert(vid == SKW6621S_SDIO_VENDOR_ID && pid == SKW6621S_SDIO_DEVICE_ID);

    /* Truncated / boundary / missing CIS must fail closed without overflow */
    const uint8_t cis_trunc[] = { 0x20u, 0x04u, 0xFEu, 0x1Fu };
    const uint8_t cis_one[] = { 0x00u };
    const uint8_t cis_two[] = { 0x00u, 0x00u };
    assert(!magisdio_parse_cis_manfid(cis_trunc, sizeof(cis_trunc), &vid, &pid));
    assert(!magisdio_parse_cis_manfid(cis_one, 0u, &vid, &pid));
    assert(!magisdio_parse_cis_manfid(cis_one, sizeof(cis_one), &vid, &pid));
    assert(!magisdio_parse_cis_manfid(cis_two, sizeof(cis_two), &vid, &pid));
    assert(!magisdio_parse_cis_manfid(NULL, 0u, &vid, &pid));
}

static void test_port_isolation(void)
{
    /* Wi-Fi PDO may only access ports 1, 4, 6 */
    assert(magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_WIFI_CMD));
    assert(magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_WIFI_DATA0));
    assert(magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_WIFI_DATA1));
    assert(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_BT_CMD));
    assert(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_BT_AUDIO));
    assert(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_BT_DATA));
    assert(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_PORT_LOOPCHECK));
    assert(!magisdio_port_allowed(MAGI_SDIO_WIFI_PORT_MASK, MAGI_SDIO_MAX_PORTS));

    /* BT PDO may only access ports 2, 3, 5 */
    assert(magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_BT_CMD));
    assert(magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_BT_AUDIO));
    assert(magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_BT_DATA));
    assert(!magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_WIFI_CMD));
    assert(!magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_WIFI_DATA0));
    assert(!magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_WIFI_DATA1));
    assert(!magisdio_port_allowed(MAGI_SDIO_BT_PORT_MASK, MAGI_SDIO_PORT_CP_LOG));
    assert((MAGI_SDIO_WIFI_PORT_MASK & MAGI_SDIO_BT_PORT_MASK) == 0u);
}

static void test_packet_framing(void)
{
    uint8_t payload[5] = { 0x01u, 0x03u, 0x0Cu, 0x00u, 0xAAu };
    uint8_t frame[MAGI_SDIO_MAX_FRAME_BYTES];
    uint8_t port = 0u, flags = 0u;
    const uint8_t * dec_payload = NULL;
    uint32_t dec_len = 0u;
    uint32_t enc_len;

    memset(frame, 0xCC, sizeof(frame));
    enc_len = magisdio_frame_encode(
        MAGI_SDIO_PORT_BT_CMD,
        MAGI_SDIO_PKT_FLAG_EOF,
        payload,
        sizeof(payload),
        frame,
        sizeof(frame),
        false);
    assert(enc_len == 12u); /* 4B header + 5B payload -> 4B aligned = 12B */
    assert(frame[9] == 0u && frame[10] == 0u && frame[11] == 0u); /* padding zeroed */

    assert(magisdio_frame_decode(frame, enc_len, &port, &flags, &dec_payload, &dec_len));
    assert(port == MAGI_SDIO_PORT_BT_CMD);
    assert(flags == MAGI_SDIO_PKT_FLAG_EOF);
    assert(dec_len == sizeof(payload));
    assert(memcmp(dec_payload, payload, sizeof(payload)) == 0);

    /* Block-padded 512B encode */
    enc_len = magisdio_frame_encode(
        MAGI_SDIO_PORT_WIFI_DATA0,
        MAGI_SDIO_PKT_FLAG_EOF,
        payload,
        sizeof(payload),
        frame,
        sizeof(frame),
        true);
    assert(enc_len == 512u);
    assert(frame[511] == 0u);
    assert(magisdio_frame_decode(frame, enc_len, &port, &flags, &dec_payload, &dec_len));
    assert(port == MAGI_SDIO_PORT_WIFI_DATA0 && dec_len == sizeof(payload));

    /* Reject invalid encode/decode cases */
    assert(magisdio_frame_encode(MAGI_SDIO_MAX_PORTS, 0u, payload, 5u, frame, sizeof(frame), false) == 0u);
    assert(magisdio_frame_encode(MAGI_SDIO_PORT_BT_CMD, 0u, payload, 0u, frame, sizeof(frame), false) == 0u);
    assert(magisdio_frame_encode(MAGI_SDIO_PORT_BT_CMD, 0u, payload, MAGI_SDIO_MAX_PACKET_BYTES + 1u, frame, sizeof(frame), false) == 0u);
    assert(magisdio_frame_encode(MAGI_SDIO_PORT_BT_CMD, 0u, payload, 5u, frame, 8u, false) == 0u);

    frame[0] = 0xFFu; frame[1] = 0x0Fu; frame[2] = MAGI_SDIO_PORT_BT_CMD; frame[3] = 0u;
    assert(!magisdio_frame_decode(frame, 16u, &port, &flags, &dec_payload, &dec_len));
    frame[0] = 0x04u; frame[1] = 0x00u; frame[2] = MAGI_SDIO_MAX_PORTS; frame[3] = 0u;
    assert(!magisdio_frame_decode(frame, 16u, &port, &flags, &dec_payload, &dec_len));
}

static void test_service_refcounting(void)
{
    magisdio_svc_state_t st;
    bool hw_toggle = false, hw_en = false;

    memset(&st, 0, sizeof(st));
    assert(magisdio_svc_mask(&st) == 0u);

    /* Underflow rejected */
    assert(!magisdio_svc_update(&st, MagiSdioServiceWifi, false, &hw_toggle, &hw_en));

    /* Wi-Fi 0 -> 1 toggles HW on */
    assert(magisdio_svc_update(&st, MagiSdioServiceWifi, true, &hw_toggle, &hw_en));
    assert(hw_toggle && hw_en);
    assert(magisdio_svc_mask(&st) == SKW_CP_SVC_BIT_WIFI);

    /* Wi-Fi 1 -> 2 does not re-toggle HW */
    assert(magisdio_svc_update(&st, MagiSdioServiceWifi, true, &hw_toggle, &hw_en));
    assert(!hw_toggle && hw_en);

    /* BT 0 -> 1 toggles BT on independently */
    assert(magisdio_svc_update(&st, MagiSdioServiceBt, true, &hw_toggle, &hw_en));
    assert(hw_toggle && hw_en);
    assert(magisdio_svc_mask(&st) == (SKW_CP_SVC_BIT_WIFI | SKW_CP_SVC_BIT_BT));

    /* BT 1 -> 0 turns BT off while Wi-Fi remains enabled */
    assert(magisdio_svc_update(&st, MagiSdioServiceBt, false, &hw_toggle, &hw_en));
    assert(hw_toggle && !hw_en);
    assert(magisdio_svc_mask(&st) == SKW_CP_SVC_BIT_WIFI);

    /* Wi-Fi 2 -> 1 keeps Wi-Fi on; 1 -> 0 turns Wi-Fi off */
    assert(magisdio_svc_update(&st, MagiSdioServiceWifi, false, &hw_toggle, &hw_en));
    assert(!hw_toggle && hw_en);
    assert(magisdio_svc_update(&st, MagiSdioServiceWifi, false, &hw_toggle, &hw_en));
    assert(hw_toggle && !hw_en);
    assert(magisdio_svc_mask(&st) == 0u);
}

int main(void)
{
    test_cmd52_cmd53_and_cis();
    test_port_isolation();
    test_packet_framing();
    test_service_refcounting();
    printf("magisdio_test: PASS\n");
    return 0;
}
