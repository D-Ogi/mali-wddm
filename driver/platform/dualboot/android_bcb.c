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

bool magi_bcb_v1_is_valid(const magi_bcb_v1_t *bcb)
{
    uint32_t calc;

    if (!bcb) {
        return false;
    }
    if (bcb->magic != MAGI_BCB_MAGIC) {
        return false;
    }
    if (bcb->version != MAGI_BCB_VERSION) {
        return false;
    }
    if (bcb->nb_slot < 2u || bcb->nb_slot > MAGI_BCB_MAX_SLOTS) {
        return false;
    }
    calc = magi_bcb_crc32((const uint8_t *)bcb, offsetof(magi_bcb_v1_t, crc32_le));
    return calc == bcb->crc32_le;
}

static void magi_bcb_v1_recompute(magi_bcb_v1_t *bcb, uint8_t active_slot)
{
    bcb->slot_suffix[0] = '_';
    bcb->slot_suffix[1] = (active_slot == MAGI_BCB_SLOT_A) ? 'a' : 'b';
    bcb->slot_suffix[2] = '\0';
    bcb->slot_suffix[3] = '\0';
    bcb->crc32_le = magi_bcb_crc32((const uint8_t *)bcb, offsetof(magi_bcb_v1_t, crc32_le));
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
    bcb->magic   = MAGI_BCB_MAGIC;
    bcb->version = MAGI_BCB_VERSION;
    bcb->nb_slot = 2u;

    bcb->slot_info[active_slot].priority        = 15u;
    bcb->slot_info[active_slot].tries_remaining = 7u;
    bcb->slot_info[active_slot].flags           = MAGI_SLOT_FLAG_SUCCESSFUL;

    bcb->slot_info[other].priority              = 14u;
    bcb->slot_info[other].tries_remaining       = 7u;
    bcb->slot_info[other].flags                 = MAGI_SLOT_FLAG_SUCCESSFUL;

    magi_bcb_v1_recompute(bcb, active_slot);
}

uint8_t magi_bcb_v1_active_slot(const magi_bcb_v1_t *bcb)
{
    if (!bcb || !magi_bcb_v1_is_valid(bcb)) {
        return MAGI_BCB_SLOT_A;
    }
    if (bcb->slot_info[MAGI_BCB_SLOT_B].priority > bcb->slot_info[MAGI_BCB_SLOT_A].priority) {
        return MAGI_BCB_SLOT_B;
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
    bcb->slot_info[target_slot].tries_remaining = 7u;
    bcb->slot_info[target_slot].flags           = MAGI_SLOT_FLAG_SUCCESSFUL;

    bcb->slot_info[other].priority              = 14u;
    if (bcb->slot_info[other].tries_remaining == 0u) {
        bcb->slot_info[other].tries_remaining = 7u;
    }
    bcb->slot_info[other].flags |= MAGI_SLOT_FLAG_SUCCESSFUL;

    magi_bcb_v1_recompute(bcb, target_slot);
    return true;
}
