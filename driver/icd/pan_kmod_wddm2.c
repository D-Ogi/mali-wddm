/* SPDX-License-Identifier: MIT */
#include "pan_kmod_wddm2.h"

#include <string.h>

#pragma pack(push, 1)
typedef struct magi_wddm2_esc_id {
    magi_escape_header_t   hdr;
    magi_adapter_caps_v1_t caps;
} magi_wddm2_esc_id_t;

typedef struct magi_wddm2_esc_submit {
    magi_escape_header_t  hdr;
    magi_job_submit_req_t req;
} magi_wddm2_esc_submit_t;

typedef struct magi_wddm2_esc_wait {
    magi_escape_header_t  hdr;
    magi_fence_wait_req_t req;
} magi_wddm2_esc_wait_t;

typedef struct magi_wddm2_esc_bo_map {
    magi_escape_header_t hdr;
    magi_bo_map_req_t    req;
} magi_wddm2_esc_bo_map_t;

typedef struct magi_wddm2_esc_bo_unmap {
    magi_escape_header_t hdr;
    magi_bo_unmap_req_t  req;
} magi_wddm2_esc_bo_unmap_t;
#pragma pack(pop)

bool magi_wddm2_dev_init(magi_wddm2_dev_t *dev, const magi_wddm2_transport_t *transport)
{
    magi_wddm2_esc_id_t pkt;

    if (!dev || !transport || !transport->escape) {
        return false;
    }

    memset(dev, 0, sizeof(*dev));
    dev->transport = *transport;

    memset(&pkt, 0, sizeof(pkt));
    pkt.hdr.magic         = MAGI_ESCAPE_MAGIC;
    pkt.hdr.version       = MAGI_ESCAPE_VERSION;
    pkt.hdr.opcode        = MAGI_ESC_OP_QUERY_IDENTITY;
    pkt.hdr.payload_bytes = sizeof(pkt.caps);

    if (dev->transport.escape(dev->transport.user_ctx, &pkt, (uint32_t)sizeof(pkt)) != 0 ||
        pkt.hdr.status != 0) {
        return false;
    }
    /* Fail closed on non-Magi adapters (Nagi BD-611 coexistence invariant). */
    if (pkt.caps.magic != MAGI_CAPS_MAGIC || pkt.caps.version != MAGI_CAPS_VERSION) {
        return false;
    }

    dev->caps                = pkt.caps;
    dev->texture_features[0] = pkt.caps.reserved[0];
    dev->texture_features[1] = pkt.caps.reserved[1];
    dev->texture_features[2] = pkt.caps.reserved[2];
    dev->texture_features[3] = pkt.caps.reserved[3];
    dev->thread_features     = pkt.caps.reserved[4];
    dev->next_gpu_va         = 0x00100000ULL; /* Software fallback VA arena if KMD BO_MAP absent */
    dev->next_bo_handle      = 1u;
    dev->initialized         = true;
    return true;
}

void magi_wddm2_dev_destroy(magi_wddm2_dev_t *dev)
{
    uint32_t i;
    if (!dev) {
        return;
    }
    if (dev->initialized) {
        for (i = 0u; i < MAGI_WDDM2_MAX_BOS; ++i) {
            if (dev->bos[i].in_use) {
                (void)magi_wddm2_bo_release(dev, dev->bos[i].handle);
            }
        }
    }
    memset(dev, 0, sizeof(*dev));
}

bool magi_wddm2_bo_register(
    magi_wddm2_dev_t *dev,
    uint32_t          size,
    uint32_t          flags,
    void             *cpu_va,
    magi_wddm2_bo_t **out_bo)
{
    uint32_t i;
    uint32_t aligned;

    if (!dev || !dev->initialized || size == 0u || size > 0xFFFFF000u || !out_bo) {
        return false;
    }
    if (cpu_va == NULL || (((uintptr_t)cpu_va) & 4095u) != 0u) {
        return false;
    }

    aligned = (size + 4095u) & ~4095u;
    for (i = 0u; i < MAGI_WDDM2_MAX_BOS; ++i) {
        if (!dev->bos[i].in_use) {
            magi_wddm2_esc_bo_map_t pkt;
            memset(&pkt, 0, sizeof(pkt));
            pkt.hdr.magic         = MAGI_ESCAPE_MAGIC;
            pkt.hdr.version       = MAGI_ESCAPE_VERSION;
            pkt.hdr.opcode        = MAGI_ESC_OP_BO_MAP;
            pkt.hdr.payload_bytes = sizeof(pkt.req);
            pkt.req.user_va       = (uint64_t)(uintptr_t)cpu_va;
            pkt.req.size_bytes    = (uint64_t)aligned;
            pkt.req.flags         = flags;

            /* Fail closed: never invent an unmapped synthetic GPU VA when KMD BO_MAP fails. */
            if (dev->transport.escape(dev->transport.user_ctx, &pkt, (uint32_t)sizeof(pkt)) != 0 ||
                pkt.hdr.status != 0 ||
                pkt.req.out_handle == 0u ||
                pkt.req.out_gpu_va == 0ULL) {
                return false;
            }

            uint32_t next_h = dev->next_bo_handle++;
            if (next_h == 0u) {
                next_h = dev->next_bo_handle++;
            }
            dev->bos[i].handle     = next_h;
            dev->bos[i].kmd_handle = pkt.req.out_handle;
            dev->bos[i].size       = aligned;
            dev->bos[i].gpu_va     = pkt.req.out_gpu_va;
            dev->bos[i].cpu_va     = cpu_va;
            dev->bos[i].flags      = flags;
            dev->bos[i].in_use     = true;
            dev->bos[i].kmd_mapped = true;
            *out_bo = &dev->bos[i];
            return true;
        }
    }
    return false;
}

