// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Wii U: the HLE DSP's audio frames on a core-0 worker (dspasync), with double-buffered results
// (dspdbuf). DspHle::Impl posts each frame at its tick and joins it before anything that could see
// its results; the guest sees them exactly as from a frame computed at the tick (dspdbuf: one
// audio frame later, the approved timing change).

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include "audio_core/audio_types.h"
#include "audio_core/hle/shared_memory.h"
#include "common/common_types.h"
#ifdef __WIIU__
#include <coreinit/thread.h>
#endif

namespace Memory {
class MemorySystem;
}

namespace AudioCore {

/// dspasync: each audio frame is computed on core 0 while the emulation thread runs on; any
/// guest access to the DSP shared memory, DSP service call or the next tick waits for it first.
/// Set before the DspHle is created.
extern bool g_dsp_async;
/// dspinline: a frame the core-0 worker hasn't picked up yet runs on the emulation thread at the join
extern bool g_dsp_inline;
/// dspspin: the join spins on a flag instead of sleeping on the condition variable
extern bool g_dsp_spin;
/// dspprio=<n>: the core-0 worker's OS priority (default 15; AX's interrupt thread is 14)
extern int g_dsp_prio;
/// dspearly=N (design B, timing change): post each async DSP frame N% of a frame period before its tick
extern int g_dsp_early;
/// dspdbuf (design D, timing change approved 2026-12-06; with dspasync): the async frame reads a snapshot of
/// its inputs and its results are published at the next tick (one audio frame later), so guest accesses to the
/// DSP shared memory never wait for the worker
extern bool g_dsp_dbuf;
/// Emulation thread: waits for an audio frame in flight (before reading the audio hash)
void DspSync();

namespace HLE {

/// What a posted frame runs with (DspHle::Impl)
class DspFrameHost {
public:
    /// The frame from the guest's regions as they are now
    virtual StereoFrame16 GenerateCurrentFrame() = 0;
    virtual StereoFrame16 GenerateFrame(SharedMemory& read, SharedMemory& write) = 0;
    /// To the sink (and the audio hash)
    virtual void OutputFrame(StereoFrame16&& frame) = 0;

protected:
    ~DspFrameHost() = default;
};

/// DSPPROF (BB4 measurement): steady_clock time per part of a frame (sources, mixes, final mixers,
/// output), written by the thread that runs the frame, logged by the emulation thread
class DspFrameProf {
public:
    using Clock = std::chrono::steady_clock;
    void Begin();
    void SourceBegin() {
        a = Clock::now();
    }
    void SourceTicked(bool enabled) {
        b = Clock::now();
        active += enabled ? 1 : 0;
    }
    void SourceMixed();
    void FinalBegin() {
        t1 = Clock::now();
    }
    void FinalDone() {
        t2 = Clock::now();
    }
    void End();
    /// Every 400 frames (~2 s, with the dspasync line)
    void LogIfDue();

private:
    Clock::time_point t0, t1, t2, a, b;
    u64 tick_ns = 0, mix_ns = 0;
    u32 active = 0;
    u64 frames = 0, total_active = 0, total_tick_ns = 0, total_mix_ns = 0, final_ns = 0, out_ns = 0,
        total_ns = 0;
};

/// The core-0 worker, the join, and the dspdbuf shadow regions
class DspAsync {
public:
    enum class JoinCause { Tick, Memory, Service, Sync, Count };

    DspAsync(Memory::MemorySystem& memory, DspMemory& dsp_memory, DspFrameHost& host);
    ~DspAsync();

    /// Starts the worker when dspasync is on (falls back to the emulation thread if it can't)
    void Start();
    void Stop();
    bool Active() const {
        return async;
    }
    /// At the tick, instead of the synchronous frame: posts it to the worker. current_region: the
    /// region index the frame reads (DspHle::Impl::CurrentRegionIndex)
    void Post(std::size_t current_region);
    /// Emulation thread: waits for the frame in flight
    void Join(JoinCause cause);
    /// dspdbuf: the frame in flight is not visible before the next tick (vblank hash reads need no join)
    bool DbufInFlight() const {
        return pending && dbuf_job;
    }
    /// Before a savestate: joins, and publishes dspdbuf results still held back
    void BeforeSerialize();
    /// dspearly (design B): the frame is computed from the shared memory as it is now, a fraction of a
    /// frame before its tick, so the worker is usually done when the game reads the results after the
    /// interrupt. A game write in that last fraction lands in the next frame (the timing change).
    /// Whether a frame may be posted ahead of its tick:
    bool EarlyPostAllowed() const;
    /// dspearly: how long before the next tick to post (none: off)
    std::optional<s64> EarlyLead(double frame_ticks) const;

    DspFrameProf prof;

private:
    StereoFrame16 RunPostedFrame();
    void FinishFrame(StereoFrame16&& frame);
    void SnapshotInputs(SharedMemory& read);
    void PublishResults();
    SharedMemory& Region(std::size_t index);
    void SignalDone();
    void WaitDone(std::unique_lock<std::mutex>& lock);
    void PostJob();
    void LogStats();
    /// dspjoinlog=1: what triggered each memory join, logged per 5 s
    void LogJoin(bool was_done, u64 since_post_us, u64 wait_us);
    void WorkerLoop();

    Memory::MemorySystem& memory_system;
    DspMemory& dsp_memory;
    DspFrameHost& host;
    bool async = false;
    bool pending = false; // emulation thread: a frame is in flight, the trap is on
    std::size_t post_write_region = 0;
    // dspdbuf (design D): the frame in flight reads a snapshot of its inputs (shadow_in) and writes
    // its results to shadow_out; they are published into the guest region at the next tick (one
    // audio frame of result latency), so guest accesses to the DSP memory never wait (no trap)
    bool dbuf_job = false;    // the posted frame is a dspdbuf frame
    bool pub_pending = false; // shadow_out holds results not yet published
    std::size_t pub_region = 0;
    std::unique_ptr<SharedMemory> shadow_in, shadow_out;
    StereoFrame16 shadow_frame{}; // the frame's output, sent to the sink (and the audio hash) at publish
    u64 dbuf_publishes = 0;
    std::mutex job_mutex;
    std::condition_variable job_cv, done_cv;
    bool job_go = false, job_done = true, job_quit = false;
    std::atomic<bool> job_done_flag{true}; // dspspin: the join spins on this instead of the condvar
    u64 async_ticks = 0, async_waits = 0;
    // BB4 hand-off: post -> worker pickup latency, join wait time, frames run inline at the join
    std::chrono::steady_clock::time_point job_posted{};
    u64 pickup_ns = 0, pickups = 0, wait_ns = 0, inline_joins = 0;
    std::array<u64, static_cast<std::size_t>(JoinCause::Count)> joins{};
#ifdef __WIIU__
    OSThread worker_thread;
    alignas(16) std::array<u8, 256 * 1024> worker_stack;
    static int WorkerMain(int, const char** argv);
#else
    std::thread worker;
#endif
};

} // namespace HLE
} // namespace AudioCore
