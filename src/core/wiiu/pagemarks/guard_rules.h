// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Pure rules of the GPU thread's page guard in MemorySystem (memory.cpp): host unit test
// wiiu/tests/host/core/guard_rules_test.cpp.
#pragma once

#include "common/common_types.h"

namespace Memory::GuardRules {

/// Longer than the GPU can lag behind the GPU thread
constexpr u32 InPlaceQueuedMs = 1000;

/// inplacewait: the first CPU write to a guarded page since it was marked drains the GPU when GX2 got
/// a draw reading the page in place (bound_ms, 0 = never) within the last InPlaceQueuedMs, and no drain
/// happened since (drained_ms). Times are wrapping ms counters.
constexpr bool InPlaceWriteDrains(bool first_write, bool inplace_wait, u32 bound_ms, u32 now_ms,
                                  u32 drained_ms) {
    return first_write && inplace_wait && bound_ms != 0 && now_ms - bound_ms < InPlaceQueuedMs &&
           static_cast<s32>(bound_ms - drained_ms) >= 0;
}

} // namespace Memory::GuardRules
