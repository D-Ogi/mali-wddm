/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Pure-C11 SCSI CDB decoder, EXT_CSD capacity parser, and ADMA2 descriptor builder
 * for the RK3562 internal eMMC Storport miniport (host unit-testable).
 */
#include "rk3562emmc_hw.h"

#include <stddef.h>
#include <string.h>

static uint16_t read_be16(const uint8_t * p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t read_be32(const uint8_t * p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static uint64_t read_be64(const uint8_t * p)
{
    return ((uint64_t)read_be32(p) << 32) | (uint64_t)read_be32(p + 4);
}

static void write_be32(uint8_t * p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8)  & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void write_be64(uint8_t * p, uint64_t v)
{
    write_be32(p, (uint32_t)(v >> 32));
    write_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

uint64_t rk3562_emmc_parse_ext_csd_sectors(const uint8_t ext_csd[512])
{
    if (!ext_csd) {
        return 0u;
    }
    uint32_t sec = (uint32_t)ext_csd[EMMC_EXT_CSD_SEC_COUNT + 0] |
                   ((uint32_t)ext_csd[EMMC_EXT_CSD_SEC_COUNT + 1] << 8) |
                   ((uint32_t)ext_csd[EMMC_EXT_CSD_SEC_COUNT + 2] << 16) |
                   ((uint32_t)ext_csd[EMMC_EXT_CSD_SEC_COUNT + 3] << 24);
    return (uint64_t)sec;
}

uint32_t rk3562_emmc_build_adma2_32(
    const rk3562_sg_seg_t * segs,
    uint32_t seg_count,
    rk3562_adma2_desc32_t * out_descs,
    uint32_t max_descs)
{
    uint32_t out_idx = 0u;
    if (!segs || !out_descs || seg_count == 0u || max_descs == 0u) {
        return 0u;
    }

    for (uint32_t i = 0u; i < seg_count; i++) {
        uint64_t addr = segs[i].phys_addr;
        uint32_t rem  = segs[i].length;
        if (rem == 0u || (addr & 3ULL) != 0ULL || (rem & 3u) != 0u) {
            return 0u;
        }
        /* 32-bit ADMA2 cannot address physical memory >= 4 GiB. */
        if (addr + (uint64_t)rem > 0x100000000ULL) {
            return 0u;
        }
        while (rem > 0u) {
            if (out_idx >= max_descs) {
                return 0u;
            }
            uint32_t chunk = (rem > ADMA2_MAX_DESC_BYTES) ? ADMA2_MAX_DESC_BYTES : rem;
            out_descs[out_idx].attr = (uint16_t)(ADMA2_ATTR_VALID | ADMA2_ATTR_ACT_TRAN);
            out_descs[out_idx].len  = (chunk == ADMA2_MAX_DESC_BYTES) ? 0u : (uint16_t)chunk;
            out_descs[out_idx].addr = (uint32_t)addr;
            out_idx++;
            addr += chunk;
            rem  -= chunk;
        }
    }

    if (out_idx == 0u) {
        return 0u;
    }
    out_descs[out_idx - 1u].attr |= ADMA2_ATTR_END;
    return out_idx;
}

static uint32_t copy_truncated(uint8_t * dst, uint32_t dst_len, const uint8_t * src, uint32_t src_len)
{
    if (!dst || dst_len == 0u) {
        return 0u;
    }
    uint32_t n = (dst_len < src_len) ? dst_len : src_len;
    memcpy(dst, src, n);
    return n;
}

bool rk3562_emmc_decode_scsi(
    const uint8_t * cdb,
    uint32_t cdb_len,
    uint64_t total_sectors,
    uint8_t * data_buf,
    uint32_t data_len,
    rk3562_scsi_decode_t * out)
{
    if (!cdb || cdb_len < 6u || !out) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    uint8_t op = cdb[0];

    switch (op) {
        case 0x00u: /* TEST UNIT READY */
        case 0x1Eu: /* PREVENT ALLOW MEDIUM REMOVAL */
        case 0x1Bu: /* START STOP UNIT */
        case 0x2Fu: /* VERIFY(10) */
        case 0x34u: /* PRE-FETCH(10) */
        case 0x42u: /* UNMAP (eMMC manages wear leveling internally) */
        case 0x8Fu: /* VERIFY(16) */
        case 0x90u: /* PRE-FETCH(16) */
            out->action = RK3562_SCSI_ACT_COMPLETE_OK;
            return true;

        case 0x35u: /* SYNCHRONIZE CACHE(10) */
        case 0x91u: /* SYNCHRONIZE CACHE(16) */
            out->action = RK3562_SCSI_ACT_FLUSH_CACHE;
            return true;

        case 0x12u: /* INQUIRY */
        {
            uint8_t evpd = cdb[1] & 1u;
            uint8_t page = cdb[2];
            if (!evpd) {
                uint8_t inq[36];
                memset(inq, 0, sizeof(inq));
                inq[0] = 0x00u; /* Direct-access block device */
                inq[1] = 0x00u; /* Non-removable internal eMMC */
                inq[2] = 0x06u; /* SPC-4 */
                inq[3] = 0x02u; /* Response data format 2 */
                inq[4] = 31u;   /* Additional length */
                memcpy(inq + 8,  "MAGI    ", 8);
                memcpy(inq + 16, "RK3562 eMMC     ", 16);
                memcpy(inq + 32, "0100", 4);
                out->reply_bytes = copy_truncated(data_buf, data_len, inq, sizeof(inq));
                out->action = RK3562_SCSI_ACT_COMPLETE_OK;
                return true;
            }
            if (page == 0x00u) {
                /* Supported VPD pages: 0x00, 0x80, 0x83, 0xB0, 0xB1 */
                static const uint8_t vpd00[] = {
                    0x00u, 0x00u, 0x00u, 0x05u, 0x00u, 0x80u, 0x83u, 0xB0u, 0xB1u
                };
                out->reply_bytes = copy_truncated(data_buf, data_len, vpd00, sizeof(vpd00));
                out->action = RK3562_SCSI_ACT_COMPLETE_OK;
                return true;
            }
            if (page == 0x80u) {
                /* Unit Serial Number */
                static const uint8_t vpd80[] = {
                    0x00u, 0x80u, 0x00u, 0x0Cu,
                    'M','A','G','I','R','K','3','5','6','2','0','1'
                };
                out->reply_bytes = copy_truncated(data_buf, data_len, vpd80, sizeof(vpd80));
                out->action = RK3562_SCSI_ACT_COMPLETE_OK;
                return true;
            }
            if (page == 0x83u) {
                /* Device Identification VPD (T10 Vendor ID based) */
                uint8_t vpd83[28];
                memset(vpd83, 0, sizeof(vpd83));
                vpd83[0] = 0x00u;
                vpd83[1] = 0x83u;
                vpd83[3] = 24u;
                vpd83[4] = 0x02u; /* ASCII */
                vpd83[5] = 0x01u; /* T10 Vendor ID */
                vpd83[7] = 20u;
                memcpy(vpd83 + 8, "MAGI    RK3562EMMC01", 20);
                out->reply_bytes = copy_truncated(data_buf, data_len, vpd83, sizeof(vpd83));
                out->action = RK3562_SCSI_ACT_COMPLETE_OK;
                return true;
            }
            if (page == 0xB0u) {
                /* Block Limits VPD (SBC-3 Sec 6.6.3) */
                uint8_t vpdB0[64];
                memset(vpdB0, 0, sizeof(vpdB0));
                vpdB0[0] = 0x00u;
                vpdB0[1] = 0xB0u;
                vpdB0[3] = 0x3Cu;
                vpdB0[7] = 8u; /* Optimal transfer length granularity = 4 KiB (8 sectors) */
                write_be32(vpdB0 + 8,  RK3562_EMMC_MAX_SECTORS_PER_IO);
                write_be32(vpdB0 + 12, RK3562_EMMC_MAX_SECTORS_PER_IO);
                out->reply_bytes = copy_truncated(data_buf, data_len, vpdB0, sizeof(vpdB0));
                out->action = RK3562_SCSI_ACT_COMPLETE_OK;
                return true;
            }
            if (page == 0xB1u) {
                /* Block Device Characteristics VPD (SBC-3 Sec 6.6.2): non-rotating solid-state */
                uint8_t vpdB1[64];
                memset(vpdB1, 0, sizeof(vpdB1));
                vpdB1[0] = 0x00u;
                vpdB1[1] = 0xB1u;
                vpdB1[3] = 0x3Cu;
                vpdB1[5] = 0x01u; /* Medium rotation rate = 0x0001 (non-rotating eMMC) */
                out->reply_bytes = copy_truncated(data_buf, data_len, vpdB1, sizeof(vpdB1));
                out->action = RK3562_SCSI_ACT_COMPLETE_OK;
                return true;
            }
            out->action = RK3562_SCSI_ACT_CHECK_COND_INVALID_OP;
            return true;
        }

        case 0xA0u: /* REPORT LUNS */
        {
            uint8_t luns[16];
            memset(luns, 0, sizeof(luns));
            luns[3] = 8u; /* 1 LUN (LUN 0 = 0x0000000000000000) */
            out->reply_bytes = copy_truncated(data_buf, data_len, luns, sizeof(luns));
            out->action = RK3562_SCSI_ACT_COMPLETE_OK;
            return true;
        }

        case 0x25u: /* READ CAPACITY(10) */
        {
            uint8_t cap10[8];
            uint64_t last_lba = (total_sectors > 0u) ? (total_sectors - 1u) : 0u;
            uint32_t cap_lba  = (last_lba > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)last_lba;
            write_be32(cap10 + 0, cap_lba);
            write_be32(cap10 + 4, RK3562_EMMC_SECTOR_SIZE);
            out->reply_bytes = copy_truncated(data_buf, data_len, cap10, sizeof(cap10));
            out->action = RK3562_SCSI_ACT_COMPLETE_OK;
            return true;
        }

        case 0x9Eu: /* SERVICE ACTION IN(16): READ CAPACITY(16) = SA 0x10 */
        {
            if (cdb_len >= 16u && (cdb[1] & 0x1Fu) == 0x10u) {
                uint8_t cap16[32];
                memset(cap16, 0, sizeof(cap16));
                uint64_t last_lba = (total_sectors > 0u) ? (total_sectors - 1u) : 0u;
                write_be64(cap16 + 0, last_lba);
                write_be32(cap16 + 8, RK3562_EMMC_SECTOR_SIZE);
                out->reply_bytes = copy_truncated(data_buf, data_len, cap16, sizeof(cap16));
                out->action = RK3562_SCSI_ACT_COMPLETE_OK;
                return true;
            }
            out->action = RK3562_SCSI_ACT_CHECK_COND_INVALID_OP;
            return true;
        }

        case 0x1Au: /* MODE SENSE(6) */
        {
            uint8_t page_code = cdb[2] & 0x3Fu;
            if (page_code == 0x08u || page_code == 0x3Fu) {
                uint8_t ms6[24];
                memset(ms6, 0, sizeof(ms6));
                ms6[0] = 23u;   /* Mode data length = 3 + 20 */
                ms6[4] = 0x08u; /* Caching mode page */
                ms6[5] = 0x12u; /* Page length = 18 */
                out->reply_bytes = copy_truncated(data_buf, data_len, ms6, sizeof(ms6));
            } else {
                uint8_t ms6[4] = { 3u, 0u, 0u, 0u };
                out->reply_bytes = copy_truncated(data_buf, data_len, ms6, sizeof(ms6));
            }
            out->action = RK3562_SCSI_ACT_COMPLETE_OK;
            return true;
        }

        case 0x5Au: /* MODE SENSE(10) */
        {
            uint8_t page_code = cdb[2] & 0x3Fu;
            if (page_code == 0x08u || page_code == 0x3Fu) {
                uint8_t ms10[28];
                memset(ms10, 0, sizeof(ms10));
                ms10[1] = 26u;   /* Mode data length = 6 + 20 */
                ms10[8] = 0x08u; /* Caching mode page */
                ms10[9] = 0x12u; /* Page length = 18 */
                out->reply_bytes = copy_truncated(data_buf, data_len, ms10, sizeof(ms10));
            } else {
                uint8_t ms10[8] = { 0u, 6u, 0u, 0u, 0u, 0u, 0u, 0u };
                out->reply_bytes = copy_truncated(data_buf, data_len, ms10, sizeof(ms10));
            }
            out->action = RK3562_SCSI_ACT_COMPLETE_OK;
            return true;
        }

        case 0x28u: /* READ(10) */
        case 0x2Au: /* WRITE(10) */
        {
            if (cdb_len < 10u) {
                out->action = RK3562_SCSI_ACT_CHECK_COND_INVALID_OP;
                return true;
            }
            uint64_t lba = (uint64_t)read_be32(cdb + 2);
            uint32_t cnt = (uint32_t)read_be16(cdb + 7);
            if (cnt == 0u) {
                out->action = RK3562_SCSI_ACT_COMPLETE_OK;
                return true;
            }
            if (lba >= total_sectors || (uint64_t)cnt > (total_sectors - lba)) {
                out->action = RK3562_SCSI_ACT_CHECK_COND_LBA_OOR;
                return true;
            }
            out->lba          = lba;
            out->sector_count = cnt;
            out->action       = (op == 0x28u) ? RK3562_SCSI_ACT_READ_BLOCKS : RK3562_SCSI_ACT_WRITE_BLOCKS;
            return true;
        }

        case 0x88u: /* READ(16) */
        case 0x8Au: /* WRITE(16) */
        {
            if (cdb_len < 16u) {
                out->action = RK3562_SCSI_ACT_CHECK_COND_INVALID_OP;
                return true;
            }
            uint64_t lba = read_be64(cdb + 2);
            uint32_t cnt = read_be32(cdb + 10);
            if (cnt == 0u) {
                out->action = RK3562_SCSI_ACT_COMPLETE_OK;
                return true;
            }
            if (lba >= total_sectors || (uint64_t)cnt > (total_sectors - lba)) {
                out->action = RK3562_SCSI_ACT_CHECK_COND_LBA_OOR;
                return true;
            }
            out->lba          = lba;
            out->sector_count = cnt;
            out->action       = (op == 0x88u) ? RK3562_SCSI_ACT_READ_BLOCKS : RK3562_SCSI_ACT_WRITE_BLOCKS;
            return true;
        }

        default:
            out->action = RK3562_SCSI_ACT_CHECK_COND_INVALID_OP;
            return true;
    }
}
