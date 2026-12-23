/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef MAGI_ANDROID_BCB_H
#define MAGI_ANDROID_BCB_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/*
 * Rockchip / libavb_ab AvbABData layout stored at byte offset 2048 (0x800, LBA +4)
 * of the GPT "misc" partition, verified directly from DOOGEE U10 stock u-boot.elf
 * (avb_ab_data_verify_and_byteswap / avb_ab_data_init):
 *   bytes 0..3:   magic = "\0AB0"
 *   byte  4:      version_major = 1
 *   byte  5:      version_minor = 0
 *   bytes 6..7:   reserved1[2]
 *   bytes 8..15:  slots[2] (each: priority, tries_remaining, successful_boot, reserved)
 *   bytes 16..27: reserved2[12]
 *   bytes 28..31: big-endian IEEE 802.3 CRC32 of bytes [0..27]
 */
#define MAGI_BCB_OFFSET_BYTES     2048u
#define MAGI_BCB_VERSION_MAJOR    1u
#define MAGI_BCB_VERSION_MINOR    0u
#define MAGI_BCB_MAX_SLOTS        2u
#define MAGI_BCB_SLOT_A           0u /* Android */
#define MAGI_BCB_SLOT_B           1u /* Magi EDK II UEFI / Windows 11 ARM64 */

#define MAGI_SLOT_FLAG_SUCCESSFUL 0x01u

#pragma pack(push, 1)
typedef struct magi_slot_metadata {
    uint8_t priority;        /* 0..15, higher wins */
    uint8_t tries_remaining; /* 0..7 */
    uint8_t successful_boot; /* 0 or 1 */
    uint8_t reserved;
} magi_slot_metadata_t;

typedef struct magi_bcb_v1 {
    uint8_t              magic[4];                     /* 0..3:   "\0AB0" */
    uint8_t              version_major;                /* 4:      1 */
    uint8_t              version_minor;                /* 5:      0 */
    uint8_t              reserved1[2];                 /* 6..7:   0 */
    magi_slot_metadata_t slot_info[MAGI_BCB_MAX_SLOTS];/* 8..15:  2 x 4 bytes */
    uint8_t              reserved2[12];                /* 16..27: 0 */
    uint8_t              crc32_be[4];                  /* 28..31: big-endian IEEE CRC32 of [0..27] */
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
