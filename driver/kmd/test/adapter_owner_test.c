/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../adapter_owner.h"

#include <stdio.h>

static int assert_true(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        return 1;
    }
    return 0;
}

int main(void)
{
    int fails = 0;
    magi_adapter_registry_t reg;
    int ctx_a = 1;
    int ctx_b = 2;
    uint32_t slot = 99u;

    magi_adapter_registry_init(&reg);

    /* Single-adapter guard refuses 2nd adapter when allow_concurrent=false */
    fails += assert_true(magi_adapter_registry_acquire(&reg, 0x1000u, &ctx_a, false, &slot), "acquire A");
    fails += assert_true(slot == 0u && reg.active_count == 1u, "A in slot 0");
    fails += assert_true(!magi_adapter_registry_acquire(&reg, 0x2000u, &ctx_b, false, &slot), "single-adapter guard rejects B");

    /* Concurrent multi-GPU mode admits B into distinct slot and isolates poison */
    fails += assert_true(magi_adapter_registry_acquire(&reg, 0x2000u, &ctx_b, true, &slot), "acquire B concurrent");
    fails += assert_true(slot == 1u && reg.active_count == 2u, "B in slot 1");
    fails += assert_true(!magi_adapter_registry_acquire(&reg, 0x2000u, &ctx_b, true, &slot), "duplicate PDO rejected");

    fails += assert_true(magi_adapter_registry_poison(&reg, 0x2000u), "poison B");
    fails += assert_true(magi_adapter_registry_is_poisoned(&reg, 0x2000u), "B is poisoned");
    fails += assert_true(!magi_adapter_registry_is_poisoned(&reg, 0x1000u), "A unaffected by B poison");
    fails += assert_true(magi_adapter_registry_find(&reg, 0x1000u) == &ctx_a, "find A");
    fails += assert_true(magi_adapter_registry_find(&reg, 0x2000u) == &ctx_b, "find B");

    fails += assert_true(magi_adapter_registry_release(&reg, 0x2000u), "release B");
    fails += assert_true(reg.active_count == 1u, "count=1 after B release");
    fails += assert_true(magi_adapter_registry_release(&reg, 0x1000u), "release A");
    fails += assert_true(reg.active_count == 0u, "count=0 after A release");

    if (fails == 0) {
        puts("adapter_owner_test: PASS");
    }
    return fails ? 1 : 0;
}
