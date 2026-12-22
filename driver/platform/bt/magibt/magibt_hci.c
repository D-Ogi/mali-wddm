/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Pure-C11 Bluetooth H4 UART HCI packet framer (host unit-testable).
 */
#include "magibt_hci.h"

#include <string.h>

void magi_h4_framer_reset(magi_h4_framer_t * f)
{
    if (!f) {
        return;
    }
    f->len      = 0u;
    f->expected = 0u;
}

uint32_t magi_h4_expected_length(const uint8_t * buf, uint32_t len)
{
    if (!buf || len == 0u) {
        return 0u;
    }

    switch (buf[0]) {
        case H4_TYPE_EVENT:
            /* [0]=0x04, [1]=event_code, [2]=param_len */
            if (len < 3u) return 0u;
            return 3u + (uint32_t)buf[2];

        case H4_TYPE_ACL_DATA:
            /* [0]=0x02, [1..2]=handle+flags, [3..4]=LE data_len */
            if (len < 5u) return 0u;
            return 5u + ((uint32_t)buf[3] | ((uint32_t)buf[4] << 8));

        case H4_TYPE_SCO_DATA:
            /* [0]=0x03, [1..2]=handle, [3]=data_len */
            if (len < 4u) return 0u;
            return 4u + (uint32_t)buf[3];

        case H4_TYPE_COMMAND:
            /* [0]=0x01, [1..2]=opcode, [3]=param_len */
            if (len < 4u) return 0u;
            return 4u + (uint32_t)buf[3];

        default:
            return 0xFFFFFFFFu; /* Invalid indicator */
    }
}

bool magi_h4_framer_push(magi_h4_framer_t * f, uint8_t byte)
{
    if (!f) {
        return false;
    }

    if (f->len == 0u) {
        if (byte != H4_TYPE_EVENT && byte != H4_TYPE_ACL_DATA && byte != H4_TYPE_SCO_DATA) {
            return false; /* Re-sync until valid RX indicator */
        }
    }

    if (f->len >= MAGI_BT_MAX_PKT) {
        magi_h4_framer_reset(f);
        return false;
    }

    f->buf[f->len++] = byte;
    if (f->expected == 0u) {
        uint32_t exp = magi_h4_expected_length(f->buf, f->len);
        if (exp == 0xFFFFFFFFu || exp > MAGI_BT_MAX_PKT) {
            magi_h4_framer_reset(f);
            return false;
        }
        f->expected = exp;
    }

    return (f->expected > 0u && f->len >= f->expected);
}
