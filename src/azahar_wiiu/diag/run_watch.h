// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// The kept diagnostic tools of the run loop (debug keys; logging only):
//   memrace=<frame>    the page-mark race probe (memrace.h)
//   threaddump=<frame> one GUESTTHREAD dump at that frame
//   stallwatch         (default on in diag builds) guest threads that stop making progress
//   no new frame for 10 s, then 40 s, then 160 s: GUESTTHREAD dumps (always)

#include "common/common_types.h"

namespace Core {
class System;
}

class RunWatch {
public:
    RunWatch(); // reads the keys
    // Every pass of the run loop, before System::RunLoop; `now_ms` from GX2Output::Ticks()
    void Frame(Core::System& system, u32 frame, u32 now_ms);

private:
    u32 memrace_frame;
    u32 threaddump_frame;
    bool stallwatch;
    u32 stall_frame = ~0u, stall_ms = 0, stall_dumps = 0;
};
