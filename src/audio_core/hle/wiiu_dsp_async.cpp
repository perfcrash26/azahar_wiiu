// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <string>
#include <vector>
#include <fmt/format.h>
#include "audio_core/hle/wiiu_dsp_async.h"
#include "common/logging/log.h"
#include "common/wiiu_perf.h"
#include "core/memory.h"
#ifdef __WIIU__
namespace WiiUPerf {
extern volatile std::uint32_t g_dsp_stage; // watchdog (wiiu_perf.cpp)
}
#endif

namespace AudioCore {

bool g_dsp_async = false;
bool g_dsp_inline = false;
bool g_dsp_spin = false;
int g_dsp_prio = 15; // dspprio (pa8): the core-0 worker's priority (AX's interrupt thread is 14)
int g_dsp_early = 0; // dspearly=N (pa28, design B): post each async DSP frame N% of a frame period before its tick
bool g_dsp_dbuf = false; // dspdbuf (design D): double-buffered results, one audio frame of result latency

namespace HLE {

namespace {
DspAsync* g_active = nullptr; // the running worker's (DspSync)

u64 NsSince(std::chrono::steady_clock::time_point t) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - t)
                                .count());
}
} // namespace

// ---- DSPPROF ----

void DspFrameProf::Begin() {
    t0 = Clock::now();
    tick_ns = mix_ns = 0;
    active = 0;
}

void DspFrameProf::SourceMixed() {
    tick_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count();
    mix_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - b).count();
}

void DspFrameProf::End() {
    const auto t3 = Clock::now();
    const auto ns = [](auto d) {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
    };
    frames++;
    total_active += active;
    total_tick_ns += tick_ns;
    total_mix_ns += mix_ns;
    final_ns += ns(t2 - t1);
    out_ns += ns(t3 - t2);
    total_ns += ns(t3 - t0);
}

void DspFrameProf::LogIfDue() {
    if (frames < 400) // with the dspasync line, ~every 2 s (not per frame: UDP flood)
        return;
    LOG_INFO(Audio_DSP,
             "DSPPROF per frame: total {:.0f} us = sources {:.0f} + mixes {:.0f} + final mixers {:.0f} + "
             "output {:.0f}; active sources {:.1f}",
             total_ns / 1e3 / frames, total_tick_ns / 1e3 / frames, total_mix_ns / 1e3 / frames,
             final_ns / 1e3 / frames, out_ns / 1e3 / frames, double(total_active) / frames);
    frames = total_active = 0;
    total_tick_ns = total_mix_ns = final_ns = out_ns = total_ns = 0;
}

// ---- the worker ----

DspAsync::DspAsync(Memory::MemorySystem& memory, DspMemory& dsp_memory_, DspFrameHost& host_)
    : memory_system(memory), dsp_memory(dsp_memory_), host(host_) {}

DspAsync::~DspAsync() {
    Stop();
}

#ifdef __WIIU__
int DspAsync::WorkerMain(int, const char** argv) {
    reinterpret_cast<DspAsync*>(const_cast<char**>(argv))->WorkerLoop();
    return 0;
}
#endif

void DspAsync::Start() {
    if (!g_dsp_async)
        return;
    memory_system.SetDspJoin(
        [](void* ctx) { static_cast<DspAsync*>(ctx)->Join(JoinCause::Memory); }, this);
#ifdef __WIIU__
    // Core 0 (the emulation thread is on core 1, the GPU thread on core 2); priority 15, above
    // the emulation thread's 16, so a frame isn't left waiting behind other core-0 work
    if (!OSCreateThread(&worker_thread, WorkerMain, 0, reinterpret_cast<char*>(this),
                        worker_stack.data() + worker_stack.size(), worker_stack.size(), g_dsp_prio,
                        static_cast<OSThreadAttributes>(WiiUPerf::Core0Affinity()))) {
        LOG_ERROR(Audio_DSP, "dspasync: worker not created, DSP stays on the emulation thread");
        memory_system.SetDspJoin(nullptr, nullptr);
        return;
    }
    OSSetThreadName(&worker_thread, "Citra DSP");
    OSResumeThread(&worker_thread);
#else
    worker = std::thread([this] { WorkerLoop(); });
#endif
    async = true;
    g_active = this;
    LOG_INFO(Audio_DSP, "dspasync: audio frames computed on core 0");
}

