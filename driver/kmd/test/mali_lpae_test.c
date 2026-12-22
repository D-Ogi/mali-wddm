/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../mali_lpae.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    /* Verify 4-level 4 KB VA index split:
     * L0=5, L1=17, L2=300, L3=511 */
    uint64_t va = (5ULL << 39) | (17ULL << 30) | (300ULL << 21) | (511ULL << 12) | 0xABCu;
    assert(mali_lpae_level_index(va, 0u) == 5u);
    assert(mali_lpae_level_index(va, 1u) == 17u);
    assert(mali_lpae_level_index(va, 2u) == 300u);
    assert(mali_lpae_level_index(va, 3u) == 511u);

    /* Table descriptor round-trip */
    uint64_t tbl_pa = 0x0000000081234000ULL;
    uint64_t tpte = mali_lpae_make_table_pte(tbl_pa);
    assert(mali_lpae_pte_is_valid(tpte));
    assert((tpte & 3ULL) == MALI_LPAE_TYPE_TABLE);
    assert(mali_lpae_pte_pa(tpte) == tbl_pa);

    /* Reject misaligned and >48-bit addresses */
    assert(mali_lpae_make_table_pte(tbl_pa + 4ULL) == 0ULL);
    assert(mali_lpae_make_table_pte(1ULL << 48) == 0ULL);

    /* Data RW page must set AF, RW_UNPRIV, XN, inner shareable */
    uint64_t page_pa = 0x000000010A550000ULL;
    uint64_t pte_rw = mali_lpae_make_page_pte(page_pa, MALI_LPAE_PERM_RW, 2u, true);
    assert(mali_lpae_pte_is_valid(pte_rw));
    assert(mali_lpae_pte_pa(pte_rw) == page_pa);
    assert((pte_rw & MALI_LPAE_ACCESS_FLAG) != 0ULL);
    assert((pte_rw & MALI_LPAE_XN) != 0ULL);
    assert((pte_rw & MALI_LPAE_SH_INNER) == MALI_LPAE_SH_INNER);
    assert(((pte_rw >> MALI_LPAE_ATTR_IDX_SHIFT) & 7ULL) == 2ULL);

    /* Shader RX page must clear XN and set RO_UNPRIV */
    uint64_t pte_rx = mali_lpae_make_page_pte(page_pa, MALI_LPAE_PERM_RX, 0u, false);
    assert(mali_lpae_pte_is_valid(pte_rx));
    assert((pte_rx & MALI_LPAE_XN) == 0ULL);
    assert((pte_rx & MALI_LPAE_AP_RO_UNPRIV) == MALI_LPAE_AP_RO_UNPRIV);

    /* Reject out-of-range mem_attr_idx and misaligned PA */
    assert(mali_lpae_make_page_pte(page_pa, MALI_LPAE_PERM_RW, 8u, true) == 0ULL);
    assert(mali_lpae_make_page_pte(page_pa + 16ULL, MALI_LPAE_PERM_RW, 0u, true) == 0ULL);

    printf("mali_lpae_test: PASS\n");
    return 0;
}
