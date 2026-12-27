// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Wii U glue of diag/census.h: a GPU wait timed into the wcensus window and, with fbprof, into its FBPROF
// operation (w_<site>, with the draws queued since the previous wait) (nothing when both are off
// but one load of the key)

#include <coreinit/time.h>
#include "video_core/renderer_gx2/diag/census.h"
#include "video_core/wiiu/fbprof.h"

namespace GX2::Census {

class WaitScope {
public:
    explicit WaitScope(WaitAt at, u32 caller = 0)
        : at{at}, caller{caller}, t0{g_waits ? OSGetSystemTime() : 0},
          prof{FbProf::WaitOp(static_cast<u32>(at)), FbProf::g_on ? FbProf::TakeQueued() : 0u} {}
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
    FbProf::Scope prof;
};

} // namespace GX2::Census
