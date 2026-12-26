/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../magi_caps.h"
#include "../magi_escape.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    magi_adapter_caps_v1_t caps;
    memset(&caps, 0, sizeof(caps));
    caps.magic   = MAGI_CAPS_MAGIC;
    caps.version = MAGI_CAPS_VERSION;
    caps.size    = sizeof(caps);
    caps.flags   = MAGI_CAP_FLAG_DISPLAY_ONLY;

    assert(sizeof(caps) == MAGI_CAPS_BYTES);
    assert(caps.magic == 0x4947414Du);
    assert(caps.size == 128u);

    magi_escape_header_t esc;
    memset(&esc, 0, sizeof(esc));
    esc.magic   = MAGI_ESCAPE_MAGIC;
    esc.version = MAGI_ESCAPE_VERSION;
    esc.opcode  = MAGI_ESC_OP_QUERY_IDENTITY;
    assert(sizeof(esc) == 24u);
    assert(sizeof(magi_bo_map_req_t) == 32u);
    assert(sizeof(magi_job_submit_req_t) == 32u);
    assert(sizeof(magi_fence_wait_req_t) == 16u);
    assert(MAGI_BO_MAP_FLAG_GPU_ONLY == (1u << 2));
    assert((MAGI_BO_MAP_FLAG_GPU_ONLY & (MAGI_BO_MAP_FLAG_EXEC | MAGI_BO_MAP_FLAG_READONLY)) == 0u);
    assert(MAGI_JOB_SUBMIT_FLAG_SKIP_CPU_FLUSH == (1u << 0));
    assert((MAGI_FENCE_WAIT_SLOT_MASK & MAGI_FENCE_WAIT_FLAG_NO_CPU_INVAL) == 0u);
    assert(MAGI_FENCE_WAIT_SLOT_MASK == 0xFFu);
    assert(MAGI_FENCE_WAIT_FLAG_NO_CPU_INVAL == (1u << 31));

    printf("magi_contract_test: PASS\n");
    return 0;
}
