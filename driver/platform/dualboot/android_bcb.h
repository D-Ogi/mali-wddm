/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef MAGI_ANDROID_BCB_H
#define MAGI_ANDROID_BCB_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/*
 * Standard AOSP bootloader_message_ab slot_suffix / bootloader_control layout
 * stored at byte offset 2048 (0x800, LBA +4) of the GPT "misc" partition.
 */
#define MAGI_BCB_OFFSET_BYTES     2048u
#define MAGI_BCB_MAGIC            0x42414342u /* 'BCAB' little-endian */
#define MAGI_BCB_VERSION          1u
#define MAGI_BCB_MAX_SLOTS        4u
#define MAGI_BCB_SLOT_A           0u /* Android */
#define MAGI_BCB_SLOT_B           1u /* Magi EDK II UEFI / Windows 11 ARM64 */

#define MAGI_SLOT_FLAG_SUCCESSFUL 0x01u
#define MAGI_SLOT_FLAG_CORRUPTED  0x02u

#pragma pack(push, 1)
typedef struct magi_slot_metadata {
    uint8_t priority;        /* 0..15, higher wins */
    uint8_t tries_remaining; /* 0..7 */
    uint8_t flags;           /* bit0: successful_boot, bit1: verity_corrupted */
    uint8_t reserved;
} magi_slot_metadata_t;

typedef struct magi_bootloader_control {
    char                 slot_suffix[4];           /* "_a\0\0" or "_b\0\0" */
    uint32_t             magic;                    /* 0x42414342 */
    uint8_t              version;                  /* 1 */
    uint8_t              nb_slot;                  /* 2 */
    uint16_t             recovery_tries_remaining; /* 0 */
    uint32_t             merge_status;             /* 0 */
    magi_slot_metadata_t slot_info[MAGI_BCB_MAX_SLOTS];
    uint8_t              reserved1[8];
    uint32_t             crc32_le;                 /* CRC32 of bytes [0..39] */
} magi_bootloader_control_t;
#pragma pack(pop)

/*
 * AOSP bootloader_control is 32 bytes in v1 (slot_suffix[4] + magic(4) + ver(1) +
 * nb_slot(1) + recovery_tries(2) + slot_info[4](16) = 28 bytes, + crc32_le(4) = 32 bytes)
 * OR 44 bytes with merge_status/reserved1 in newer AOSP.
 * Rockchip U-Boot uses the classic 32-byte AOSP v1 struct (BOOT_CTRL_MAGIC=0x42414342).
 */
#pragma pack(push, 1)
typedef struct magi_bcb_v1 {
    char                 slot_suffix[4];           /* 0..3:   "_a\0\0" or "_b\0\0" */
    uint32_t             magic;                    /* 4..7:   0x42414342 */
    uint8_t              version;                  /* 8:      1 */
    uint8_t              nb_slot;                  /* 9:      2 */
    uint16_t             recovery_tries_remaining; /* 10..11: 0 */
    magi_slot_metadata_t slot_info[MAGI_BCB_MAX_SLOTS]; /* 12..27: 16 bytes */
    uint32_t             crc32_le;                 /* 28..31: IEEE CRC32 of [0..27] */
} magi_bcb_v1_t;
#pragma pack(pop)

#ifdef __cplusplus
extern "C" {
#endif

uint32_t magi_bcb_crc32(const uint8_t *data, size_t len);
bool     magi_bcb_v1_is_valid(const magi_bcb_v1_t *bcb);
void     magi_bcb_v1_init(magi_bcb_v1_t *bcb, uint8_t active_slot);
uint8_t  magi_bcb_v1_active_slot(const magi_bcb_v1_t *bcb);
bool     magi_bcb_v1_switch_slot(magi_bcb_v1_t *bcb, uint8_t target_slot);

#ifdef __cplusplus
}
#endif

#endif /* MAGI_ANDROID_BCB_H */
