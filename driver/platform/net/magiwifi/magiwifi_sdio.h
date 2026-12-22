/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room RK3562 Synopsys DW-MSHC SDIO (0xFF890000) + SeekWave SKW6621S (1FFE:6621)
 * Wi-Fi 6 register, CMD52/CMD53 encoder, and CIS tuple parser definitions.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Synopsys DesignWare Mobile Storage Host Controller (DW-MSHC @ 0xFF890000). */
#define DWMMC_CTRL         0x000u
#define DWMMC_PWREN        0x004u
#define DWMMC_CLKDIV       0x008u
#define DWMMC_CLKSRC       0x00Cu
#define DWMMC_CLKENA       0x010u
#define DWMMC_TMOUT        0x014u
#define DWMMC_CTYPE        0x018u
#define DWMMC_BLKSIZ       0x01Cu
#define DWMMC_BYTCNT       0x020u
#define DWMMC_INTMASK      0x024u
#define DWMMC_CMDARG       0x028u
#define DWMMC_CMD          0x02Cu
#define DWMMC_RESP0        0x030u
#define DWMMC_RINTSTS      0x044u
#define DWMMC_STATUS       0x048u
#define DWMMC_FIFOTH       0x04Cu
#define DWMMC_DATA         0x200u

#define DWMMC_CMD_START    (1u << 31)
#define DWMMC_CMD_USE_HOLD (1u << 29)
#define DWMMC_CMD_UPD_CLK  (1u << 21)
#define DWMMC_CMD_DATA_EXP (1u << 9)
#define DWMMC_CMD_WRITE    (1u << 10)
#define DWMMC_CMD_RESP_EXP (1u << 6)
#define DWMMC_CMD_CHK_CRC  (1u << 8)

/* SeekWave SKW6621S SDIO identity & power-sequence GPIO pins (verified in rk-kernel.dtb). */
#define SKW6621S_SDIO_VENDOR_ID  0x1FFEu
#define SKW6621S_SDIO_DEVICE_ID  0x6621u
#define RK_GPIO0_BASE_ADDR       0xFF260000ULL
#define SKW_WIFI_VBAT_PIN        0u  /* GPIO0_A0 */
#define SKW_WIFI_RST_PIN         11u /* GPIO0_B3 */
#define SKW_WIFI_HOST_WAKE_PIN   12u /* GPIO0_B4 */

/* SDIO CMD52 / CMD53 argument encoders (SDIO Physical Layer Simplified Spec v3.0). */
uint32_t magi_sdio_cmd52_arg(bool write, uint8_t fn, bool raw, uint32_t reg_addr, uint8_t data);
uint32_t magi_sdio_cmd53_arg(bool write, uint8_t fn, bool block_mode, bool incr_addr, uint32_t reg_addr, uint16_t count);

/* Parse SDIO CISTPL_MANFID (tuple 0x20) from a CIS byte stream. */
bool magi_sdio_parse_cis_manfid(const uint8_t * cis, uint32_t cis_len, uint16_t * out_vid, uint16_t * out_pid);
