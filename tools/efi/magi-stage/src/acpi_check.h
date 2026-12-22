/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAGI_ACPI_HDR_SIZE 36u

typedef struct magi_acpi_summary {
    char     signature[5];
    char     oem_id[7];
    char     oem_table_id[9];
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    bool     checksum_ok;
} magi_acpi_summary_t;

/* Validate an ACPI SDT header (size bounds + 8-bit sum == 0) and extract metadata.
 * Pure freestanding C11; shared between magi-stage.efi (AArch64) and host unit tests. */
bool magi_acpi_validate_table(const uint8_t * buf, size_t buf_len, magi_acpi_summary_t * out);
