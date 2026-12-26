/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room RK3562 Synopsys DW-MSHC SDIO (0xFF890000) + SeekWave SWT6621S (1FFE:6621,
 * SV6160LITE SDIO2) register definitions, CMD52/CMD53 encoders, CIS parser, SDIO2 packet
 * framing/demux, and CP service reference-counting state machine (pure C11, host-testable).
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
#define DWMMC_VERID           0x06Cu
#define DWMMC_DATA            0x200u

#define DWMMC_STATUS_DATA_BUSY (1u << 9)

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
#define RK3562_GPIO1D_IOMUX_SEL_L   0x0018u
#define RK3562_GPIO1C_PULL          0x0088u
#define RK3562_GPIO1D_PULL          0x008Cu
#define RK3562_GPIO0_IOC_PHYS       0xFF080000ULL
#define RK3562_GPIO0A_IOMUX_SEL_L   0x0000u
#define RK3562_GPIO0B_IOMUX_SEL_L   0x0008u
#define RK3562_GPIO0B_IOMUX_SEL_H   0x000Cu
#define RK3562_GPIO0C_IOMUX_SEL_H   0x0014u
#define RK3562_GPIO0_PHYS           0xFF260000ULL
#define RK_GPIO_DR_L                0x0000u
#define RK_GPIO_DR_H                0x0004u
#define RK_GPIO_DDR_L               0x0008u
#define RK_GPIO_DDR_H               0x000Cu
#define RK_GPIO_EXT_PORT            0x0070u

/* SeekWave SWT6621S (SV6160LITE) SDIO identity, pins, and Function 0 / Function 1 registers. */
#define SKW6621S_SDIO_VENDOR_ID     0x1FFEu
#define SKW6621S_SDIO_DEVICE_ID     0x6621u
#define SKW_WIFI_VBAT_PIN           0u   /* GPIO0_A0 */
#define SKW_WIFI_RST_PIN            11u  /* GPIO0_B3 */
#define SKW_WIFI_HOST_WAKE_PIN      12u  /* GPIO0_B4 (hst_wak_wf, AP->CP wake) */
#define SKW_WIFI_CP_WAKE_PIN        21u  /* GPIO0_C5 (wf_wak_hst, CP->AP external RX IRQ) */
#define SKW_BT_WAKE_PIN             23u  /* GPIO0_C7 */

/* Function 0 (CCCR / FBR1 / vendor control registers, accessed via CMD52 Fn0). */
#define SKW_FN0_CCCR_IEN_REG        0x0004u
#define SKW_FN0_CCCR_INT_PEND_REG   0x0005u
#define SKW_FN0_CCCR_IO_ABORT_REG   0x0006u
#define SKW_FN0_CCCR_BUS_IF_REG     0x0007u
#define SKW_FN0_CCCR_INT_EXT_REG    0x0016u
#define SKW_FN0_SRAM_ADDR0_REG      0x015Cu
#define SKW_FN0_SRAM_ADDR1_REG      0x015Du
#define SKW_FN0_SRAM_ADDR2_REG      0x015Eu
#define SKW_FN0_SRAM_ADDR3_REG      0x015Fu
#define SKW_FN0_CP_DL_DONE_REG      0x0160u
#define SKW_FN0_CP_GPIO_CFG_REG     0x0161u
#define SKW_FN0_CP_MEM_PWR_SEL_REG  0x0164u
#define SKW_FN0_CP_DMA_TYPE_REG     0x0165u
#define SKW_FN0_CP_NOSLEEP_REG      0x0167u
#define SKW_FN0_CP_MEM_PWR_ACK_REG  0x0180u
#define SKW_FN0_CP_IRQ_SEQ_REG      0x0181u
#define SKW_FN0_CP_GPIO_STS_REG     0x0182u
#define SKW_FN0_CP_SVC_CMD_REG      0x01B0u

/* Function 1 CMD53 transfer addresses. */
#define SKW_FN1_SRAM_FIFO_REG       0x000Fu /* incr_addr=true: CP SRAM read/write & FW download */
#define SKW_FN1_SDMA_FIFO_REG       0x0020u /* incr_addr=false: runtime SDMA packet TX/RX */

