/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "mali_lpae.h"

uint32_t mali_lpae_level_index(uint64_t va, uint32_t level)
{
    if (level > 3u) return 0u;
    uint32_t shift = 39u - (level * 9u);
    return (uint32_t)((va >> shift) & 0x1FFULL);
}

uint64_t mali_lpae_make_table_pte(uint64_t next_table_pa)
{
    if ((next_table_pa & MALI_LPAE_PAGE_MASK) != 0ULL) return 0ULL;
    if ((next_table_pa & ~MALI_LPAE_ADDR_MASK) != 0ULL) return 0ULL;
    return (next_table_pa & MALI_LPAE_ADDR_MASK) | MALI_LPAE_TYPE_TABLE;
}

uint64_t mali_lpae_make_page_pte(uint64_t pa, mali_lpae_perm_t perm, uint8_t mem_attr_idx, bool inner_shareable)
{
    if ((pa & MALI_LPAE_PAGE_MASK) != 0ULL) return 0ULL;
    if ((pa & ~MALI_LPAE_ADDR_MASK) != 0ULL) return 0ULL;
    if (mem_attr_idx > 7u) return 0ULL;

    uint64_t pte = (pa & MALI_LPAE_ADDR_MASK) | MALI_LPAE_TYPE_PAGE | MALI_LPAE_ACCESS_FLAG;
    pte |= ((uint64_t)(mem_attr_idx & 7u)) << MALI_LPAE_ATTR_IDX_SHIFT;
    pte |= inner_shareable ? MALI_LPAE_SH_INNER : MALI_LPAE_SH_NONE;

    switch (perm) {
        case MALI_LPAE_PERM_RO:
            pte |= MALI_LPAE_AP_RO_UNPRIV | MALI_LPAE_XN;
            break;
        case MALI_LPAE_PERM_RW:
            pte |= MALI_LPAE_AP_RW_UNPRIV | MALI_LPAE_XN;
            break;
        case MALI_LPAE_PERM_RX:
            pte |= MALI_LPAE_AP_RO_UNPRIV;
            break;
        case MALI_LPAE_PERM_RWX:
            pte |= MALI_LPAE_AP_RW_UNPRIV;
            break;
        default:
            return 0ULL;
    }
    return pte;
}

bool mali_lpae_pte_is_valid(uint64_t pte)
{
    return (pte & 1ULL) != 0ULL;
}

uint64_t mali_lpae_pte_pa(uint64_t pte)
{
    if (!mali_lpae_pte_is_valid(pte)) return 0ULL;
    return pte & MALI_LPAE_ADDR_MASK;
}