void DspAsync::Stop() {
    if (!async)
        return;
    Join(JoinCause::Sync);
    {
        std::scoped_lock lock{job_mutex};
        job_quit = true;
    }
    job_cv.notify_one();
#ifdef __WIIU__
    int result = 0;
    OSJoinThread(&worker_thread, &result);
#else
    worker.join();
#endif
    memory_system.SetDspJoin(nullptr, nullptr);
    async = false;
    if (g_active == this)
        g_active = nullptr;
}

void DspAsync::WorkerLoop() {
    std::unique_lock lock{job_mutex};
    for (;;) {
        job_cv.wait(lock, [this] { return job_go || job_quit; });
        if (job_quit)
            return;
        if (!job_go) // taken by the join (dspinline) meanwhile
            continue;
        job_go = false;
        pickup_ns += NsSince(job_posted);
        pickups++;
        lock.unlock();
#ifdef __WIIU__
        WiiUPerf::g_dsp_stage = 1;
#endif
        StereoFrame16 frame = RunPostedFrame();
#ifdef __WIIU__
        WiiUPerf::g_dsp_stage = 2;
#endif
        FinishFrame(std::move(frame));
#ifdef __WIIU__
        WiiUPerf::g_dsp_stage = 0;
#endif
        lock.lock();
        job_done = true;
        job_done_flag.store(true, std::memory_order_release);
        done_cv.notify_one();
    }
}

StereoFrame16 DspAsync::RunPostedFrame() {
    return dbuf_job ? host.GenerateFrame(*shadow_in, *shadow_out) : host.GenerateCurrentFrame();
}

void DspAsync::FinishFrame(StereoFrame16&& frame) {
    if (dbuf_job)
        shadow_frame = std::move(frame);
    else
        host.OutputFrame(std::move(frame));
}

// ---- the join ----

void DspAsync::WaitDone(std::unique_lock<std::mutex>& lock) {
    if (g_dsp_inline && job_go) {
        // dspinline: the worker hasn't picked the frame up yet: run it here (no wake-up wait)
        job_go = false;
        lock.unlock();
        StereoFrame16 frame = RunPostedFrame();
        FinishFrame(std::move(frame));
        lock.lock();
        job_done = true;
        job_done_flag.store(true, std::memory_order_release);
        inline_joins++;
    } else if (!job_done) {
        async_waits++;
        if (g_dsp_spin) {
            lock.unlock();
            while (!job_done_flag.load(std::memory_order_acquire)) {
            }
            lock.lock();
        } else {
            done_cv.wait(lock, [this] { return job_done; });
        }
    }
}

void DspAsync::Join(JoinCause cause) {
    if (!pending)
        return;
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Dsp);
    joins[static_cast<std::size_t>(cause)]++;
    const auto w0 = std::chrono::steady_clock::now();
    const bool log_join = Memory::g_dsp_log && cause == JoinCause::Memory;
    const bool was_done = job_done_flag.load(std::memory_order_acquire);
    {
        std::unique_lock lock{job_mutex};
        WaitDone(lock);
    }
    wait_ns += NsSince(w0);
    if (log_join) [[unlikely]] {
        const auto now = std::chrono::steady_clock::now();
        LogJoin(was_done,
                static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(w0 - job_posted).count()),
                static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(now - w0).count()));
    }
    pending = false;
    memory_system.DspTrap(false);
}

void DspAsync::BeforeSerialize() {
    Join(JoinCause::Sync);
    if (pub_pending) // dspdbuf: a state holds the results in guest memory (none pending after a load)
        PublishResults();
}

bool DspAsync::EarlyPostAllowed() const {
    return async && !g_dsp_dbuf; // (dspdbuf: always at the tick)
}

std::optional<s64> DspAsync::EarlyLead(double frame_ticks) const {
    if (!async || g_dsp_early <= 0 || g_dsp_early >= 100)
        return std::nullopt;
    return static_cast<s64>(frame_ticks * g_dsp_early / 100);
}

// ---- posting a frame ----

SharedMemory& DspAsync::Region(std::size_t index) {
    return index == 0 ? dsp_memory.regions.region_0 : dsp_memory.regions.region_1;
}

