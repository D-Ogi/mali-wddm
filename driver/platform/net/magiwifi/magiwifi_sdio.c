/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Pure-C11 SDIO CMD52/CMD53 encoder and CIS MANFID parser (host unit-testable).
 */
#include "magiwifi_sdio.h"

uint32_t magi_sdio_cmd52_arg(bool write, uint8_t fn, bool raw, uint32_t reg_addr, uint8_t data)
{
    uint32_t arg = 0u;
    if (write) arg |= (1u << 31);
    arg |= ((uint32_t)(fn & 0x7u)) << 28;
    if (raw) arg |= (1u << 27);
    arg |= (reg_addr & 0x1FFFFu) << 9;
    arg |= (uint32_t)data;
    return arg;
}

uint32_t magi_sdio_cmd53_arg(bool write, uint8_t fn, bool block_mode, bool incr_addr, uint32_t reg_addr, uint16_t count)
{
    uint32_t arg = 0u;
    if (write) arg |= (1u << 31);
    arg |= ((uint32_t)(fn & 0x7u)) << 28;
    if (block_mode) arg |= (1u << 27);
    if (incr_addr) arg |= (1u << 26);
    arg |= (reg_addr & 0x1FFFFu) << 9;
    arg |= (uint32_t)(count & 0x1FFu);
    return arg;
}

bool magi_sdio_parse_cis_manfid(const uint8_t * cis, uint32_t cis_len, uint16_t * out_vid, uint16_t * out_pid)
{
    uint32_t pos = 0u;
    if (!cis || !out_vid || !out_pid) {
        return false;
    }

    while (pos + 2u <= cis_len) {
        uint8_t code = cis[pos];
        if (code == 0xFFu) { /* CISTPL_END */
            break;
        }
        if (code == 0x00u) { /* CISTPL_NULL */
            pos++;
            continue;
        }
        uint8_t link = cis[pos + 1u];
        if (pos + 2u + link > cis_len) {
            break;
        }
        if (code == 0x20u && link >= 4u) { /* CISTPL_MANFID */
            *out_vid = (uint16_t)((uint16_t)cis[pos + 2u] | ((uint16_t)cis[pos + 3u] << 8));
            *out_pid = (uint16_t)((uint16_t)cis[pos + 4u] | ((uint16_t)cis[pos + 5u] << 8));
            return true;
        }
        pos += 2u + link;
    }
    return false;
}
