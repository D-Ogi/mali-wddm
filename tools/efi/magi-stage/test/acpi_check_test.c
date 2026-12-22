/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../src/acpi_check.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define EXPECT(cond, msg)                                                 \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, msg); \
            g_failures++;                                                 \
        }                                                                 \
    } while (0)

static void build_test_table(uint8_t * buf, size_t len)
{
    uint8_t sum = 0;
    size_t i;

    memset(buf, 0, len);
    memcpy(buf + 0, "PPTT", 4);
    buf[4] = (uint8_t)(len & 0xFFu);
    buf[5] = (uint8_t)((len >> 8) & 0xFFu);
    buf[8] = 2u; /* revision */
    memcpy(buf + 10, "MAGI  ", 6);
    memcpy(buf + 16, "RK3562U ", 8);

    for (i = 0; i < len; i++) {
        sum = (uint8_t)(sum + buf[i]);
    }
    buf[9] = (uint8_t)(0u - sum);
}

int main(void)
{
    uint8_t tbl[64];
    magi_acpi_summary_t s;

    build_test_table(tbl, sizeof(tbl));
    EXPECT(magi_acpi_validate_table(tbl, sizeof(tbl), &s), "valid table passes");
    EXPECT(strcmp(s.signature, "PPTT") == 0, "signature decoded");
    EXPECT(strcmp(s.oem_id, "MAGI  ") == 0, "oem_id decoded");
    EXPECT(strcmp(s.oem_table_id, "RK3562U ") == 0, "oem_table_id decoded");
    EXPECT(s.length == sizeof(tbl), "length decoded");
    EXPECT(s.revision == 2u, "revision decoded");
    EXPECT(s.checksum_ok, "checksum_ok set");

    /* Corrupt 1 byte -> must fail closed. */
    tbl[40] ^= 0x01u;
    EXPECT(!magi_acpi_validate_table(tbl, sizeof(tbl), &s), "corrupt checksum fails");

    /* Truncated buffer -> must fail closed. */
    build_test_table(tbl, sizeof(tbl));
    EXPECT(!magi_acpi_validate_table(tbl, 32u, &s), "short buffer fails");
    EXPECT(!magi_acpi_validate_table(tbl, 60u, &s), "length > buf_len fails");

    if (g_failures == 0) {
        printf("acpi_check_test: PASS\n");
    }
    return g_failures == 0 ? 0 : 1;
}