void DspAsync::SnapshotInputs(SharedMemory& read) {
    // What GenerateFrame reads from the read region
    shadow_in->source_configurations = read.source_configurations;
    shadow_in->adpcm_coefficients = read.adpcm_coefficients;
    shadow_in->dsp_configuration = read.dsp_configuration;
    shadow_in->intermediate_mix_samples = read.intermediate_mix_samples;
    // ... and what it writes back there: Source::ParseConfig / Mixers::ParseConfig consume the dirty
    // flags (dirty_raw = 0 always; buffers_dirty = 0 when the buffer queue was dirty). Done here, at the
    // tick, as the synchronous frame would.
    for (auto& c : read.source_configurations.config) {
        if (c.dirty_raw && c.buffer_queue_dirty)
            c.buffers_dirty = 0;
        c.dirty_raw = 0;
    }
    read.dsp_configuration.dirty_raw = 0;
}

void DspAsync::PublishResults() {
    SharedMemory& write = Region(pub_region);
    write.source_statuses = shadow_out->source_statuses;
    write.dsp_status = shadow_out->dsp_status;
    write.intermediate_mix_samples = shadow_out->intermediate_mix_samples;
    write.final_samples = shadow_out->final_samples;
    pub_pending = false;
    host.OutputFrame(std::move(shadow_frame)); // (emulation thread: the audio hash stays per tick)
    dbuf_publishes++;
}

void DspAsync::PostJob() {
    {
        std::scoped_lock lock{job_mutex};
        job_done = false;
        job_done_flag.store(false, std::memory_order_release);
        job_posted = std::chrono::steady_clock::now();
        job_go = true;
    }
    job_cv.notify_one();
    pending = true;
}

void DspAsync::Post(std::size_t current_region) {
    // The guest sees the frame's results exactly as before: until the join, every access to the
    // shared memory (and every DSP call) waits for it
    const std::size_t read_region = current_region == 0 ? 0 : 1;
    post_write_region = current_region != 0 ? 0 : 1; // the region this frame writes
    dbuf_job = g_dsp_dbuf;
    if (dbuf_job) {
        // dspdbuf: the previous frame (joined at this tick) becomes visible now; this one runs on a
        // snapshot and stays invisible until the next tick: no trap
        if (!shadow_in) {
            shadow_in = std::make_unique<SharedMemory>();
            shadow_out = std::make_unique<SharedMemory>();
        }
        if (pub_pending)
            PublishResults();
        SnapshotInputs(Region(read_region));
        // (the synchronous frame overwrites these in place; start from the region's values)
        shadow_out->intermediate_mix_samples = Region(post_write_region).intermediate_mix_samples;
        pub_region = post_write_region;
        pub_pending = true;
    } else {
        memory_system.DspTrap(true);
    }
    PostJob();
    LogStats();
}

void DspAsync::LogStats() {
    if (++async_ticks % 400 == 0) // ~2 s of emulated audio
        LOG_INFO(Audio_DSP,
                 "dspasync: {} frames, joins tick {} memory {} service {} sync {}, waited {}, dbuf publishes {}",
                 async_ticks, joins[0], joins[1], joins[2], joins[3], async_waits, dbuf_publishes);
    if (async_ticks % 400 == 0) {
        const u64 j = joins[0] + joins[1] + joins[2] + joins[3];
        LOG_INFO(Audio_DSP,
                 "DSPHANDOFF per frame: worker pickup {:.0f} us after the post; join wait {:.0f} us "
                 "avg over {} joins; inline at the join {}",
                 pickups ? pickup_ns / 1e3 / pickups : 0.0, j ? wait_ns / 1e3 / j : 0.0, j,
                 inline_joins);
        pickup_ns = pickups = wait_ns = inline_joins = 0;
    }
    prof.LogIfDue();
}

// ---- dspjoinlog ----

