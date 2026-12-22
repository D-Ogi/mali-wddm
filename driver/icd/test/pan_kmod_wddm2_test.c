/* SPDX-License-Identifier: MIT */
#include "../pan_kmod_wddm2.h"

#include <stdio.h>
#include <string.h>

typedef struct fake_kmd {
    bool     valid_magic;
    uint32_t last_fence;
    uint64_t last_jc_va;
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
        return 0;
    }
    if (hdr->opcode == MAGI_ESC_OP_SUBMIT_JOB) {
        magi_job_submit_req_t *req = (magi_job_submit_req_t *)(hdr + 1);
        k->last_jc_va     = req->jc_gpu_va;
        req->out_fence_id = ++k->last_fence;
        return 0;
    }
    if (hdr->opcode == MAGI_ESC_OP_WAIT_FENCE) {
        magi_fence_wait_req_t *req = (magi_fence_wait_req_t *)(hdr + 1);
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
    fake_kmd_t kmd = { false, 0u, 0ULL };
    magi_wddm2_transport_t tr = { &kmd, fake_escape };
    magi_wddm2_dev_t dev;
    magi_wddm2_bo_t *bo = NULL;
    uint32_t fence = 0u;
    uint8_t dummy_mem[4096];

    /* 1. Non-Magi adapter must fail closed (BD-611 coexistence rule) */
    fails += assert_true(!magi_wddm2_dev_init(&dev, &tr), "non-Magi adapter rejected");

    /* 2. Qualified Mali-G52 adapter succeeds */
    kmd.valid_magic = true;
    fails += assert_true(magi_wddm2_dev_init(&dev, &tr), "Magi adapter initialized");
    fails += assert_true(dev.caps.gpu_id == 0x74021000u, "Mali-G52 GPU_ID propagated");

    /* 3. BO registration + guard-page VA allocation + JM submit + fence wait */
    fails += assert_true(magi_wddm2_bo_register(&dev, 1024u, 0u, dummy_mem, &bo), "BO registered");
    fails += assert_true(bo != NULL && bo->size == 4096u && bo->gpu_va == 0x00100000ULL, "BO 4KB aligned VA");
    fails += assert_true(magi_wddm2_submit_jm(&dev, 1u, bo->gpu_va, &fence), "JM submit OK");
    fails += assert_true(fence == 1u && kmd.last_jc_va == bo->gpu_va, "fence & JC VA match");
    fails += assert_true(magi_wddm2_wait_fence(&dev, 1u, fence, 100u), "fence wait OK");
    fails += assert_true(magi_wddm2_bo_release(&dev, bo->handle), "BO released");

    magi_wddm2_dev_destroy(&dev);

    if (fails == 0) {
        puts("pan_kmod_wddm2_test: PASS");
    }
    return fails ? 1 : 0;
}
