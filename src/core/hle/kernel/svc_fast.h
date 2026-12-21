// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include "common/common_types.h"
#include "core/core_timing.h"

namespace Kernel {

/// The cycles the HLE path charges for SVC `id` (SVC::CallSVC adds them before the call); 0 for an
/// unknown id.
u32 SvcCycles(u32 id);

/// svctick (exp5): SVC 0x28 GetSystemTick without the HLE call (no SVC object, kernel lock or host
/// clock reads). Same effect as SVC::CallSVC(0x28): the table's cycles go to the timer, then the
/// timer's ticks are the s64 result, r0 = low word, r1 = high word (SVCWrapper's mapping).
/// The interpreter has already charged the instructions before the SWI, as for the HLE path.
template <typename SetReg>
inline void FastGetSystemTick(Core::Timing::Timer& timer, SetReg&& set_reg) {
    static const u32 cycles = SvcCycles(0x28);
    timer.AddTicks(cycles);
    const u64 ticks = timer.GetTicks();
    set_reg(0, static_cast<u32>(ticks));
    set_reg(1, static_cast<u32>(ticks >> 32));
}

} // namespace Kernel