void DspAsync::LogJoin(bool was_done, u64 since_post_us, u64 wait_us) {
    struct Field {
        const char* name;
        std::size_t off;
    };
    static const Field fields[] = {
        {"dsp_status", offsetof(SharedMemory, dsp_status)},
        {"dsp_debug", offsetof(SharedMemory, dsp_debug)},
        {"final_samples", offsetof(SharedMemory, final_samples)},
        {"source_statuses", offsetof(SharedMemory, source_statuses)},
        {"compressor", offsetof(SharedMemory, compressor)},
        {"dsp_configuration", offsetof(SharedMemory, dsp_configuration)},
        {"intermediate_mix", offsetof(SharedMemory, intermediate_mix_samples)},
        {"source_configurations", offsetof(SharedMemory, source_configurations)},
        {"adpcm_coefficients", offsetof(SharedMemory, adpcm_coefficients)},
        {"unknown10+", offsetof(SharedMemory, unknown10)},
        {"frame_counter", offsetof(SharedMemory, frame_counter)}, // the last member
    };
    constexpr std::size_t NF = sizeof(fields) / sizeof(fields[0]);
    // key: region (0 = the one this frame writes, 1 = the other, 2 = outside both) x field x kind
    struct Stat {
        u32 n = 0, done = 0;
        u64 wait_us = 0;
    };
    static Stat stats[3][NF + 1][5];
    static u32 since_hist[6]; // <50, <100, <200, <500, <1000, more us after the post
    static std::vector<std::pair<u32, u32>> pcs; // guest pc -> joins
    static u32 total = 0;
    static auto last = std::chrono::steady_clock::now();

    const u8* const base = dsp_memory.raw_memory.data();
    const std::size_t r0 = reinterpret_cast<const u8*>(&dsp_memory.regions.region_0) - base;
    const std::size_t r1 = reinterpret_cast<const u8*>(&dsp_memory.regions.region_1) - base;
    const std::size_t off = Memory::g_dsp_trap_off;
    std::size_t region = 2, in = 0;
    if (off >= r0 && off < r0 + sizeof(SharedMemory)) {
        region = post_write_region == 0 ? 0 : 1;
        in = off - r0;
    } else if (off >= r1 && off < r1 + sizeof(SharedMemory)) {
        region = post_write_region == 1 ? 0 : 1;
        in = off - r1;
    }
    std::size_t f = NF;
    if (region != 2)
        for (std::size_t i = 0; i < NF; i++)
            if (in >= fields[i].off && (i + 1 == NF || in < fields[i + 1].off))
                f = i; // fields are in offset order
    Stat& s = stats[region][f][std::min<u8>(Memory::g_dsp_trap_kind, 4)];
    s.n++;
    s.done += was_done;
    s.wait_us += wait_us;
    since_hist[since_post_us < 50 ? 0 : since_post_us < 100 ? 1 : since_post_us < 200 ? 2 : since_post_us < 500 ? 3 : since_post_us < 1000 ? 4 : 5]++;
    total++;
    const u32 pc = Memory::g_dsp_trap_pc;
    auto it = std::find_if(pcs.begin(), pcs.end(), [pc](const auto& p) { return p.first == pc; });
    if (it != pcs.end())
        it->second++;
    else if (pcs.size() < 256)
        pcs.emplace_back(pc, 1);

    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(5))
        return;
    last = now;
    static const char* const kinds[5] = {"read", "write", "ptr", "blockread", "blockwrite"};
    static const char* const regions[3] = {"W", "R", "out"};
    std::string text;
    for (std::size_t r = 0; r < 3; r++)
        for (std::size_t i = 0; i <= NF; i++)
            for (std::size_t k = 0; k < 5; k++) {
                Stat& t = stats[r][i][k];
                if (!t.n)
                    continue;
                text += fmt::format(" {}:{}:{}={}x(done {}, wait {} us)", regions[r], i < NF ? fields[i].name : "other",
                                    kinds[k], t.n, t.done, t.wait_us / t.n);
                t = {};
            }
    std::sort(pcs.begin(), pcs.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string pc_text;
    for (std::size_t i = 0; i < pcs.size() && i < 8; i++)
        pc_text += fmt::format(" {:08x}:{}", pcs[i].first, pcs[i].second);
    LOG_INFO(Audio_DSP,
             "DSPJOIN per 5 s: {} memory joins (region W = written by the frame);{}; after the post <50us {} <100 {} "
             "<200 {} <500 {} <1000 {} more {}; guest pcs:{}",
             total, text, since_hist[0], since_hist[1], since_hist[2], since_hist[3], since_hist[4], since_hist[5],
             pc_text);
    total = 0;
    std::fill(std::begin(since_hist), std::end(since_hist), 0);
    pcs.clear();
}

} // namespace HLE

void DspSync() {
    // (dspdbuf: the frame in flight reaches the sink and the hash at the next tick, not this vblank)
    if (HLE::g_active && !HLE::g_active->DbufInFlight())
        HLE::g_active->Join(HLE::DspAsync::JoinCause::Sync);
}

} // namespace AudioCore
