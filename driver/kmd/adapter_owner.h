/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef MAGI_ADAPTER_OWNER_H
#define MAGI_ADAPTER_OWNER_H

#include <stdint.h>
#include <stdbool.h>

/*
 * Multi-adapter per-PDO ownership registry (Nagi ADR-0021 & M1 blueprint #3).
 *
 * Replaces global adapter singletons with an explicit bounded 8-slot per-PDO
 * table carrying per-slot poison flags so concurrent or sequential adapters
 * never collide or overwrite shared state.
 */
#define MAGI_MAX_ADAPTER_SLOTS 8u

typedef struct magi_adapter_slot {
    uintptr_t pdo_key;
    void     *adapter_ctx;
    bool      active;
    bool      poisoned;
} magi_adapter_slot_t;

typedef struct magi_adapter_registry {
    magi_adapter_slot_t slots[MAGI_MAX_ADAPTER_SLOTS];
    uint32_t            active_count;
} magi_adapter_registry_t;

#ifdef __cplusplus
extern "C" {
#endif

void magi_adapter_registry_init(magi_adapter_registry_t *reg);
bool magi_adapter_registry_acquire(
    magi_adapter_registry_t *reg,
    uintptr_t                pdo_key,
    void                    *adapter_ctx,
    bool                     allow_concurrent,
    uint32_t                *out_slot);
bool magi_adapter_registry_release(
    magi_adapter_registry_t *reg,
    uintptr_t                pdo_key);
bool magi_adapter_registry_poison(
    magi_adapter_registry_t *reg,
    uintptr_t                pdo_key);
bool magi_adapter_registry_is_poisoned(
    const magi_adapter_registry_t *reg,
    uintptr_t                      pdo_key);
void *magi_adapter_registry_find(
    const magi_adapter_registry_t *reg,
    uintptr_t                      pdo_key);

#ifdef __cplusplus
}
#endif

#endif /* MAGI_ADAPTER_OWNER_H */
