/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room hardware register and SCSI/ADMA2 definitions for Rockchip RK3562
 * Synopsys DWCMSHC internal eMMC controller (0xFF870000) + PERI_CRU cclk_emmc (0xFF130148).
 *
 * All register offsets and clock/DLL values were verified live on DOOGEE U10 silicon (E04, M26).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Standard SDHCI register offsets (0x000..0x0FF). */
#define SDHCI_DMA_ADDRESS             0x000u
#define SDHCI_BLOCK_SIZE              0x004u
#define SDHCI_BLOCK_COUNT             0x006u
#define SDHCI_ARGUMENT                0x008u
#define SDHCI_TRANSFER_MODE           0x00Cu
#define SDHCI_COMMAND                 0x00Eu
#define SDHCI_RESPONSE0               0x010u
#define SDHCI_RESPONSE1               0x014u
#define SDHCI_RESPONSE2               0x018u
#define SDHCI_RESPONSE3               0x01Cu
#define SDHCI_BUFFER_DATA_PORT        0x020u
#define SDHCI_PRESENT_STATE           0x024u
#define SDHCI_HOST_CONTROL1           0x028u
#define SDHCI_POWER_CONTROL           0x029u
#define SDHCI_BLOCK_GAP_CONTROL       0x02Au
#define SDHCI_CLOCK_CONTROL           0x02Cu
#define SDHCI_TIMEOUT_CONTROL         0x02Eu
#define SDHCI_SOFTWARE_RESET          0x02Fu
#define SDHCI_INT_STATUS              0x030u
#define SDHCI_ERR_INT_STATUS          0x032u
#define SDHCI_INT_STATUS_ENABLE       0x034u
#define SDHCI_ERR_INT_STATUS_ENABLE   0x036u
#define SDHCI_INT_SIGNAL_ENABLE       0x038u
#define SDHCI_ERR_INT_SIGNAL_ENABLE   0x03Au
#define SDHCI_HOST_CONTROL2           0x03Eu
#define SDHCI_CAPABILITIES0           0x040u
#define SDHCI_CAPABILITIES1           0x044u
#define SDHCI_ADMA_ERROR              0x054u
#define SDHCI_ADMA_ADDRESS_LO         0x058u
#define SDHCI_ADMA_ADDRESS_HI         0x05Cu
#define SDHCI_P_VENDOR_SPECIFIC_AREA  0x0E8u
#define SDHCI_HOST_VERSION            0x0FEu

/* Synopsys DWCMSHC vendor registers (base = vendor_ptr, 0x500 on RK3562). */
#define DWCMSHC_HOST_CTRL3_OFF        0x008u
#define DWCMSHC_EMMC_CTRL_OFF         0x02Cu
#define DWCMSHC_CARD_IS_EMMC          (1u << 0)
#define DWCMSHC_EMMC_RST_N            (1u << 2)
#define DWCMSHC_EMMC_RST_N_OE         (1u << 3)

/* RK3562 DWCMSHC DLL bypass registers (<= 52 MHz SDR, verified in E04 M26). */
#define RK3562_DLL_CTRL               0x800u
#define RK3562_DLL_RXCLK              0x804u
#define RK3562_DLL_TXCLK              0x808u
#define RK3562_DLL_STRBIN             0x80Cu
#define RK3562_DLL_CMDOUT             0x810u

#define RK3562_DLL_CTRL_BYPASS        0x01000001u
#define RK3562_DLL_RXCLK_ORI_GATE     0x80000000u
#define RK3562_DLL_STRBIN_BYPASS      0x0C000000u

/* RK3562 PERI_CRU cclk_emmc register (0xFF130148, offset 0x148 inside 0xFF130000 page). */
#define RK3562_PERI_CRU_PAGE_BASE     0xFF130000ULL
#define RK3562_PERI_CRU_CCLK_EMMC_OFF 0x0148u
#define RK3562_CRU_CCLK_EMMC_400KHZ   0xC0FF803Bu /* 24 MHz XIN_OSC / 60 */
#define RK3562_CRU_CCLK_EMMC_24MHZ    0xC0FF8000u /* 24 MHz XIN_OSC / 1  */

/* Present State bits (0x24). */
#define SDHCI_PRES_CMD_INHIBIT        (1u << 0)
#define SDHCI_PRES_DAT_INHIBIT        (1u << 1)
#define SDHCI_PRES_BUF_WR_EN          (1u << 10)
#define SDHCI_PRES_BUF_RD_EN          (1u << 11)

/* Host Control 1 bits (0x28). */
#define SDHCI_HCTL1_BUS_WIDTH_4       (1u << 1)
#define SDHCI_HCTL1_HIGH_SPEED        (1u << 2)
#define SDHCI_HCTL1_DMA_SDMA          (0u << 3)
#define SDHCI_HCTL1_DMA_ADMA2_32      (2u << 3)
#define SDHCI_HCTL1_BUS_WIDTH_8       (1u << 5)

/* Power / Clock / Reset bits. */
#define SDHCI_PWR_BUS_POWER           (1u << 0)
#define SDHCI_PWR_30V                 (6u << 1)
#define SDHCI_PWR_33V                 (7u << 1)
#define SDHCI_CLK_INT_EN              (1u << 0)
#define SDHCI_CLK_INT_STABLE          (1u << 1)
#define SDHCI_CLK_SDCLK_EN            (1u << 2)
#define SDHCI_RST_ALL                 (1u << 0)
#define SDHCI_RST_CMD                 (1u << 1)
#define SDHCI_RST_DAT                 (1u << 2)

