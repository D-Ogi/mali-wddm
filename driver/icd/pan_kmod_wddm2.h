/* SPDX-License-Identifier: MIT */
/*
 * Magi WDDM2 kernel-mode interface bridge for Mesa PanVK / Panfrost (pan_kmod_wddm2).
 *
 * Mirrors Nagi's radv_wddm2_winsys.c pattern:
 *   - Translates Mesa pan_kmod device/VM/BO/JM-submit operations to Windows D3DKMT*
 *     and Magi's versioned private escape contract (magi_caps.h / magi_escape.h).
 *   - Fails closed (returns false) if the adapter does not return MAGI_CAPS_MAGIC,
 *     ensuring peaceful coexistence with non-Magi display adapters.
 */
#ifndef MAGI_PAN_KMOD_WDDM2_H
#define MAGI_PAN_KMOD_WDDM2_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "../contract/magi_caps.h"
#include "../contract/magi_escape.h"

#define MAGI_WDDM2_MAX_BOS 256u

typedef struct magi_wddm2_bo {
    uint32_t handle;
    uint32_t kmd_handle;
    uint32_t size;
    uint64_t gpu_va;
    void    *cpu_va;
    uint32_t flags;
    bool     in_use;
    bool     kmd_mapped;
} magi_wddm2_bo_t;

typedef struct magi_wddm2_transport {
    void *user_ctx;
    int32_t (*escape)(void *user_ctx, void *buf, uint32_t bytes);
} magi_wddm2_transport_t;

typedef struct magi_wddm2_dev {
    magi_wddm2_transport_t transport;
    magi_adapter_caps_v1_t caps;
    uint32_t               texture_features[4];
    uint32_t               thread_features;
    uint64_t               next_gpu_va;
    uint32_t               next_bo_handle;
    magi_wddm2_bo_t        bos[MAGI_WDDM2_MAX_BOS];
    bool                   initialized;
} magi_wddm2_dev_t;

#ifdef __cplusplus
extern "C" {
#endif

bool magi_wddm2_dev_init(magi_wddm2_dev_t *dev, const magi_wddm2_transport_t *transport);
void magi_wddm2_dev_destroy(magi_wddm2_dev_t *dev);

bool magi_wddm2_bo_register(
    magi_wddm2_dev_t *dev,
    uint32_t          size,
    uint32_t          flags,
    void             *cpu_va,
    magi_wddm2_bo_t **out_bo);

bool magi_wddm2_bo_release(magi_wddm2_dev_t *dev, uint32_t handle);

bool magi_wddm2_submit_jm_ex(
    magi_wddm2_dev_t *dev,
    uint32_t          slot,
    uint64_t          jc_gpu_va,
    uint32_t          config_flags,
    uint32_t         *out_fence_id);

bool magi_wddm2_submit_jm(
    magi_wddm2_dev_t *dev,
    uint32_t          slot,
    uint64_t          jc_gpu_va,
    uint32_t         *out_fence_id);

bool magi_wddm2_wait_fence_ex(
    magi_wddm2_dev_t *dev,
    uint32_t          slot,
    uint32_t          target_fence,
    uint32_t          timeout_ms,
    bool              skip_cpu_inval);

bool magi_wddm2_wait_fence(
    magi_wddm2_dev_t *dev,
    uint32_t          slot,
    uint32_t          target_fence,
    uint32_t          timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* MAGI_PAN_KMOD_WDDM2_H */
