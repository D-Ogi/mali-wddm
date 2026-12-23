/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "android_bcb.h"

#include <string.h>

uint32_t magi_bcb_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int bit;

    if (!data) {
        return 0u;
    }

    for (i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (bit = 0; bit < 8; ++bit) {
            if ((crc & 1u) != 0u) {
                crc = (crc >> 1) ^ 0xEDB88320u;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint32_t read_be32(const uint8_t b[4])
{
    return ((uint32_t)b[0] << 24) |
           ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] <<  8) |
            (uint32_t)b[3];
}

static void write_be32(uint8_t b[4], uint32_t v)
{
    b[0] = (uint8_t)((v >> 24) & 0xFFu);
    b[1] = (uint8_t)((v >> 16) & 0xFFu);
    b[2] = (uint8_t)((v >>  8) & 0xFFu);
    b[3] = (uint8_t)( v        & 0xFFu);
}

bool magi_bcb_v1_is_valid(const magi_bcb_v1_t *bcb)
{
    uint32_t calc;

    if (!bcb) {
        return false;
    }
    if (bcb->magic[0] != 0x00u || bcb->magic[1] != 'A' ||
        bcb->magic[2] != 'B'   || bcb->magic[3] != '0') {
        return false;
    }
    if (bcb->version_major > MAGI_BCB_VERSION_MAJOR) {
        return false;
    }
    calc = magi_bcb_crc32((const uint8_t *)bcb, offsetof(magi_bcb_v1_t, crc32_be));
    return calc == read_be32(bcb->crc32_be);
}

static void magi_bcb_v1_recompute(magi_bcb_v1_t *bcb)
{
    uint32_t crc = magi_bcb_crc32((const uint8_t *)bcb, offsetof(magi_bcb_v1_t, crc32_be));
    write_be32(bcb->crc32_be, crc);
}

void magi_bcb_v1_init(magi_bcb_v1_t *bcb, uint8_t active_slot)
{
    uint8_t other;

    if (!bcb) {
        return;
    }
    if (active_slot > MAGI_BCB_SLOT_B) {
        active_slot = MAGI_BCB_SLOT_A;
    }
    other = (active_slot == MAGI_BCB_SLOT_A) ? MAGI_BCB_SLOT_B : MAGI_BCB_SLOT_A;

    memset(bcb, 0, sizeof(*bcb));
    bcb->magic[0]      = 0x00u;
    bcb->magic[1]      = 'A';
    bcb->magic[2]      = 'B';
    bcb->magic[3]      = '0';
    bcb->version_major = MAGI_BCB_VERSION_MAJOR;
    bcb->version_minor = MAGI_BCB_VERSION_MINOR;

    /* libavb_ab slot_normalize() rejects slots with BOTH tries_remaining > 0 AND successful_boot != 0.
     * Verified bootable slots therefore use (tries_remaining = 0, successful_boot = 1). */
    bcb->slot_info[active_slot].priority        = 15u;
    bcb->slot_info[active_slot].tries_remaining = 0u;
    bcb->slot_info[active_slot].successful_boot = MAGI_SLOT_FLAG_SUCCESSFUL;

    bcb->slot_info[other].priority              = 14u;
    bcb->slot_info[other].tries_remaining       = 0u;
    bcb->slot_info[other].successful_boot       = MAGI_SLOT_FLAG_SUCCESSFUL;

    magi_bcb_v1_recompute(bcb);
}

static bool slot_is_bootable(const magi_slot_metadata_t *slot)
{
    return slot->priority > 0u &&
           (slot->successful_boot != 0u || slot->tries_remaining > 0u);
}

uint8_t magi_bcb_v1_active_slot(const magi_bcb_v1_t *bcb)
{
    bool a_bootable;
    bool b_bootable;

    if (!bcb || !magi_bcb_v1_is_valid(bcb)) {
        return MAGI_BCB_SLOT_A;
    }

    a_bootable = slot_is_bootable(&bcb->slot_info[MAGI_BCB_SLOT_A]);
    b_bootable = slot_is_bootable(&bcb->slot_info[MAGI_BCB_SLOT_B]);

    if (a_bootable && !b_bootable) {
        return MAGI_BCB_SLOT_A;
    }
    if (b_bootable && !a_bootable) {
        return MAGI_BCB_SLOT_B;
    }
    if (a_bootable && b_bootable) {
        if (bcb->slot_info[MAGI_BCB_SLOT_B].priority > bcb->slot_info[MAGI_BCB_SLOT_A].priority) {
            return MAGI_BCB_SLOT_B;
        }
        return MAGI_BCB_SLOT_A;
    }
    return MAGI_BCB_SLOT_A;
}

bool magi_bcb_v1_switch_slot(magi_bcb_v1_t *bcb, uint8_t target_slot)
{
    uint8_t other;

    if (!bcb || target_slot > MAGI_BCB_SLOT_B) {
        return false;
    }

    if (!magi_bcb_v1_is_valid(bcb)) {
        magi_bcb_v1_init(bcb, target_slot);
        return true;
    }

    other = (target_slot == MAGI_BCB_SLOT_A) ? MAGI_BCB_SLOT_B : MAGI_BCB_SLOT_A;

    bcb->slot_info[target_slot].priority        = 15u;
    bcb->slot_info[target_slot].tries_remaining = 0u;
    bcb->slot_info[target_slot].successful_boot = MAGI_SLOT_FLAG_SUCCESSFUL;

    bcb->slot_info[other].priority              = 14u;
    bcb->slot_info[other].tries_remaining       = 0u;
    bcb->slot_info[other].successful_boot       = MAGI_SLOT_FLAG_SUCCESSFUL;

    magi_bcb_v1_recompute(bcb);
    return true;
}
