/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/* Minimal read-only Flattened Device Tree (FDT) scanner for E01b bare-metal probe. */
#pragma once

#include <stdint.h>

#define FDT_MAGIC      0xD00DFEEDu
#define FDT_BEGIN_NODE 1u
#define FDT_END_NODE   2u
#define FDT_PROP       3u
#define FDT_NOP        4u
#define FDT_END        9u

typedef struct e01b_fdt_info {
    uint32_t valid;
    uint32_t total_size;
    uint64_t drm_logo_base;
    uint64_t drm_logo_size;
    uint64_t mem0_base;
    uint64_t mem0_size;
    uint64_t mem1_base;
    uint64_t mem1_size;
    uint32_t mem_bank_count;
} e01b_fdt_info_t;

static uint32_t fdt_be32(const uint8_t * p)
{
    const volatile uint8_t * vp = (const volatile uint8_t *)p;
    return ((uint32_t)vp[0] << 24) | ((uint32_t)vp[1] << 16) | ((uint32_t)vp[2] << 8) | (uint32_t)vp[3];
}

static uint64_t fdt_be64(const uint8_t * p)
{
    return ((uint64_t)fdt_be32(p) << 32) | (uint64_t)fdt_be32(p + 4);
}

static int fdt_streq(const char * a, const char * b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return (*a == '\0' && *b == '\0');
}

static int fdt_starts_with(const char * s, const char * prefix)
{
    while (*prefix) {
        if (*s != *prefix) return 0;
        s++;
        prefix++;
    }
    return 1;
}

static void e01b_scan_fdt(uint64_t fdt_phys, e01b_fdt_info_t * out)
{
    const uint8_t * base;
    uint32_t magic;
    uint32_t totalsize;
    uint32_t off_struct;
    uint32_t off_strings;
    uint32_t pos;
    int depth = 0;
    int in_resmem = 0;
    int in_drm_logo = 0;
    int in_memory = 0;

    out->valid          = 0;
    out->total_size     = 0;
    out->drm_logo_base  = 0;
    out->drm_logo_size  = 0;
    out->mem0_base      = 0;
    out->mem0_size      = 0;
    out->mem1_base      = 0;
    out->mem1_size      = 0;
    out->mem_bank_count = 0;

    if (fdt_phys == 0u) {
        return;
    }

    base = (const uint8_t *)(uintptr_t)fdt_phys;
    magic = fdt_be32(base);
    if (magic != FDT_MAGIC) {
        return;
    }

    totalsize   = fdt_be32(base + 4);
    off_struct  = fdt_be32(base + 8);
    off_strings = fdt_be32(base + 12);
    if (totalsize < 40u || totalsize > 0x01000000u || off_struct >= totalsize || off_strings >= totalsize) {
        return;
    }

    out->valid      = 1;
    out->total_size = totalsize;
    pos = off_struct;

    while (pos + 4u <= totalsize) {
        uint32_t tok = fdt_be32(base + pos);
        pos += 4u;

        if (tok == FDT_BEGIN_NODE) {
            const char * name = (const char *)(base + pos);
            uint32_t len = 0;
            while (pos + len < totalsize && name[len] != '\0') {
                len++;
            }
            pos = (pos + len + 4u) & ~3u;
            depth++;
            if (depth == 2) {
                in_resmem = fdt_streq(name, "reserved-memory");
                in_memory = fdt_streq(name, "memory") || fdt_starts_with(name, "memory@");
                in_drm_logo = 0;
            } else if (depth == 3 && in_resmem) {
                in_drm_logo = fdt_starts_with(name, "drm-logo");
            }
        } else if (tok == FDT_END_NODE) {
            if (depth == 3) {
                in_drm_logo = 0;
            } else if (depth == 2) {
                in_resmem = 0;
                in_memory = 0;
            }
            if (depth > 0) depth--;
        } else if (tok == FDT_PROP) {
            uint32_t plen;
            uint32_t nameoff;
            const char * pname;
            const uint8_t * pval;
            if (pos + 8u > totalsize) break;
            plen    = fdt_be32(base + pos);
            nameoff = fdt_be32(base + pos + 4);
            pos += 8u;
            if (pos + plen > totalsize || off_strings + nameoff >= totalsize) break;
            pname = (const char *)(base + off_strings + nameoff);
            pval  = base + pos;

            if (in_drm_logo && fdt_streq(pname, "reg")) {
                if (plen >= 16u) {
                    out->drm_logo_base = fdt_be64(pval);
                    out->drm_logo_size = fdt_be64(pval + 8);
                } else if (plen >= 8u) {
                    out->drm_logo_base = (uint64_t)fdt_be32(pval);
                    out->drm_logo_size = (uint64_t)fdt_be32(pval + 4);
                }
            } else if (in_memory && fdt_streq(pname, "reg") && plen >= 16u) {
                out->mem_bank_count = plen / 16u;
                out->mem0_base = fdt_be64(pval);
                out->mem0_size = fdt_be64(pval + 8);
                if (plen >= 32u) {
                    out->mem1_base = fdt_be64(pval + 16);
                    out->mem1_size = fdt_be64(pval + 24);
                }
            }

            pos = (pos + plen + 3u) & ~3u;
        } else if (tok == FDT_NOP) {
            continue;
        } else {
            break;
        }
    }
}
