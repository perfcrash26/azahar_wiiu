// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// The Wii U profiler's shared state, for its own files only (common/wiiu/perf_*.cpp):
//   perf_buckets.cpp    Scope buckets, frame times, slow frames, threads, FS / spin helpers
//   perf_sampler.cpp    per-core idle spinners, the emulation-core PC sampler, Init / options
//   perf_watchdog.cpp   watchdog, core-0 heartbeats, phase markers (kept diag tool)
//   perf_report.cpp     PERF / PROF reports and profile.txt
// The public interface is common/wiiu/perf.h.

#ifdef __WIIU__

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>
#include <coreinit/alarm.h>
#include <coreinit/context.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include "common/wiiu/perf.h"

// common/wiiu/udplog.c: one line straight to the UDP socket
extern "C" void udplog_raw(const char* line, int len);

namespace WiiUPerf::detail {

constexpr int NumCores = 3;
constexpr int NumSubs = static_cast<int>(Sub::Count);
extern const char* const SubNames[NumSubs];

inline double Ms(std::uint64_t ticks) {
    return OSTicksToMicroseconds(ticks) / 1000.0;
}

// ---- perf_buckets.cpp ----
// 32-bit (native lwarx/stwcx.), emptied every report window (10 s = 0.6e9 ticks fits)
extern std::array<std::atomic<std::uint32_t>, NumSubs> sub_ticks, sub_calls; // threads other than emu/GPU
extern std::array<std::atomic<std::uint32_t>, NumSubs> emu_sub_ticks, emu_sub_calls;
extern std::array<std::atomic<std::uint32_t>, NumSubs> gpu_sub_ticks, gpu_sub_calls;
extern std::array<std::atomic<std::uint32_t>, NumSubs> self_ticks;     // emulation thread
extern std::array<std::atomic<std::uint32_t>, NumSubs> gpu_self_ticks; // the Init thread after SetEmuThread
extern OSThread* emu_thread;
extern OSThread* gpu_thread;
extern Scope* gpu_top;
extern volatile int emu_bucket; // active bucket on the emulation thread (for the sampler)
// Frame times: 0.5 ms bins up to 2 s
constexpr int Bins = 4000;
extern std::array<std::uint32_t, Bins + 1> hist;
extern std::uint32_t hist_n;
extern std::uint64_t frame_max, last_frame;
extern std::uint64_t window_start;
extern std::uint32_t window_frame;
extern volatile std::uint32_t frames_done;
extern volatile std::uint32_t report_epoch;
extern std::uint32_t opt_slow_ms;
struct ThreadNote {
    const char* name = nullptr;
    std::atomic<std::uint32_t> cores{0};
    std::atomic<std::uint32_t> count{0};
};
extern std::array<ThreadNote, 16> threads;
// FS reads in flight (FsBegin / FsEnd), for the watchdog
extern volatile std::uint32_t g_fs_reads, g_fs_kb, g_fs_since_ms, g_fs_bytes, g_fs_core, g_fs_max_ms;

// ---- perf_sampler.cpp ----
// PC tables: open addressing, 64 probes, then dropped
constexpr std::uint32_t Slots = 65536;
struct Table {
    std::uint32_t key[Slots];
    std::uint32_t count[Slots];
    std::uint32_t dropped;
    void Add(std::uint32_t k) {
        std::uint32_t i = (k >> 2) * 2654435761u % Slots;
        for (std::uint32_t n = 0; n < 64; n++, i = (i + 1) % Slots) {
            if (key[i] == k) {
                count[i]++;
                return;
            }
            if (!count[i]) {
                key[i] = k;
                count[i] = 1;
                return;
            }
        }
        dropped++;
    }
};
// (count, key) by count, largest first (perf_report.cpp)
std::vector<std::pair<std::uint32_t, std::uint32_t>> Sorted(const Table& t);

extern volatile std::uint64_t idle_ticks[NumCores];
extern std::uint64_t idle_mark[NumCores];
extern Table host_table, guest_table, os_caller_table, copy_caller_table, wait_table;
extern std::uint32_t idle_samples, samples;
extern std::uint32_t sub_samples[NumSubs + 1];
extern volatile bool sampler_pending; // the emulation thread's next bucket starts the sampler
extern const std::uint32_t* guest_pc;
extern volatile std::uint32_t last_host_pc; // for the watchdog
extern std::string profile_path;
// memcpy / memset ranges (set when the sampler starts)
extern std::uint32_t copy_lo[2], copy_hi[2];
extern bool opt_spinners;
extern std::uint32_t opt_start_frame;
extern bool background_started, background_stopped;
extern std::uint64_t spinners_since, spinners_until;
bool IsCode(std::uint32_t a);
void StartSampler();
void StartBackground();

// ---- perf_watchdog.cpp ----
void StartWatchdog();

} // namespace WiiUPerf::detail

#endif
