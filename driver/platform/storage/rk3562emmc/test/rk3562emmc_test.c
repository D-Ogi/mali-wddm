/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../rk3562emmc_hw.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    /* 1. EXT_CSD sector count matching live DOOGEE U10 eMMC (244318208 sectors = 125.09 GB). */
    uint8_t ext_csd[512];
    memset(ext_csd, 0, sizeof(ext_csd));
    uint32_t u10_sec = 244318208u;
    ext_csd[212] = (uint8_t)(u10_sec & 0xFFu);
    ext_csd[213] = (uint8_t)((u10_sec >> 8) & 0xFFu);
    ext_csd[214] = (uint8_t)((u10_sec >> 16) & 0xFFu);
    ext_csd[215] = (uint8_t)((u10_sec >> 24) & 0xFFu);
    assert(rk3562_emmc_parse_ext_csd_sectors(ext_csd) == 244318208ULL);

    /* 2. ADMA2 32-bit descriptor builder (including >64 KB split and >=4 GiB rejection). */
    rk3562_sg_seg_t segs[2] = {
        { 0x10000000ULL, 131072u },
        { 0x20000000ULL, 4096u }
    };
    rk3562_adma2_desc32_t descs[8];
    uint32_t cnt = rk3562_emmc_build_adma2_32(segs, 2u, descs, 8u);
    assert(cnt == 3u);
    assert(descs[0].len == 0u && descs[0].addr == 0x10000000u && (descs[0].attr & ADMA2_ATTR_END) == 0u);
    assert(descs[1].len == 0u && descs[1].addr == 0x10010000u && (descs[1].attr & ADMA2_ATTR_END) == 0u);
    assert(descs[2].len == 4096u && descs[2].addr == 0x20000000u && (descs[2].attr & ADMA2_ATTR_END) != 0u);

    rk3562_sg_seg_t bad_hi = { 0x100000000ULL, 4096u };
    assert(rk3562_emmc_build_adma2_32(&bad_hi, 1u, descs, 8u) == 0u);

    /* 3. SCSI INQUIRY + READ CAPACITY(10) + READ(10) + OOR check. */
    uint8_t buf[64];
    rk3562_scsi_decode_t dec;
    uint8_t cdb_inq[6] = { 0x12u, 0u, 0u, 0u, 36u, 0u };
    assert(rk3562_emmc_decode_scsi(cdb_inq, 6u, u10_sec, buf, sizeof(buf), &dec));
    assert(dec.action == RK3562_SCSI_ACT_COMPLETE_OK && dec.reply_bytes == 36u);
    assert(memcmp(buf + 8, "MAGI    ", 8) == 0);

    uint8_t cdb_cap[10] = { 0x25u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    assert(rk3562_emmc_decode_scsi(cdb_cap, 10u, u10_sec, buf, sizeof(buf), &dec));
    assert(dec.action == RK3562_SCSI_ACT_COMPLETE_OK && dec.reply_bytes == 8u);
    uint32_t last_lba = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | buf[3];
    assert(last_lba == u10_sec - 1u);

    uint8_t cdb_rd[10] = { 0x28u, 0u, 0x00u, 0x15u, 0x30u, 0x00u, 0u, 0x00u, 0x08u, 0u };
    assert(rk3562_emmc_decode_scsi(cdb_rd, 10u, u10_sec, buf, sizeof(buf), &dec));
    assert(dec.action == RK3562_SCSI_ACT_READ_BLOCKS && dec.lba == 0x00153000ULL && dec.sector_count == 8u);

    uint8_t cdb_oor[10] = { 0x28u, 0u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0u, 0x00u, 0x01u, 0u };
    assert(rk3562_emmc_decode_scsi(cdb_oor, 10u, u10_sec, buf, sizeof(buf), &dec));
    assert(dec.action == RK3562_SCSI_ACT_CHECK_COND_LBA_OOR);

    /* 4. UNMAP + VPD 0xB0 / 0xB1 + MODE SENSE(6)/(10) Caching Page 0x08. */
    uint8_t cdb_unmap[10] = { 0x42u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 24u, 0u };
    assert(rk3562_emmc_decode_scsi(cdb_unmap, 10u, u10_sec, buf, sizeof(buf), &dec));
    assert(dec.action == RK3562_SCSI_ACT_COMPLETE_OK);

    uint8_t cdb_vpdB0[6] = { 0x12u, 1u, 0xB0u, 0u, 64u, 0u };
    assert(rk3562_emmc_decode_scsi(cdb_vpdB0, 6u, u10_sec, buf, sizeof(buf), &dec));
    assert(dec.action == RK3562_SCSI_ACT_COMPLETE_OK && dec.reply_bytes == 64u && buf[1] == 0xB0u);

    uint8_t cdb_vpdB1[6] = { 0x12u, 1u, 0xB1u, 0u, 64u, 0u };
    assert(rk3562_emmc_decode_scsi(cdb_vpdB1, 6u, u10_sec, buf, sizeof(buf), &dec));
    assert(dec.action == RK3562_SCSI_ACT_COMPLETE_OK && dec.reply_bytes == 64u && buf[5] == 0x01u);

    uint8_t cdb_ms6_cache[6] = { 0x1Au, 0u, 0x08u, 0u, 24u, 0u };
    assert(rk3562_emmc_decode_scsi(cdb_ms6_cache, 6u, u10_sec, buf, sizeof(buf), &dec));
    assert(dec.action == RK3562_SCSI_ACT_COMPLETE_OK && dec.reply_bytes == 24u && buf[4] == 0x08u);

    printf("rk3562emmc_test: PASS\n");
    return 0;
}
