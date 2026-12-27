// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Profiler buckets (Scope), frame times and slow frames, thread notes, FS-read and spin helpers.

#ifdef __WIIU__

#include <algorithm>
#include <cstring>
#include <fmt/format.h>
#include <coreinit/core.h>
#include "common/logging/log.h"
#include "common/wiiu/perf_internal.h"

namespace WiiUPerf {

namespace detail {

constexpr const char* const SubNames[NumSubs] = {"cpu",  "svc",      "service", "gpu",     "raster",
                                           "vsh",  "transfer", "dsp",     "present", "present_wait",
                                           "gx2_compile", "gx2_submit", "gx2_wait", "readback", "gx2_upload", "gpu_wait",
                                           "gx2_fb", "gx2_tex", "gx2_pipe", "gx2_vtx", "gx2_draw", "gx2_vcopy", "gx2_vidx", "gx2_vuni", "gx2_vlut", "gx2_vflush", "gx2_vfetch", "gpu_regs", "gpu_uni", "gx2_commit", "gpu_idle", "gx2_sync", "gpu_item", "y2r", "y2r_flush"};
static_assert(SubNames[NumSubs - 1] != nullptr, "a bucket without a name");
static_assert(NumSubs < 64, "the GPU sampler keeps the bucket in 6 bits");

std::array<std::atomic<std::uint32_t>, NumSubs> sub_ticks{}, sub_calls{};
// The emulation and GPU threads' inclusive times: one writer each, so a plain load + store (no
// lwarx/stwcx. loop: the GPU thread runs ~10 scopes per draw, p53 GPUPROF had the atomics at ~6%)
std::array<std::atomic<std::uint32_t>, NumSubs> emu_sub_ticks{}, emu_sub_calls{};
std::array<std::atomic<std::uint32_t>, NumSubs> gpu_sub_ticks{}, gpu_sub_calls{};
// Exclusive times per thread: written by that thread, read and emptied by Report (any thread)
std::array<std::atomic<std::uint32_t>, NumSubs> self_ticks{};
std::array<std::atomic<std::uint32_t>, NumSubs> gpu_self_ticks{};
OSThread* emu_thread = nullptr;
OSThread* gpu_thread = nullptr;
Scope* gpu_top = nullptr;
volatile int emu_bucket = NumSubs;
std::array<std::uint32_t, Bins + 1> hist{};
std::uint32_t hist_n = 0;
std::uint64_t frame_max = 0;
std::uint64_t last_frame = 0;
std::uint64_t window_start = 0;
std::uint32_t window_frame = 0;
volatile std::uint32_t frames_done = 0;
volatile std::uint32_t report_epoch = 0;
std::uint32_t opt_slow_ms = 0; // slowms
std::array<ThreadNote, 16> threads;
volatile std::uint32_t g_fs_reads = 0, g_fs_kb = 0, g_fs_since_ms = 0, g_fs_bytes = 0, g_fs_core = 0, g_fs_max_ms = 0;

namespace {
Scope* emu_top = nullptr;

inline void Bump(std::atomic<std::uint32_t>& a, std::uint32_t v) {
    a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}

// Slow frames (>= 60 ms and >= 1.5x the recent average, up to 40 per run): which buckets took the time in that
// frame, from the inclusive bucket totals since the previous frame end (both threads)
void SlowFrame(std::uint64_t dt) {
    static std::array<std::uint32_t, NumSubs> mark{};
    static std::uint32_t epoch_seen = 0;
    static int logged = 0;
    static double average = 0.0; // recent frame time, ms
    const double ms = Ms(dt);
    const bool slow = opt_slow_ms ? ms >= opt_slow_ms
                                  : average > 0.0 && ms >= 60.0 && ms >= 1.5 * average;
    average = average > 0.0 ? average * 0.9 + std::min(ms, 4.0 * average) * 0.1 : ms;
    std::array<std::uint32_t, NumSubs> cur;
    for (int i = 0; i < NumSubs; i++)
        cur[i] = sub_ticks[i].load(std::memory_order_relaxed) +
                 emu_sub_ticks[i].load(std::memory_order_relaxed) +
                 gpu_sub_ticks[i].load(std::memory_order_relaxed);
    const std::uint32_t epoch = report_epoch;
    if (logged < (opt_slow_ms ? 300 : 40) && epoch == epoch_seen && slow) {
        std::array<std::pair<std::uint32_t, int>, NumSubs> d;
        for (int i = 0; i < NumSubs; i++)
            d[i] = {cur[i] - mark[i], i};
        std::sort(d.begin(), d.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string text;
        for (int k = 0; k < 8 && Ms(d[k].first) >= 1.0; k++)
            text += fmt::format(" {}={:.1f}", SubNames[d[k].second], Ms(d[k].first));
        LOG_INFO(Frontend, "SLOWFRAME frame={} ms={:.1f}:{}", frames_done, Ms(dt), text);
        logged++;
    }
    mark = cur;
    epoch_seen = epoch;
}
} // namespace

} // namespace detail

using namespace detail;

// The time base read directly (OSGetSystemTime is an OS call; the GPU thread opens ~11k scopes a
// frame in MK7). Same tick rate; only differences of Now() are used.
std::uint64_t Now() {
    std::uint32_t hi, lo, hi2;
    do {
        asm volatile("mftbu %0" : "=r"(hi));
        asm volatile("mftb %0" : "=r"(lo));
        asm volatile("mftbu %0" : "=r"(hi2));
    } while (hi != hi2);
    return (static_cast<std::uint64_t>(hi) << 32) | lo;
}
std::uint32_t ReportEpoch() {
    return report_epoch;
}
std::uint32_t FramesDone() {
    return frames_done;
}
bool g_gpu_split = false;
bool g_scopes = !kRelease; // release builds: off. Battery key scopes=0: bucket timing off (its cost, A/B)
bool g_watchdog = !kRelease;
bool g_core0_off = false;
volatile std::uint32_t g_fm_maps = 0, g_fm_unmaps = 0, g_fm_rebuilds = 0, g_fm_faults = 0;
void FsBegin(std::uint32_t bytes) {
    g_fs_bytes = bytes;
    g_fs_core = OSGetCoreId();
    const std::uint32_t now = static_cast<std::uint32_t>(OSTicksToMilliseconds(OSGetSystemTime()));
    g_fs_since_ms = now ? now : 1;
}
void FsEnd() {
    const std::uint32_t now = static_cast<std::uint32_t>(OSTicksToMilliseconds(OSGetSystemTime()));
    const std::uint32_t took = now - g_fs_since_ms;
    if (took > g_fs_max_ms)
        g_fs_max_ms = took;
    g_fs_reads = g_fs_reads + 1;
    g_fs_kb = g_fs_kb + (g_fs_bytes >> 10);
    g_fs_since_ms = 0;
}
std::uint32_t g_spin_c1_us = 0, g_spin_c2_us = 0;
void Spin(std::uint32_t us) {
    if (!us)
        return;
    const std::uint64_t end = Now() + static_cast<std::uint64_t>(OSMicrosecondsToTicks(us));
    while (Now() < end) {
    }
}

Scope::Scope(Sub sub_) : sub(sub_), start(g_scopes ? Now() : 0) {
    if (!g_scopes) [[unlikely]]
        return;
    OSThread* const self = OSGetCurrentThread();
    owner = self;
    if (emu_thread && self == emu_thread) {
        on_emu = true;
        // (D14 fix): only a scope of this thread can be the parent. A scope the Init thread
        // opened before SetEmuThread (the GPU thread's idle wait) was emu_top for the first
        // emulation-thread scope: every later root scope then added its time to whatever lived at
        // that GPU-thread stack slot (gpu_idle / gpu_item self went negative, ns-t / sm-t > 100 %)
        parent = emu_top && emu_top->owner == self ? emu_top : nullptr;
        emu_top = this;
        emu_bucket = static_cast<int>(sub);
        if (sampler_pending) [[unlikely]] {
            sampler_pending = false;
            StartSampler();
        }
    } else if (gpu_thread && self == gpu_thread) {
        on_gpu = true;
        parent = gpu_top && gpu_top->owner == self ? gpu_top : nullptr;
        gpu_top = this;
    }
}

Scope::~Scope() {
    if (!g_scopes) [[unlikely]]
        return;
    const std::uint64_t elapsed = Now() - start;
    const int i = static_cast<int>(sub);
    // (self never below 0: a negative one wrapped to ~2^32 ticks in the 32-bit window sums)
    const std::uint64_t own = elapsed > children ? elapsed - children : 0;
    if (on_emu) {
        Bump(emu_sub_ticks[i], static_cast<std::uint32_t>(elapsed));
        Bump(emu_sub_calls[i], 1);
        Bump(self_ticks[i], static_cast<std::uint32_t>(own));
        if (parent)
            parent->children += elapsed;
        // (a scope opened on the Init thread before SetEmuThread leaves the stack top alone)
        if (emu_top == this) {
            emu_top = parent;
            emu_bucket = parent ? static_cast<int>(parent->Bucket()) : NumSubs;
        }
    } else if (on_gpu) {
        Bump(gpu_sub_ticks[i], static_cast<std::uint32_t>(elapsed));
        Bump(gpu_sub_calls[i], 1);
        Bump(gpu_self_ticks[i], static_cast<std::uint32_t>(own));
        if (parent)
            parent->children += elapsed;
        if (gpu_top == this)
            gpu_top = parent;
    } else {
        sub_ticks[i].fetch_add(static_cast<std::uint32_t>(elapsed), std::memory_order_relaxed);
        sub_calls[i].fetch_add(1, std::memory_order_relaxed);
    }
}

void SetSlowFrameMs(std::uint32_t ms) {
    opt_slow_ms = ms;
}

void NoteThread(const char* name) {
    const std::uint32_t core_bit = 1u << OSGetCoreId();
    for (auto& t : threads) {
        if (t.name == name || (t.name && std::strcmp(t.name, name) == 0)) {
            t.cores.fetch_or(core_bit, std::memory_order_relaxed);
            t.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    for (auto& t : threads) {
        if (!t.name) {
            t.name = name;
            t.cores.fetch_or(core_bit, std::memory_order_relaxed);
            t.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

void SetEmuThread() {
    OSThread* const self = OSGetCurrentThread();
    if (self == emu_thread)
        return;
    gpu_thread = emu_thread;
    emu_thread = self;
    NoteThread("emu-thread");
    LOG_INFO(Frontend, "perf: emulation thread on core {}; the Init thread's buckets are the GPU thread's",
             OSGetCoreId());
}

void FrameEnd() {
    if constexpr (kRelease)
        return; // release builds: no instrumentation
    frames_done++;
    if (!background_started && frames_done >= opt_start_frame && opt_start_frame)
        StartBackground();
    const std::uint64_t now = Now();
    const std::uint64_t dt = now - last_frame;
    last_frame = now;
    const int bin = std::min<std::uint64_t>(OSTicksToMicroseconds(dt) / 500, Bins);
    hist[bin]++;
    hist_n++;
    frame_max = std::max(frame_max, dt);
    SlowFrame(dt);
}

} // namespace WiiUPerf

#endif
