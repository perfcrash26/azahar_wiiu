// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdlib>
#include "azahar_wiiu/diag/guest_threads.h"
#include "azahar_wiiu/diag/memrace.h"
#include "azahar_wiiu/diag/run_watch.h"
#include "azahar_wiiu/storage/settings.h"
#include "common/wiiu/perf.h"

namespace {
u32 FrameKey(const char* key) {
    return static_cast<u32>(std::strtoul(AppStorage::Key(key).c_str(), nullptr, 10));
}
} // namespace

RunWatch::RunWatch()
    : memrace_frame(FrameKey("memrace")), threaddump_frame(FrameKey("threaddump")),
      stallwatch(!WiiUPerf::kRelease && AppStorage::KeyOn("stallwatch", true)) {}

void RunWatch::Frame(Core::System& system, u32 frame, u32 now_ms) {
    if (memrace_frame && frame >= memrace_frame) {
        memrace_frame = 0;
        FastmemTools::MemRace(system);
    }
    // threaddump=<frame>: one GUESTTHREAD dump at that frame (debug)
    if (threaddump_frame && frame >= threaddump_frame) {
        threaddump_frame = 0;
        GuestThreads::Dump(system, "threaddump");
    }
    if (stallwatch)
        GuestThreads::Watch(system, frame);
    // A stall (no new frame for 10 s, then 40 s, then 160 s): which emulated threads wait on
    // what (GUESTTHREAD lines)
    if (frame != stall_frame) {
        stall_frame = frame;
        stall_ms = now_ms;
        stall_dumps = 0;
    } else if (stall_dumps < 3 && now_ms - stall_ms >= 10000u << (stall_dumps * 2)) {
        GuestThreads::Dump(system, "no new frame");
        stall_dumps++;
    }
}