/* CP shared SRAM addresses on SV6160LITE / SWT6621S. */
#define SKW_SRAM_CHIP_ID_ADDR       0x40000000u
#define SKW_SRAM_SVC_EN_ADDR        0x40100000u
#define SKW_SRAM_SMEM_PWR_ADDR      0x40108000u
#define SKW_SRAM_IRAM_ADDR          0x00100000u
#define SKW_SRAM_DRAM_ADDR          0x20200000u
#define SKW_SRAM_AON_TICK_ADDR      0x40100508u
#define SKW_SRAM_BOOT_TRACE0_ADDR   0x40102000u
#define SKW_SRAM_MAIN_STAGE_ADDR    0x001074D4u /* DOOGEE U10 SWT6621S IRAM diag checkpoint (read-only on timeout) */

/* CP service command register (Fn0 0x01B0) bits. */
#define SKW_CP_SVC_CMD_WIFI_START   0x01u
#define SKW_CP_SVC_CMD_WIFI_STOP    0x02u
#define SKW_CP_SVC_CMD_BT_START     0x04u
#define SKW_CP_SVC_CMD_BT_STOP      0x08u
#define SKW_CP_SVC_CMD_MEM_POWERON  0x40u

#define SKW_CP_MEM_SEL_WIFI         0x02u
#define SKW_CP_MEM_SEL_BT           0x03u

#define SKW_CP_SVC_BIT_WIFI         0x01u
#define SKW_CP_SVC_BIT_BT           0x02u

/* SDIO2 packet framing and SDMA batch geometry (SV6160LITE: slot=1536B, blk=512B). */
#define MAGI_SDIO_PKT_HDR_BYTES     4u
#define MAGI_SDIO_PKT_EOF_BYTES     4u
#define MAGI_SDIO_UCOM_HDR_BYTES    12u
#define MAGI_SDIO_SDIO2_SLOT_BYTES  1536u
#define MAGI_SDIO_WIFI_DATA_ALIGN   256u
#define MAGI_SDIO_BLOCK_BYTES       512u
/* 64 slots * 1536B + 512B trailer = 98,816B (193 blocks, within SDIO 3.0 511-block CMD53 ceiling). */
#define MAGI_SDIO_MAX_RX_BATCH      64u
#define MAGI_SDIO_MAX_RX_HINT       MAGI_SDIO_MAX_RX_BATCH
#define MAGI_SDIO_RX_BUF_BYTES      ((MAGI_SDIO_MAX_RX_BATCH * MAGI_SDIO_SDIO2_SLOT_BYTES) + MAGI_SDIO_BLOCK_BYTES)
/* Covers Wi-Fi data port 256B align_value + 256B port-tagged EOF tail, rounded to 512B SDIO block (2048B). */
#define MAGI_SDIO_MAX_FRAME_BYTES   ((((((MAGI_SDIO_PKT_HDR_BYTES + MAGI_SDIO_MAX_PACKET_BYTES + \
                                          (MAGI_SDIO_WIFI_DATA_ALIGN - 1u)) & ~(MAGI_SDIO_WIFI_DATA_ALIGN - 1u)) + \
                                        MAGI_SDIO_WIFI_DATA_ALIGN) + (MAGI_SDIO_BLOCK_BYTES - 1u)) & \
                                       ~(MAGI_SDIO_BLOCK_BYTES - 1u)))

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

/* Return true for SDIO2 ucom/control ports (LOOPCHECK + BT ports 1..5) that carry a 12-byte CP RX header. */
bool magisdio_is_ucom_port(uint8_t port);

/* Return true if an SDIO2 RX slot carries the EOF sentinel (byte 2 bit 7 set). */
bool magisdio_rx_slot_is_eof(const uint8_t * slot, uint32_t slot_len);

/* Compute the 512-byte block-aligned SDMA RX read size for pkt_count slots (clamped to 1..MAX_RX_BATCH). */
uint32_t magisdio_rx_batch_bytes(uint32_t pkt_count);

/* Extract the 32-bit LE next-packet count from the final 4 bytes of an SDMA RX transfer. */
uint32_t magisdio_rx_batch_next_count(const uint8_t * buf, uint32_t read_bytes);

