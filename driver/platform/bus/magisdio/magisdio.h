/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room RK3562 Synopsys DW-MSHC SDIO (0xFF890000) + SeekWave SWT6621S (1FFE:6621)
 * register definitions, CMD52/CMD53 encoders, CIS parser, packet framing, and service
 * reference-counting state machine (pure C11, host unit-testable).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "../../../contract/magi_sdio_iface.h"

/* Synopsys DesignWare Mobile Storage Host Controller (DW-MSHC @ 0xFF890000). */
#define DWMMC_CTRL            0x000u
#define DWMMC_PWREN           0x004u
#define DWMMC_CLKDIV          0x008u
#define DWMMC_CLKSRC          0x00Cu
#define DWMMC_CLKENA          0x010u
#define DWMMC_TMOUT           0x014u
#define DWMMC_CTYPE           0x018u
#define DWMMC_BLKSIZ          0x01Cu
#define DWMMC_BYTCNT          0x020u
#define DWMMC_INTMASK         0x024u
#define DWMMC_CMDARG          0x028u
#define DWMMC_CMD             0x02Cu
#define DWMMC_RESP0           0x030u
#define DWMMC_MINTSTS         0x040u
#define DWMMC_RINTSTS         0x044u
#define DWMMC_STATUS          0x048u
#define DWMMC_FIFOTH          0x04Cu
#define DWMMC_VERID           0x06Cu
#define DWMMC_DATA            0x200u

#define DWMMC_CTRL_INT_ENABLE (1u << 4)
#define DWMMC_CMD_START       (1u << 31)
#define DWMMC_CMD_USE_HOLD    (1u << 29)
#define DWMMC_CMD_UPD_CLK     (1u << 21)
#define DWMMC_CMD_INIT        (1u << 15)
#define DWMMC_CMD_WAIT_PRV    (1u << 13)
#define DWMMC_CMD_WRITE       (1u << 10)
#define DWMMC_CMD_DATA_EXP    (1u << 9)
#define DWMMC_CMD_CHK_CRC     (1u << 8)
#define DWMMC_CMD_RESP_EXP    (1u << 6)

#define DWMMC_INT_CD          (1u << 2)
#define DWMMC_INT_DTO         (1u << 3)
#define DWMMC_INT_SDIO        (1u << 16)
#define DWMMC_INT_ERR_MASK    0xBFC2u

/* RK3562 PERICRU (0xFF130000), GPIO1_IOC (0xFF060000), GPIO0 (0xFF260000). */
#define RK3562_SDMMC1_PHYS          0xFF890000ULL
#define RK3562_PERICRU_PHYS         0xFF130000ULL
#define RK3562_PERICLKSEL_CON17     0x0144u
#define RK3562_PERIGATE_CON04       0x0310u
#define RK3562_PERISOFTRST_CON04    0x0410u
#define RK3562_GPIO1_IOC_PHYS       0xFF060000ULL
#define RK3562_GPIO1C_IOMUX_SEL_L   0x0010u
#define RK3562_GPIO1C_IOMUX_SEL_H   0x0014u
#define RK3562_GPIO1C_PULL          0x0088u
#define RK3562_GPIO0_PHYS           0xFF260000ULL
#define RK_GPIO_DR_L                0x0000u
#define RK_GPIO_DR_H                0x0004u
#define RK_GPIO_DDR_L               0x0008u
#define RK_GPIO_DDR_H               0x000Cu

/* SeekWave SWT6621S SDIO identity, pins, and Function 1 registers. */
#define SKW6621S_SDIO_VENDOR_ID     0x1FFEu
#define SKW6621S_SDIO_DEVICE_ID     0x6621u
#define SKW_WIFI_VBAT_PIN           0u   /* GPIO0_A0 */
#define SKW_WIFI_RST_PIN            11u  /* GPIO0_B3 */
#define SKW_WIFI_HOST_WAKE_PIN      12u  /* GPIO0_B4 */
#define SKW_BT_WAKE_PIN             23u  /* GPIO0_C7 */

#define SKW_FN1_DATA_FIFO_REG       0x000Fu
#define SKW_FN1_RX_LEN_LO_REG       0x0108u
#define SKW_FN1_RX_LEN_HI_REG       0x0109u
#define SKW_FN1_RX_STATUS_REG       0x010Au
#define SKW_FN1_SRAM_ADDR0_REG      0x015Cu
#define SKW_FN1_SRAM_ADDR1_REG      0x015Du
#define SKW_FN1_SRAM_ADDR2_REG      0x015Eu
#define SKW_FN1_SRAM_ADDR3_REG      0x015Fu
#define SKW_FN1_CP_SVC_CTRL_REG     0x0160u
#define SKW_FN1_CP_BOOT_KICK_REG    0x0161u

#define SKW_CP_SVC_BIT_WIFI         0x01u
#define SKW_CP_SVC_BIT_BT           0x02u

#define MAGI_SDIO_PKT_HDR_BYTES     4u
#define MAGI_SDIO_BLOCK_BYTES       512u
#define MAGI_SDIO_MAX_FRAME_BYTES   (((MAGI_SDIO_PKT_HDR_BYTES + MAGI_SDIO_MAX_PACKET_BYTES) + \
                                      (MAGI_SDIO_BLOCK_BYTES - 1u)) & ~(MAGI_SDIO_BLOCK_BYTES - 1u))

/* Service reference-counting state (pure C11, host unit-testable). */
typedef struct magisdio_svc_state {
    uint32_t refcount[MagiSdioServiceCount];
} magisdio_svc_state_t;

/* SDIO CMD52 / CMD53 argument encoders (SDIO Physical Layer Simplified Spec v3.0). */
uint32_t magisdio_cmd52_arg(bool write, uint8_t fn, bool raw, uint32_t reg_addr, uint8_t data);
uint32_t magisdio_cmd53_arg(bool write, uint8_t fn, bool block_mode, bool incr_addr, uint32_t reg_addr, uint16_t count);

/* Parse SDIO CISTPL_MANFID (tuple 0x20) from a CIS byte stream. */
bool magisdio_parse_cis_manfid(const uint8_t * cis, uint32_t cis_len, uint16_t * out_vid, uint16_t * out_pid);

/* Check whether a logical port is permitted for a child PDO's port mask. */
bool magisdio_port_allowed(uint32_t allowed_mask, uint8_t port);

/* Encode a SeekWave logical-port packet with 4-byte LE header and zeroed alignment/block padding.
 * Returns total encoded byte length (> 0) on success, or 0 on invalid parameters / insufficient out_cap. */
uint32_t magisdio_frame_encode(
    uint8_t port,
    uint8_t flags,
    const uint8_t * payload,
    uint32_t payload_len,
    uint8_t * out_buf,
    uint32_t out_cap,
    bool pad_block_512);

/* Decode a SeekWave logical-port packet frame. Returns true if header and bounds are valid. */
bool magisdio_frame_decode(
    const uint8_t * frame,
    uint32_t frame_len,
    uint8_t * out_port,
    uint8_t * out_flags,
    const uint8_t ** out_payload,
    uint32_t * out_payload_len);

/* Update service refcount. Sets *out_hw_toggle=true only on 0->1 or 1->0 transitions. */
bool magisdio_svc_update(
    magisdio_svc_state_t * state,
    MAGI_SDIO_SERVICE service,
    bool enable,
    bool * out_hw_toggle,
    bool * out_hw_enabled);

/* Compute the CP service control register byte (BIT0=Wi-Fi, BIT1=BT) from current refcounts. */
uint8_t magisdio_svc_mask(const magisdio_svc_state_t * state);
