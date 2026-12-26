/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* AArch64 4-level 4 KB granule LPAE page-table encoding for Arm Mali Bifrost/Valhall MMU. */
#define MALI_LPAE_PAGE_SHIFT       12u
#define MALI_LPAE_PAGE_SIZE        (1ULL << MALI_LPAE_PAGE_SHIFT)
#define MALI_LPAE_PAGE_MASK        (MALI_LPAE_PAGE_SIZE - 1ULL)
#define MALI_LPAE_ENTRIES_PER_LVL  512u
#define MALI_LPAE_ADDR_MASK        0x0000FFFFFFFFF000ULL /* PA[47:12] */

#define MALI_LPAE_TYPE_INVALID     0ULL
#define MALI_LPAE_TYPE_BLOCK       1ULL
#define MALI_LPAE_TYPE_TABLE       3ULL
#define MALI_LPAE_TYPE_PAGE        3ULL

/* Lower attributes */
#define MALI_LPAE_ATTR_IDX_SHIFT   2u
#define MALI_LPAE_ATTR_IDX_GPU_WB  2u /* AS_MEMATTR[2]=0x88 INNER_OUTER_WB|SH_MIDGARD_INNER */
#define MALI_LPAE_AP_RW_UNPRIV     (1ULL << 6) /* AP[2:1] = 01 (EL0/GPU RW) */
#define MALI_LPAE_AP_RO_UNPRIV     (3ULL << 6) /* AP[2:1] = 11 (EL0/GPU RO) */
#define MALI_LPAE_SH_NONE          (0ULL << 8)
#define MALI_LPAE_SH_OUTER         (2ULL << 8)
#define MALI_LPAE_SH_INNER         (3ULL << 8)
#define MALI_LPAE_ACCESS_FLAG      (1ULL << 10)

/* Upper attributes */
#define MALI_LPAE_XN               (1ULL << 54) /* Execute-never */

typedef enum mali_lpae_perm {
    MALI_LPAE_PERM_RO = 0,
    MALI_LPAE_PERM_RW = 1,
    MALI_LPAE_PERM_RX = 2,
    MALI_LPAE_PERM_RWX = 3,
} mali_lpae_perm_t;

/* Extract 9-bit page-table index for level 0..3 (L0=[47:39], L1=[38:30], L2=[29:21], L3=[20:12]). */
uint32_t mali_lpae_level_index(uint64_t va, uint32_t level);

/* Build an L0/L1/L2 table descriptor pointing to a 4 KB-aligned next-level table.
 * Returns 0 (invalid) if next_table_pa is misaligned or exceeds 48-bit physical address space. */
uint64_t mali_lpae_make_table_pte(uint64_t next_table_pa);

/* Build an L3 4 KB page descriptor.
 * Returns 0 (invalid) if pa is misaligned, exceeds 48 bits, or mem_attr_idx > 7. */
uint64_t mali_lpae_make_page_pte(uint64_t pa, mali_lpae_perm_t perm, uint8_t mem_attr_idx, bool inner_shareable);

/* Decode physical address and validity from a page or table PTE. */
bool mali_lpae_pte_is_valid(uint64_t pte);
uint64_t mali_lpae_pte_pa(uint64_t pte);
