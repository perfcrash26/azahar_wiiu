// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// threadtime=1: time slices and sync SVCs per guest thread, and per guest core the time the other
// core also had work (GUESTTHREADS / GUESTOVERLAP lines, diag/thread_time.cpp)

#pragma once

#include "common/common_types.h"

namespace Kernel {
class KernelSystem;
}

namespace ArmJitPPC {

struct ThreadSlice {
    u32 tid = ~0u;
    bool other_busy = false;
};
/// A slice of guest core `core` starts: its thread, and whether the other core (0 <-> 1) has work
ThreadSlice ThreadTimeBegin(Kernel::KernelSystem& kernel, u32 core);
/// The slice ran us microseconds
void ThreadTimeEnd(const ThreadSlice& slice, u32 core, u64 us);
/// The window's lines (then reset)
void LogGuestThreads();

} // namespace ArmJitPPC
