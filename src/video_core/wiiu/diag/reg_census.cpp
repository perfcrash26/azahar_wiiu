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
// (all static: a Census or a Window is ~25 KB, too much for a thread stack)
Census census;
Window total;
Census calib;
Window end_sum;
u64 window_t0 = 0;
double pair_ticks = -1.0; // one Begin + End (calibrated at the first list, then per window)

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

std::string Name(u32 r) {
    return RegsInternal::GetRegisterName(static_cast<u16>(r));
}

void Calibrate() {
    calib.w.Clear(); // (the calibration census only ever closes what it opens: depth is 0)
    constexpr int N = 256;
    const u64 t0 = Now();
    for (int i = 0; i < N; i++) {
        calib.BeginRoot(0, Kind::Single, 1, Now(), PerfChildren());
        calib.End(Now(), PerfChildren());
    }
    pair_ticks = static_cast<double>(Now() - t0) / N;
}

void Log(const Window& w, const char* tag) {
    for (const auto& l : Lines(w, tag, TicksPerMs(), pair_ticks, kTop, Name, kLineMax))
        LOG_INFO(HW_GPU, "{}", l);
}

// Frames of 500 ms or more (the GPU thread's frames are draws and uploads: a check on the clock), 40 lines a run
void LogLongs() {
    static u32 logged = 0;
    const double tpm = TicksPerMs();
    for (u32 i = 0; i < census.n_long && logged < 40; i++, logged++) {
        const auto& f = census.longs[i];
        LOG_INFO(HW_GPU, "REGCENSUS long {} depth={} elapsed={:.1f}ms sub={:.1f}ms self={:.1f}ms t0={:x} end={:x}",
                 SlotName(f.slot, Name), f.depth, f.elapsed / tpm, f.sub / tpm, f.self / tpm, f.t0, f.now);
    }
    census.n_long = 0;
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
        census.long_ticks = static_cast<u64>(500.0 * TicksPerMs());
        window_t0 = Now();
        census.w.Clear(); // the first window starts here
        return;
    }
    if (census.Depth() != 0)
        return;
    if (census.n_long) [[unlikely]]
        LogLongs();
    if (now < window_t0 + static_cast<u64>(2000.0 * TicksPerMs()))
        return;
    census.w.wall = now - window_t0;
    Calibrate(); // per window (the overhead estimate follows the clock's current cost)
    Log(census.w, "REGCENSUS");
    total.Add(census.w);
    census.w.Clear();
    window_t0 = Now(); // (the log's own time is outside both windows)
}

#ifndef CITRA_WIIU_RELEASE // (release builds: a no-op in reg_census.h)
void LogEnd() {
    if (!g_on || pair_ticks < 0)
        return;
    end_sum.Clear();
    end_sum.Add(total);
    Window& last = calib.w; // (calib is free now) the window in progress; the GPU thread may still add to it
    last.Clear();
    last.Add(census.w);
    last.wall = Now() - window_t0;
    end_sum.Add(last);
    Log(end_sum, "REGCENSUS-END");
}
#endif

} // namespace Pica::RegCensus
