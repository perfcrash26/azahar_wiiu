// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// core/arm/skyeye_common/exclusive_rules.h: LDREX / STREX fail as on the console when another
// thread or core came in between (lost lock / event updates before the fix).
#include <catch2/catch_test_macros.hpp>
#include "core/arm/skyeye_common/exclusive_rules.h"

using ExclusiveRules::Strex;
using ExclusiveRules::SwitchDrops;

namespace {
constexpr u32 kAddr = 0x08001230;
auto Reads(u64 v, int& calls) {
    return [v, &calls]() -> u64 {
        calls++;
        return v;
    };
}
} // namespace

TEST_CASE("STREX: stores with the reservation held and the value unchanged", "[core][exclusive]") {
    int calls = 0;
    const auto r = Strex(true, kAddr, 5, kAddr, true, Reads(5, calls));
    CHECK(r.store);
    CHECK_FALSE(r.lost);
    CHECK(calls == 1);
}

TEST_CASE("STREX: fails when another core stored in between", "[core][exclusive]") {
    int calls = 0;
    const auto r = Strex(true, kAddr, 5, kAddr, true, Reads(6, calls));
    CHECK_FALSE(r.store);
    CHECK(r.lost);
}

TEST_CASE("STREX: exclusive=0 keeps the old behaviour (stores, counted as lost)", "[core][exclusive]") {
    int calls = 0;
    const auto r = Strex(true, kAddr, 5, kAddr, false, Reads(6, calls));
    CHECK(r.store);
    CHECK(r.lost);
}

TEST_CASE("STREX: no reservation fails without reading memory", "[core][exclusive]") {
    int calls = 0;
    const auto r = Strex(false, kAddr, 5, kAddr, true, Reads(5, calls));
    CHECK_FALSE(r.store);
    CHECK(calls == 0);
}

TEST_CASE("STREX: another address in the granule stores without a value check", "[core][exclusive]") {
    int calls = 0;
    const auto r = Strex(true, kAddr, 5, kAddr + 4, true, Reads(6, calls));
    CHECK(r.store);
    CHECK_FALSE(r.lost);
    CHECK(calls == 0);
}

TEST_CASE("thread switch drops the reservation (CLREX)", "[core][exclusive]") {
    CHECK(SwitchDrops(true, true));
    CHECK_FALSE(SwitchDrops(true, false));
    CHECK_FALSE(SwitchDrops(false, true)); // exclusive=0
}