bool magi_wddm2_bo_release(magi_wddm2_dev_t *dev, uint32_t handle)
{
    uint32_t i;

    if (!dev || !dev->initialized || handle == 0u) {
        return false;
    }

    for (i = 0u; i < MAGI_WDDM2_MAX_BOS; ++i) {
        if (dev->bos[i].in_use && dev->bos[i].handle == handle) {
            if (dev->bos[i].kmd_mapped && dev->bos[i].kmd_handle != 0u) {
                magi_wddm2_esc_bo_unmap_t pkt;
                memset(&pkt, 0, sizeof(pkt));
                pkt.hdr.magic         = MAGI_ESCAPE_MAGIC;
                pkt.hdr.version       = MAGI_ESCAPE_VERSION;
                pkt.hdr.opcode        = MAGI_ESC_OP_BO_UNMAP;
                pkt.hdr.payload_bytes = sizeof(pkt.req);
                pkt.req.handle        = dev->bos[i].kmd_handle;
                (void)dev->transport.escape(dev->transport.user_ctx, &pkt, (uint32_t)sizeof(pkt));
            }
            memset(&dev->bos[i], 0, sizeof(dev->bos[i]));
            return true;
        }
    }
    return false;
}

bool magi_wddm2_submit_jm_ex(
    magi_wddm2_dev_t *dev,
    uint32_t          slot,
    uint64_t          jc_gpu_va,
    uint32_t          config_flags,
    uint32_t         *out_fence_id)
{
    magi_wddm2_esc_submit_t pkt;

    if (!dev || !dev->initialized || slot >= 3u ||
        (config_flags & ~MAGI_JOB_SUBMIT_FLAG_SKIP_CPU_FLUSH) != 0u) {
        return false;
    }

    memset(&pkt, 0, sizeof(pkt));
    pkt.hdr.magic         = MAGI_ESCAPE_MAGIC;
    pkt.hdr.version       = MAGI_ESCAPE_VERSION;
    pkt.hdr.opcode        = MAGI_ESC_OP_SUBMIT_JOB;
    pkt.hdr.payload_bytes = sizeof(pkt.req);
    pkt.req.slot          = slot;
    pkt.req.as_id         = 0u;
    pkt.req.jc_gpu_va     = jc_gpu_va;
    pkt.req.config_flags  = config_flags;

    if (dev->transport.escape(dev->transport.user_ctx, &pkt, (uint32_t)sizeof(pkt)) != 0 ||
        pkt.hdr.status != 0) {
        return false;
    }
    if (out_fence_id) {
        *out_fence_id = pkt.req.out_fence_id;
    }
    return true;
}

bool magi_wddm2_submit_jm(
    magi_wddm2_dev_t *dev,
    uint32_t          slot,
    uint64_t          jc_gpu_va,
    uint32_t         *out_fence_id)
{
    return magi_wddm2_submit_jm_ex(dev, slot, jc_gpu_va, 0u, out_fence_id);
}

bool magi_wddm2_wait_fence_ex(
    magi_wddm2_dev_t *dev,
    uint32_t          slot,
    uint32_t          target_fence,
    uint32_t          timeout_ms,
    bool              skip_cpu_inval)
{
    magi_wddm2_esc_wait_t pkt;

    if (!dev || !dev->initialized || slot >= 3u) {
        return false;
    }

    memset(&pkt, 0, sizeof(pkt));
    pkt.hdr.magic         = MAGI_ESCAPE_MAGIC;
    pkt.hdr.version       = MAGI_ESCAPE_VERSION;
    pkt.hdr.opcode        = MAGI_ESC_OP_WAIT_FENCE;
    pkt.hdr.payload_bytes = sizeof(pkt.req);
    pkt.req.slot          = slot | (skip_cpu_inval ? MAGI_FENCE_WAIT_FLAG_NO_CPU_INVAL : 0u);
    pkt.req.target_fence  = target_fence;
    pkt.req.timeout_ms    = timeout_ms;

    if (dev->transport.escape(dev->transport.user_ctx, &pkt, (uint32_t)sizeof(pkt)) != 0 ||
        pkt.hdr.status != 0) {
        return false;
    }
    return ((int32_t)(pkt.req.completed_fence - target_fence)) >= 0;
}

bool magi_wddm2_wait_fence(
    magi_wddm2_dev_t *dev,
    uint32_t          slot,
    uint32_t          target_fence,
    uint32_t          timeout_ms)
{
    return magi_wddm2_wait_fence_ex(dev, slot, target_fence, timeout_ms, false);
}
