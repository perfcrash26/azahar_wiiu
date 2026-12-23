// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Wii U glue of diag/census.h: a GPU wait timed into the wcensus window (nothing when wcensus is off
// but one load of the key)

#include <coreinit/time.h>
#include "video_core/renderer_gx2/diag/census.h"

namespace GX2::Census {

class WaitScope {
public:
    explicit WaitScope(WaitAt at, u32 caller = 0) : at{at}, caller{caller}, t0{g_waits ? OSGetSystemTime() : 0} {}
    ~WaitScope() {
        if (g_waits && t0)
            g_wait_window.Add(at, static_cast<u64>(OSTicksToMicroseconds(OSGetSystemTime() - t0)), caller);
    }
    WaitScope(const WaitScope&) = delete;
    WaitScope& operator=(const WaitScope&) = delete;

private:
    WaitAt at;
    u32 caller;
    OSTime t0;
};

} // namespace GX2::Census
