/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <stdint.h>

/* Private D3DKMTEscape wire header for Magi diagnostics and bring-up.
 * Write/raw MMIO opcodes are compiled out unless MAGI_WDDM_LAB_FLAVOUR is set. */
#define MAGI_ESCAPE_MAGIC      0x4547414Du /* 'MAGE' */
#define MAGI_ESCAPE_VERSION    1u

typedef enum magi_escape_op {
    MAGI_ESC_OP_QUERY_IDENTITY = 1u, /* Read-only adapter and GPU_ID query (release allowed) */
    MAGI_ESC_OP_QUERY_STATS    = 2u, /* Read-only submission and fault counters (release allowed) */
    MAGI_ESC_OP_LAB_MMIO_READ  = 0x1001u, /* Gated: MAGI_WDDM_LAB_FLAVOUR only */
} magi_escape_op_t;

typedef struct magi_escape_header {
    uint32_t magic;
    uint32_t version;
    uint32_t opcode;
    uint32_t payload_bytes;
    int32_t  status;
    uint32_t reserved;
} magi_escape_header_t;

typedef char magi_escape_header_size_check[
    sizeof(magi_escape_header_t) == 24u ? 1 : -1];
