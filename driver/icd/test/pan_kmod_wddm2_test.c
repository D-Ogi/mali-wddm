/* SPDX-License-Identifier: MIT */
#include "../pan_kmod_wddm2.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct fake_kmd {
    bool     valid_magic;
    uint32_t last_fence;
    uint64_t last_jc_va;
    uint32_t last_bo_flags;
    uint32_t last_submit_cfg_flags;
    uint32_t last_wait_slot;
    uint32_t map_calls;
    uint32_t unmap_calls;
    uint32_t last_kmd_handle;
    uint64_t next_kmd_va;
} fake_kmd_t;

static int32_t fake_escape(void *ctx, void *buf, uint32_t bytes)
{
    fake_kmd_t *k = (fake_kmd_t *)ctx;
    magi_escape_header_t *hdr = (magi_escape_header_t *)buf;

    if (!k || !hdr || bytes < sizeof(*hdr) || hdr->magic != MAGI_ESCAPE_MAGIC) {
        return -1;
    }

    if (hdr->opcode == MAGI_ESC_OP_QUERY_IDENTITY) {
        magi_adapter_caps_v1_t *caps = (magi_adapter_caps_v1_t *)(hdr + 1);
        memset(caps, 0, sizeof(*caps));
        caps->magic          = k->valid_magic ? MAGI_CAPS_MAGIC : 0xDEADBEEFu;
        caps->version        = MAGI_CAPS_VERSION;
        caps->size           = sizeof(*caps);
        caps->gpu_id         = 0x74021000u;
        caps->shader_present = 0x3ULL;
        caps->flags          = MAGI_CAP_FLAG_FULL_WDDM | MAGI_CAP_FLAG_JM_SUBMIT;
        caps->reserved[0]    = 0x0001FFFFu; /* TEXTURE_FEATURES_0 */
        caps->reserved[1]    = 0x000000FFu; /* TEXTURE_FEATURES_1 */
        caps->reserved[2]    = 0x0000000Fu; /* TEXTURE_FEATURES_2 */
        caps->reserved[3]    = 0x00000000u; /* TEXTURE_FEATURES_3 */
        caps->reserved[4]    = 0x04006000u; /* THREAD_FEATURES */
        return 0;
    }
    if (hdr->opcode == MAGI_ESC_OP_BO_MAP) {
        magi_bo_map_req_t *req = (magi_bo_map_req_t *)(hdr + 1);
        if ((req->user_va & 4095ULL) != 0ULL || req->size_bytes == 0ULL) {
            hdr->status = -1;
            return -1;
        }
        k->map_calls++;
        k->last_bo_flags   = req->flags;
        req->out_handle    = ++k->last_kmd_handle;
        req->out_gpu_va    = k->next_kmd_va;
        k->next_kmd_va    += req->size_bytes + 4096ULL;
        hdr->status        = 0;
        return 0;
    }
    if (hdr->opcode == MAGI_ESC_OP_BO_UNMAP) {
        magi_bo_unmap_req_t *req = (magi_bo_unmap_req_t *)(hdr + 1);
        if (req->handle == 0u) {
            hdr->status = -1;
            return -1;
        }
        k->unmap_calls++;
        hdr->status = 0;
        return 0;
    }
    if (hdr->opcode == MAGI_ESC_OP_SUBMIT_JOB) {
        magi_job_submit_req_t *req = (magi_job_submit_req_t *)(hdr + 1);
        k->last_jc_va            = req->jc_gpu_va;
        k->last_submit_cfg_flags = req->config_flags;
        req->out_fence_id        = ++k->last_fence;
        return 0;
    }
    if (hdr->opcode == MAGI_ESC_OP_WAIT_FENCE) {
        magi_fence_wait_req_t *req = (magi_fence_wait_req_t *)(hdr + 1);
        k->last_wait_slot    = req->slot;
        req->completed_fence = k->last_fence;
        return 0;
    }
    return -1;
}

static int assert_true(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        return 1;
    }
    return 0;
}

