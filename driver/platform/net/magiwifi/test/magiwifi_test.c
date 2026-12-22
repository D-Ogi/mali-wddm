/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../magiwifi_sdio.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    uint32_t c52 = magi_sdio_cmd52_arg(true, 1u, false, 0x0010u, 0xA5u);
    assert((c52 & (1u << 31)) != 0u);
    assert(((c52 >> 28) & 7u) == 1u);
    assert(((c52 >> 9) & 0x1FFFFu) == 0x0010u);
    assert((c52 & 0xFFu) == 0xA5u);

    uint32_t c53 = magi_sdio_cmd53_arg(false, 1u, true, true, 0x0020u, 4u);
    assert((c53 & (1u << 31)) == 0u);
    assert((c53 & (1u << 27)) != 0u);
    assert((c53 & (1u << 26)) != 0u);
    assert((c53 & 0x1FFu) == 4u);

    /* Synthetic SeekWave SKW6621S CIS stream with CISTPL_MANFID (0x20): VID=0x1FFE PID=0x6621 */
    const uint8_t cis[] = {
        0x00u,
        0x21u, 0x02u, 0x0Cu, 0x00u,
        0x20u, 0x04u, 0xFEu, 0x1Fu, 0x21u, 0x66u,
        0xFFu
    };
    uint16_t vid = 0u, pid = 0u;
    assert(magi_sdio_parse_cis_manfid(cis, sizeof(cis), &vid, &pid));
    assert(vid == SKW6621S_SDIO_VENDOR_ID && pid == SKW6621S_SDIO_DEVICE_ID);

    printf("magiwifi_test: PASS\n");
    return 0;
}
