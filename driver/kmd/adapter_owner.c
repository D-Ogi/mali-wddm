/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "adapter_owner.h"

#include <string.h>

void magi_adapter_registry_init(magi_adapter_registry_t *reg)
{
    if (!reg) {
        return;
    }
    memset(reg, 0, sizeof(*reg));
}

bool magi_adapter_registry_acquire(
    magi_adapter_registry_t *reg,
    uintptr_t                pdo_key,
    void                    *adapter_ctx,
    bool                     allow_concurrent,
    uint32_t                *out_slot)
{
    uint32_t i;
    int      free_idx = -1;

    if (!reg || pdo_key == 0u || !adapter_ctx) {
        return false;
    }

    if (!allow_concurrent && reg->active_count > 0u) {
        return false;
    }

    for (i = 0u; i < MAGI_MAX_ADAPTER_SLOTS; ++i) {
        if (reg->slots[i].active && reg->slots[i].pdo_key == pdo_key) {
            return false; /* Duplicate PDO registration rejected before mutation. */
        }
        if (!reg->slots[i].active && free_idx < 0) {
            free_idx = (int)i;
        }
    }

    if (free_idx < 0) {
        return false;
    }

    reg->slots[free_idx].pdo_key     = pdo_key;
    reg->slots[free_idx].adapter_ctx = adapter_ctx;
    reg->slots[free_idx].active      = true;
    reg->slots[free_idx].poisoned    = false;
    reg->active_count++;

    if (out_slot) {
        *out_slot = (uint32_t)free_idx;
    }
    return true;
}

bool magi_adapter_registry_release(
    magi_adapter_registry_t *reg,
    uintptr_t                pdo_key)
{
    uint32_t i;

    if (!reg || pdo_key == 0u) {
        return false;
    }

    for (i = 0u; i < MAGI_MAX_ADAPTER_SLOTS; ++i) {
        if (reg->slots[i].active && reg->slots[i].pdo_key == pdo_key) {
            reg->slots[i].pdo_key     = 0u;
            reg->slots[i].adapter_ctx = NULL;
            reg->slots[i].active      = false;
            reg->slots[i].poisoned    = false;
            if (reg->active_count > 0u) {
                reg->active_count--;
            }
            return true;
        }
    }
    return false;
}

bool magi_adapter_registry_poison(
    magi_adapter_registry_t *reg,
    uintptr_t                pdo_key)
{
    uint32_t i;

    if (!reg || pdo_key == 0u) {
        return false;
    }

    for (i = 0u; i < MAGI_MAX_ADAPTER_SLOTS; ++i) {
        if (reg->slots[i].active && reg->slots[i].pdo_key == pdo_key) {
            reg->slots[i].poisoned = true;
            return true;
        }
    }
    return false;
}

bool magi_adapter_registry_is_poisoned(
    const magi_adapter_registry_t *reg,
    uintptr_t                      pdo_key)
{
    uint32_t i;

    if (!reg || pdo_key == 0u) {
        return false;
    }

    for (i = 0u; i < MAGI_MAX_ADAPTER_SLOTS; ++i) {
        if (reg->slots[i].active && reg->slots[i].pdo_key == pdo_key) {
            return reg->slots[i].poisoned;
        }
    }
    return false;
}

void *magi_adapter_registry_find(
    const magi_adapter_registry_t *reg,
    uintptr_t                      pdo_key)
{
    uint32_t i;

    if (!reg || pdo_key == 0u) {
        return NULL;
    }

    for (i = 0u; i < MAGI_MAX_ADAPTER_SLOTS; ++i) {
        if (reg->slots[i].active && reg->slots[i].pdo_key == pdo_key) {
            return reg->slots[i].adapter_ctx;
        }
    }
    return NULL;
}
