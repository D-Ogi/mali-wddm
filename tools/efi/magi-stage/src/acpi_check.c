/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "acpi_check.h"

static uint32_t read_le32(const uint8_t * p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

bool magi_acpi_validate_table(const uint8_t * buf, size_t buf_len, magi_acpi_summary_t * out)
{
    uint32_t length;
    uint8_t  sum = 0;
    size_t   i;

    if (!buf || !out) {
        return false;
    }

    for (i = 0; i < sizeof(*out); i++) {
        ((uint8_t *)out)[i] = 0;
    }

    if (buf_len < MAGI_ACPI_HDR_SIZE) {
        return false;
    }

    length = read_le32(buf + 4);
    if (length < MAGI_ACPI_HDR_SIZE || (size_t)length > buf_len) {
        return false;
    }

    for (i = 0; i < 4u; i++) {
        out->signature[i] = (char)buf[i];
    }
    out->signature[4] = '\0';

    for (i = 0; i < 6u; i++) {
        out->oem_id[i] = (char)buf[10u + i];
    }
    out->oem_id[6] = '\0';

    for (i = 0; i < 8u; i++) {
        out->oem_table_id[i] = (char)buf[16u + i];
    }
    out->oem_table_id[8] = '\0';

    out->length   = length;
    out->revision = buf[8];
    out->checksum = buf[9];

    for (i = 0; i < (size_t)length; i++) {
        sum = (uint8_t)(sum + buf[i]);
    }
    out->checksum_ok = (sum == 0u);
    return out->checksum_ok;
}