/* Validate an SDMA RX next-packet count hint (rejects 0xFFFFFFFF bus faults and values > MAX_RX_HINT). */
bool magisdio_rx_next_count_valid(uint32_t next_count);

/* Encode a SeekWave SWT6621S SDIO2 TX packet:
 *   - Control / BT / Wi-Fi CMD (Port 6) ports:
 *     [aligned_len_lo, aligned_len_hi, flags, port] + payload (zero-padded to 4B) + [00, 00, 80, 00] EOF
 *     + optional zero padding to 512-byte SDIO block boundary.
 *     Header length carries `(payload_len + 3) & ~3` so CP TX DMA lands on the 0x00800000 EOF word.
 *   - Wi-Fi Data Ports 7/8 (`MAGI_SDIO_PORT_WIFI_DATA0`, `MAGI_SDIO_PORT_WIFI_DATA1`, align_value = 256):
 *     `aligned_total = align_up(4 + payload_len, 256)`, header length = `aligned_total - 4`,
 *     followed by a 256-byte port-tagged EOF tail `[FC, 00, 80, port]` (`0x078000FC`/`0x088000FC`)
 *     + optional zero padding to 512-byte SDIO block boundary (up to `MAGI_SDIO_MAX_FRAME_BYTES` = 2048B).
 * By contrast, SDMA RX uses fixed 1536-byte slots, so the CP may populate exact unaligned lengths.
 * Returns total encoded byte length (> 0) on success, or 0 on invalid parameters / insufficient out_cap. */
uint32_t magisdio_frame_encode(
    uint8_t port,
    uint8_t flags,
    const uint8_t * payload,
    uint32_t payload_len,
    uint8_t * out_buf,
    uint32_t out_cap,
    bool pad_block_512);

/* Decode one SeekWave SWT6621S SDIO2 RX slot (up to 1536 bytes).
 * Rejects EOF sentinels (flags & 0x80). On ucom ports (1..5), strips the 12-byte CP RX header
 * (returning true with *out_payload_len == 0 for 12-byte credit/ack frames). */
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

/* Compute the Fn0 0x01B0 service command byte (1 << ((service << 1) | (enable ? 0 : 1))). */
uint8_t magisdio_svc_cmd_byte(MAGI_SDIO_SERVICE service, bool enable);

/* Compute the Fn0 0x0164 service memory-poweron selector (2=Wi-Fi, 3=BT, 0=invalid). */
uint8_t magisdio_svc_mem_sel(MAGI_SDIO_SERVICE service);

/* Compute the active-service summary mask (BIT0=Wi-Fi, BIT1=BT) from current refcounts. */
uint8_t magisdio_svc_mask(const magisdio_svc_state_t * state);

/* Patch SeekWave SWT6621S NV calibration header into IRAM between the little-endian 32-bit
 * sentinels 0x4E565354 ("TSVN" on disk) and 0x4E564544 ("DEVN" on disk). */
bool magisdio_patch_iram_nv(
    uint8_t * iram_buf,
    uint32_t iram_len,
    const uint8_t * nv_buf,
    uint32_t nv_len);

/* Validate a 16-byte SeekWave CP chip-ID read from AHB SRAM (0x40000000):
 * rejects NULL/empty, all-0x00/all-0xFF, and non-SeekWave responses; accepts
 * printable ASCII alphanumeric IDs >= 4 bytes starting with "SV" or "SW". */
bool magisdio_validate_chip_id(const uint8_t * chip_id, uint32_t len);

/* Validate AHB Direct-Transfer SRAM range (4-byte aligned addr/len, non-zero, no wrap)
 * and compute the next CMD53 chunk length (<= MAGI_SDIO_BLOCK_BYTES; 512 B uses 1-block CMD53). */
bool magisdio_sram_range_valid(uint32_t addr, uint32_t len);
uint32_t magisdio_sram_next_chunk(uint32_t total_len, uint32_t offset);

/* Compute head and optional tail readback window bounds (each <= window_bytes, 4-byte aligned)
 * for post-download SRAM verification. */
bool magisdio_sram_readback_bounds(
    uint32_t raw_len,
    uint32_t window_bytes,
    uint32_t * out_head_len,
    bool * out_check_tail,
    uint32_t * out_tail_off,
    uint32_t * out_tail_len);
