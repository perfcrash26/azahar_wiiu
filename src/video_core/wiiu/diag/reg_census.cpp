// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// regcensus glue (reg_census.h): the clock, the 2 s REGCENSUS lines and the run's REGCENSUS-END lines.

#include <chrono>
#include "common/logging/log.h"
#include "video_core/wiiu/diag/reg_census_glue.h"
#ifdef __WIIU__
#include <coreinit/time.h>
#endif

namespace Pica::RegCensus {

const WiiUPerf::Scope* g_scope = nullptr;

namespace {
Census census;
Window total;
u64 window_t0 = 0;
double pair_ticks = -1.0; // one Begin + End (calibrated at the first list)

// UDP lines are cut at about 270 characters, ~75 of them the log prefix
constexpr std::size_t kLineMax = 180;
constexpr std::size_t kTop = 12;

double TicksPerMs() {
#ifdef __WIIU__
    return static_cast<double>(OSMillisecondsToTicks(1000)) / 1000.0;
#else
    return 1e6; // steady_clock ns
#endif
}

void Calibrate() {
    Census c;
    constexpr int N = 256;
    const u64 t0 = Now();
    for (int i = 0; i < N; i++) {
        c.BeginRoot(0, Kind::Single, 1, Now(), PerfChildren());
        c.End(Now(), PerfChildren());
    }
    pair_ticks = static_cast<double>(Now() - t0) / N;
}

void Log(const Window& w, const char* tag) {
    for (const auto& l : Lines(w, tag, TicksPerMs(), pair_ticks, kTop,
                               [](u32 r) { return std::string(RegsInternal::GetRegisterName(static_cast<u16>(r))); },
                               kLineMax))
        LOG_INFO(HW_GPU, "{}", l);
}
} // namespace

Census& Get() {
    return census;
}

u64 Now() {
#ifdef __WIIU__
    return WiiUPerf::Now();
#else
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
#endif
}

void ListDone(u64 t0) {
    const u64 now = Now();
    // (t0 == 0: the key came on during the list; a clock that went back - Cemu's early boot did - counts 0)
    census.List(t0 && now > t0 ? now - t0 : 0);
    if (pair_ticks < 0) [[unlikely]] {
        Calibrate();
        window_t0 = Now();
        census.w = {}; // the first window starts here
        return;
    }
    if (now < window_t0 + static_cast<u64>(2000.0 * TicksPerMs()) || census.Depth() != 0)
        return;
    census.w.wall = now - window_t0;
    Calibrate(); // per window (the overhead estimate follows the clock's current cost)
    Log(census.w, "REGCENSUS");
    total.Add(census.w);
    census.w = {};
    window_t0 = Now(); // (the log's own time is outside both windows)
}

void LogEnd() {
    if (!g_on || pair_ticks < 0)
        return;
    Window w = total;
    Window last = census.w; // the GPU thread may still add to it: a copy, diag only
    last.wall = Now() - window_t0;
    w.Add(last);
    Log(w, "REGCENSUS-END");
}

} // namespace Pica::RegCensus
