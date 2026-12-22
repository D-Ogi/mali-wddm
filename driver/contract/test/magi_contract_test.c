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

    printf("magi_contract_test: PASS\n");
    return 0;
}