int main(void)
{
    int fails = 0;
    fake_kmd_t kmd = { false, 0u, 0ULL, 0u, 0u, 0u, 0u, 0u, 0u, 0x00200000ULL };
    magi_wddm2_transport_t tr = { &kmd, fake_escape };
    magi_wddm2_dev_t dev;
    magi_wddm2_bo_t *bo = NULL;
    uint32_t fence = 0u;
    uint8_t raw_buf[8192];
    void *aligned_va = (void *)(((uintptr_t)raw_buf + 4095u) & ~(uintptr_t)4095u);

    /* 1. Non-Magi adapter must fail closed (BD-611 coexistence rule) */
    fails += assert_true(!magi_wddm2_dev_init(&dev, &tr), "non-Magi adapter rejected");

    /* 2. Qualified Mali-G52 adapter succeeds and propagates texture/thread features */
    kmd.valid_magic = true;
    fails += assert_true(magi_wddm2_dev_init(&dev, &tr), "Magi adapter initialized");
    fails += assert_true(dev.caps.gpu_id == 0x74021000u, "Mali-G52 GPU_ID propagated");
    fails += assert_true(dev.texture_features[0] == 0x0001FFFFu, "TEXTURE_FEATURES_0 propagated");
    fails += assert_true(dev.thread_features == 0x04006000u, "THREAD_FEATURES propagated");

    /* 3. Page-aligned BO registration maps into KMD AS0 via MAGI_ESC_OP_BO_MAP */
    fails += assert_true(
        magi_wddm2_bo_register(&dev, 1024u, MAGI_BO_MAP_FLAG_EXEC, aligned_va, &bo),
        "BO registered");
    fails += assert_true(
        bo != NULL && bo->kmd_mapped && bo->size == 4096u && bo->gpu_va == 0x00200000ULL,
        "BO KMD-mapped 4KB aligned VA");
    fails += assert_true(kmd.map_calls == 1u, "BO_MAP escape invoked");
    fails += assert_true(kmd.last_bo_flags == MAGI_BO_MAP_FLAG_EXEC, "BO_MAP flags propagated");
    fails += assert_true(magi_wddm2_submit_jm(&dev, 1u, bo->gpu_va, &fence), "JM submit OK");
    fails += assert_true(fence == 1u && kmd.last_jc_va == bo->gpu_va && kmd.last_submit_cfg_flags == 0u, "legacy submit flags == 0");
    fails += assert_true(magi_wddm2_wait_fence(&dev, 1u, fence, 100u), "fence wait OK");
    fails += assert_true(kmd.last_wait_slot == 1u, "legacy wait leaves bit 31 clear");

    /* 4. Extended _ex submit/wait flags and MAGI_BO_MAP_FLAG_GPU_ONLY */
    magi_wddm2_bo_t *gpu_bo = NULL;
    fails += assert_true(
        magi_wddm2_bo_register(&dev, 4096u, MAGI_BO_MAP_FLAG_GPU_ONLY, aligned_va, &gpu_bo),
        "GPU_ONLY BO registered");
    fails += assert_true(kmd.last_bo_flags == MAGI_BO_MAP_FLAG_GPU_ONLY, "GPU_ONLY flag propagated");
    fails += assert_true(
        magi_wddm2_submit_jm_ex(&dev, 0u, gpu_bo->gpu_va, MAGI_JOB_SUBMIT_FLAG_SKIP_CPU_FLUSH, &fence),
        "submit_jm_ex SKIP_CPU_FLUSH OK");
    fails += assert_true(kmd.last_submit_cfg_flags == MAGI_JOB_SUBMIT_FLAG_SKIP_CPU_FLUSH, "SKIP_CPU_FLUSH propagated");
    fails += assert_true(
        !magi_wddm2_submit_jm_ex(&dev, 0u, gpu_bo->gpu_va, (1u << 1), &fence),
        "submit_jm_ex rejects unknown config_flags");
    fails += assert_true(
        magi_wddm2_wait_fence_ex(&dev, 0u, fence, 100u, true),
        "wait_fence_ex skip_cpu_inval=true OK");
    fails += assert_true(
        kmd.last_wait_slot == (0u | MAGI_FENCE_WAIT_FLAG_NO_CPU_INVAL),
        "NO_CPU_INVAL flag set in req.slot");
    fails += assert_true(
        magi_wddm2_wait_fence_ex(&dev, 0u, fence, 100u, false),
        "wait_fence_ex skip_cpu_inval=false OK");
    fails += assert_true(kmd.last_wait_slot == 0u, "skip_cpu_inval=false leaves bit 31 clear");
    fails += assert_true(magi_wddm2_bo_release(&dev, gpu_bo->handle), "GPU_ONLY BO released");
    fails += assert_true(magi_wddm2_bo_release(&dev, bo->handle), "BO released");
    fails += assert_true(kmd.unmap_calls == 2u, "BO_UNMAP escape invoked twice");

    magi_wddm2_dev_destroy(&dev);

    if (fails == 0) {
        puts("pan_kmod_wddm2_test: PASS");
    }
    return fails ? 1 : 0;
}