/* Transfer Mode bits (0x0C). */
#define SDHCI_TRNS_DMA                (1u << 0)
#define SDHCI_TRNS_BLK_CNT_EN         (1u << 1)
#define SDHCI_TRNS_AUTO_CMD12         (1u << 2)
#define SDHCI_TRNS_READ               (1u << 4)
#define SDHCI_TRNS_MULTI              (1u << 5)

/* Command register bits (0x0E). */
#define SDHCI_CMD_RESP_NONE           0x00u
#define SDHCI_CMD_RESP_LONG           0x01u
#define SDHCI_CMD_RESP_SHORT          0x02u
#define SDHCI_CMD_RESP_SHORT_BUSY     0x03u
#define SDHCI_CMD_CRC                 0x08u
#define SDHCI_CMD_INDEX               0x10u
#define SDHCI_CMD_DATA                0x20u
#define SDHCI_MAKE_CMD(c, f)          ((uint16_t)((((c) & 0x3Fu) << 8) | ((f) & 0xFFu)))

/* Normal / Error Interrupt Status bits (0x30 / 0x32). */
#define SDHCI_INT_CMD_COMPLETE        (1u << 0)
#define SDHCI_INT_XFER_COMPLETE       (1u << 1)
#define SDHCI_INT_DMA_INT             (1u << 3)
#define SDHCI_INT_BUF_WR_READY        (1u << 4)
#define SDHCI_INT_BUF_RD_READY        (1u << 5)
#define SDHCI_INT_ERROR               (1u << 15)

/* JEDEC eMMC command indices. */
#define EMMC_CMD_GO_IDLE_STATE        0u
#define EMMC_CMD_SEND_OP_COND         1u
#define EMMC_CMD_ALL_SEND_CID         2u
#define EMMC_CMD_SET_RELATIVE_ADDR    3u
#define EMMC_CMD_SWITCH               6u
#define EMMC_CMD_SELECT_CARD          7u
#define EMMC_CMD_SEND_EXT_CSD         8u
#define EMMC_CMD_SEND_CSD             9u
#define EMMC_CMD_STOP_TRANSMISSION    12u
#define EMMC_CMD_SEND_STATUS          13u
#define EMMC_CMD_SET_BLOCKLEN         16u
#define EMMC_CMD_READ_SINGLE_BLOCK    17u
#define EMMC_CMD_READ_MULTIPLE_BLOCK  18u
#define EMMC_CMD_WRITE_SINGLE_BLOCK   24u
#define EMMC_CMD_WRITE_MULTIPLE_BLOCK 25u

/* eMMC EXT_CSD byte offsets & SWITCH helper. */
#define EMMC_EXT_CSD_FLUSH_CACHE      32u
#define EMMC_EXT_CSD_BUS_WIDTH        183u
#define EMMC_EXT_CSD_HS_TIMING        185u
#define EMMC_EXT_CSD_DEVICE_TYPE      196u
#define EMMC_EXT_CSD_SEC_COUNT        212u
#define EMMC_SWITCH_WRITE_BYTE(idx, val) \
    ((3u << 24) | (((uint32_t)(idx) & 0xFFu) << 16) | (((uint32_t)(val) & 0xFFu) << 8) | 1u)

#define RK3562_EMMC_SECTOR_SIZE       512u
#define RK3562_EMMC_MAX_XFER_BYTES    65536u
#define RK3562_EMMC_MAX_SECTORS_PER_IO (RK3562_EMMC_MAX_XFER_BYTES / RK3562_EMMC_SECTOR_SIZE)

/* ADMA2 32-bit descriptor (8 bytes per entry). */
#define ADMA2_ATTR_VALID              (1u << 0)
#define ADMA2_ATTR_END                (1u << 1)
#define ADMA2_ATTR_INT                (1u << 2)
#define ADMA2_ATTR_ACT_TRAN           (2u << 4)
#define ADMA2_MAX_DESC_BYTES          65536u

typedef struct rk3562_adma2_desc32 {
    uint16_t attr;
    uint16_t len;   /* 0 encodes 65536 bytes per SDHCI 3.0 spec */
    uint32_t addr;
} rk3562_adma2_desc32_t;

typedef struct rk3562_sg_seg {
    uint64_t phys_addr;
    uint32_t length;
} rk3562_sg_seg_t;

typedef enum rk3562_scsi_action {
    RK3562_SCSI_ACT_COMPLETE_OK = 0,
    RK3562_SCSI_ACT_READ_BLOCKS,
    RK3562_SCSI_ACT_WRITE_BLOCKS,
    RK3562_SCSI_ACT_FLUSH_CACHE,
    RK3562_SCSI_ACT_CHECK_COND_INVALID_OP,
    RK3562_SCSI_ACT_CHECK_COND_LBA_OOR
} rk3562_scsi_action_t;

typedef struct rk3562_scsi_decode {
    rk3562_scsi_action_t action;
    uint64_t             lba;
    uint32_t             sector_count;
    uint32_t             reply_bytes;
} rk3562_scsi_decode_t;

/* Pure-C11 helpers implemented in rk3562emmc_scsi.c (host-tested + linked into rk3562emmc.sys). */
uint64_t rk3562_emmc_parse_ext_csd_sectors(const uint8_t ext_csd[512]);

uint32_t rk3562_emmc_build_adma2_32(
    const rk3562_sg_seg_t * segs,
    uint32_t seg_count,
    rk3562_adma2_desc32_t * out_descs,
    uint32_t max_descs);

bool rk3562_emmc_decode_scsi(
    const uint8_t * cdb,
    uint32_t cdb_len,
    uint64_t total_sectors,
    uint8_t * data_buf,
    uint32_t data_len,
    rk3562_scsi_decode_t * out);
