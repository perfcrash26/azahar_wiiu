// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// LDREX / STREX reservation rules of the dyncom interpreter (ARMul_State::TakeExclusiveAccess,
// SwitchExclusive). The reservation is per core, and the cores and threads take turns on one host
// thread: a thread switch drops it (as the kernel's CLREX) and a store by the other core shows as a
// changed value. Pure, host unit test wiiu/tests/host/core/exclusive_rules_test.cpp.
#pragma once

#include "common/common_types.h"

namespace ExclusiveRules {

struct StrexResult {
    bool store; // the STREX stores (returns 0 to the guest)
    bool lost;  // the value changed since the LDREX (with check off the store still goes on)
};

/// STREX to `address` with the reservation held or not; reserved_address / reserved_value: what the
/// LDREX was given and read; read_now() reads the value at address now (only called when needed);
/// check: the battery key exclusive (default on), off = the old behaviour
template <typename ReadNow>
StrexResult Strex(bool held, u32 reserved_address, u64 reserved_value, u32 address, bool check,
                  ReadNow&& read_now) {
    if (!held)
        return {false, false};
    if (reserved_address != address)
        return {true, false};
    if (read_now() == reserved_value)
        return {true, false};
    return {!check, true};
}

/// A thread switch drops a held reservation (check on)
constexpr bool SwitchDrops(bool check, bool held) {
    return check && held;
}

} // namespace ExclusiveRules
