// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Guest hook table (core/arm/dyncom/guest_hooks.cpp): install / find / clear, and that every change
// drops the translated code. Running hooks in dyncom and the JIT: src/tests/core/arm/jit_ppc_diff.cpp
// ("guest hooks", qemu-ppc).

#include <catch2/catch_test_macros.hpp>
#include "core/arm/dyncom/guest_hooks.h"

namespace {
int g_resets = 0;
AzaharGuestHooks::Result A(ARMul_State&, void*) {
    return {};
}
AzaharGuestHooks::Result B(ARMul_State&, void*) {
    return {true, 1};
}
} // namespace

// stands in for arm_dyncom_trans.cpp
void ResetTranslationBuffer() {
    g_resets++;
}

TEST_CASE("guest hooks: table", "[core][hooks]") {
    using namespace AzaharGuestHooks;
    Clear();
    g_resets = 0;
    CHECK(g_table.count == 0);
    CHECK_FALSE(IsHooked(0x100000));
    Clear(); // empty: nothing to drop
    CHECK(g_resets == 0);

    CHECK_FALSE(Install(0x100002, A, nullptr)); // not an ARM PC
    CHECK_FALSE(Install(0x100000, nullptr, nullptr));
    CHECK(g_resets == 0);

    int tag = 0;
    CHECK(Install(0x100000, A, &tag));
    CHECK(g_resets == 1);
    CHECK(IsHooked(0x100000));
    CHECK_FALSE(IsHooked(0x100004));
    CHECK(Find(0x100000) == 0);
    CHECK(g_table.user[0] == &tag);

    // the same PC again: the function changes, no new entry
    CHECK(Install(0x100000, B, nullptr));
    CHECK(g_table.count == 1);
    CHECK(g_table.fn[0] == B);
    CHECK(g_resets == 2);

    for (u32 i = 1; i < MaxHooks; i++)
        CHECK(Install(0x200000 + 4 * i, A, nullptr));
    CHECK(g_table.count == MaxHooks);
    CHECK_FALSE(Install(0x300000, A, nullptr)); // full
    CHECK(Find(0x200000 + 4 * (MaxHooks - 1)) == static_cast<int>(MaxHooks - 1));

    const int before = g_resets;
    Clear();
    CHECK(g_table.count == 0);
    CHECK_FALSE(IsHooked(0x100000));
    CHECK(g_resets == before + 1);
}
