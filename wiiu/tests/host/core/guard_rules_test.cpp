// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// core/wiiu/pagemarks/guard_rules.h: inplacewait, the first CPU write to a page GX2 reads in place drains the GPU.
#include <catch2/catch_test_macros.hpp>
#include "core/wiiu/pagemarks/guard_rules.h"

using Memory::GuardRules::InPlaceQueuedMs;
using Memory::GuardRules::InPlaceWriteDrains;

TEST_CASE("inplacewait: first write after an in-place bind drains once", "[core][inplacewait]") {
    const u32 bound = 5001, now = 5200;
    CHECK(InPlaceWriteDrains(true, true, bound, now, 0));
    CHECK(InPlaceWriteDrains(true, true, bound, now, bound)); // drained at the bind itself: again
    CHECK_FALSE(InPlaceWriteDrains(true, true, bound, now, bound + 1)); // drained after the bind
    CHECK_FALSE(InPlaceWriteDrains(false, true, bound, now, 0));        // not the first write
    CHECK_FALSE(InPlaceWriteDrains(true, false, bound, now, 0));        // inplacewait=0
    CHECK_FALSE(InPlaceWriteDrains(true, true, 0, now, 0));             // never bound in place
}

TEST_CASE("inplacewait: binds older than the GPU's lag are done", "[core][inplacewait]") {
    const u32 bound = 7;
    CHECK(InPlaceWriteDrains(true, true, bound, bound + InPlaceQueuedMs - 1, 0));
    CHECK_FALSE(InPlaceWriteDrains(true, true, bound, bound + InPlaceQueuedMs, 0));
}

TEST_CASE("inplacewait: wrapping millisecond counters", "[core][inplacewait]") {
    const u32 bound = 0xFFFFFF01, now = 0x00000011; // 272 ms later, across the wrap
    CHECK(InPlaceWriteDrains(true, true, bound, now, 0xFFFFFE01));
    CHECK_FALSE(InPlaceWriteDrains(true, true, bound, now, 0x00000001)); // drained after (wrapped)
}
