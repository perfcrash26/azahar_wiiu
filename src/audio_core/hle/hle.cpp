// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <atomic>
#include <chrono>
#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#ifdef __WIIU__
#include <coreinit/thread.h>
namespace WiiUPerf {
extern volatile std::uint32_t g_dsp_stage; // watchdog (wiiu_perf.cpp)
}
#endif

#include <boost/serialization/array.hpp>
#include <boost/serialization/base_object.hpp>
#include <boost/serialization/binary_object.hpp>
#include <boost/serialization/shared_ptr.hpp>
#include <boost/serialization/vector.hpp>
#include <boost/serialization/weak_ptr.hpp>
#include "audio_core/audio_types.h"
#include "common/wiiu_perf.h"
#include "audio_core/hle/aac_decoder.h"
#include "audio_core/hle/common.h"
#include "audio_core/hle/decoder.h"
#include "audio_core/hle/hle.h"
#include "audio_core/hle/mixers.h"
#include "audio_core/hle/shared_memory.h"
#include "audio_core/hle/source.h"
#include "audio_core/sink.h"
#include "common/archives.h"
#include "common/assert.h"
#include "common/common_types.h"
#include "common/hash.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"

using InterruptType = Service::DSP::InterruptType;

namespace AudioCore {

bool g_dsp_async = false;
bool g_dsp_inline = false;
bool g_dsp_spin = false;
int g_dsp_prio = 15; // dspprio (pa8): the core-0 worker's priority (AX's interrupt thread is 14)
int g_dsp_early = 0; // dspearly=N (pa28, design B): post each async DSP frame N% of a frame period before its tick
bool g_dsp_dbuf = false; // dspdbuf (design D): double-buffered results, one audio frame of result latency

DspHle::DspHle(Core::System& system) : DspHle(system, system.Memory(), system.CoreTiming()) {}

template <class Archive>
void DspHle::serialize(Archive& ar, const unsigned int) {
    ar& boost::serialization::base_object<DspInterface>(*this);
    ar&* impl.get();
}
SERIALIZE_IMPL(DspHle)

// The value below is the "perfect" mathematical ratio of ARM11 cycles per audio frame, samples per
// frame * teaklite cycles per sample * 2 ARM11 cycles/teaklite cycle
// (160 * 4096 * 2) = (1310720)
//
// This value has been verified against a rough hardware test with hardware and LLE
static constexpr u64 audio_frame_ticks = samples_per_frame * 4096 * 2ull; ///< Units: ARM11 cycles

struct DspHle::Impl final {
public:
    explicit Impl(DspHle& parent, Memory::MemorySystem& memory, Core::Timing& timing);
    ~Impl();

    DspState GetDspState() const;

    u16 RecvData(u32 register_number);
    bool RecvDataIsReady(u32 register_number) const;
    std::vector<u8> PipeRead(DspPipe pipe_number, std::size_t length);
    std::size_t GetPipeReadableSize(DspPipe pipe_number) const;
    void PipeWrite(DspPipe pipe_number, std::span<const u8> buffer);

    void SetInterruptHandler(
        std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> handler);

private:
    void Initialize();
    void Sleep();
    void Wakeup();

    void ResetPipes();
    void WriteU16(DspPipe pipe_number, u16 value);
    void AudioPipeWriteStructAddresses();

    std::size_t CurrentRegionIndex() const;
    HLE::SharedMemory& ReadRegion();
    HLE::SharedMemory& WriteRegion();

    StereoFrame16 GenerateCurrentFrame();
    StereoFrame16 GenerateFrame(HLE::SharedMemory& read, HLE::SharedMemory& write);
    /// The frame a worker/inline join runs: dspdbuf frames read and write the shadow copies
    StereoFrame16 RunPostedFrame();
    /// dspdbuf: the inputs snapshot and the guest-visible side effects of reading them (dirty flags)
    void SnapshotInputs(HLE::SharedMemory& read);
    /// dspdbuf: the last frame's results into the region it was posted for
    void PublishResults();
    bool Tick();
    void AudioTickCallback(s64 cycles_late);

public:
    // dspasync (see g_dsp_async). Join: emulation thread, waits for the frame in flight
    enum class JoinCause { Tick, Memory, Service, Sync, Count };
    void Join(JoinCause cause);
    /// dspjoinlog=1: what triggered each memory join (see LogJoin), logged per 5 s
    void LogJoin(bool was_done, u64 since_post_us, u64 wait_us);
    std::size_t post_write_region = 0;
    /// dspdbuf: the frame in flight is not visible before the next tick (vblank hash reads need no join)
    bool DbufInFlight() const {
        return pending && dbuf_job;
    }
    void JoinConst(JoinCause cause) const {
        const_cast<Impl*>(this)->Join(cause);
    }

private:
    void StartWorker();
    void StopWorker();
    void WorkerLoop();
    Memory::MemorySystem& memory_system;
    bool async = false;
    bool pending = false; // emulation thread: a frame is in flight, the trap is on
    // dspdbuf (design D): the frame in flight reads a snapshot of its inputs (shadow_in) and writes
    // its results to shadow_out; they are published into the guest region at the next tick (one
    // audio frame of result latency), so guest accesses to the DSP memory never wait (no trap)
    bool dbuf_job = false;    // the posted frame is a dspdbuf frame
    bool pub_pending = false; // shadow_out holds results not yet published
    std::size_t pub_region = 0;
    std::unique_ptr<HLE::SharedMemory> shadow_in, shadow_out;
    StereoFrame16 shadow_frame{}; // dspdbuf: the frame's output, sent to the sink (and the audio hash) at publish
    /// The posted frame's output: to the sink now, or (dspdbuf) at the next tick with its results
    void FinishFrame(StereoFrame16&& frame) {
        if (dbuf_job)
            shadow_frame = std::move(frame);
        else
            parent.OutputFrame(std::move(frame));
    }
    u64 dbuf_publishes = 0;
    std::mutex job_mutex;
    std::condition_variable job_cv, done_cv;
    bool job_go = false, job_done = true, job_quit = false;
    std::atomic<bool> job_done_flag{true}; // dspspin: the join spins on this instead of the condvar
    u64 async_ticks = 0, async_waits = 0;
    // BB4 hand-off: post -> worker pickup latency, join wait time, frames run inline at the join
    std::chrono::steady_clock::time_point job_posted{};
    u64 pickup_ns = 0, pickups = 0, wait_ns = 0, inline_joins = 0;
    // BB4: frame-part times (worker thread writes, the emulation thread logs after a join)
    u64 prof_frames = 0, prof_active = 0, prof_tick_ns = 0, prof_mix_ns = 0, prof_final_ns = 0,
        prof_out_ns = 0, prof_total_ns = 0;
    std::array<u64, static_cast<std::size_t>(JoinCause::Count)> joins{};
#ifdef __WIIU__
    OSThread worker_thread;
    alignas(16) std::array<u8, 256 * 1024> worker_stack;
    static int WorkerMain(int, const char** argv) {
        reinterpret_cast<Impl*>(const_cast<char**>(argv))->WorkerLoop();
        return 0;
    }
#else
    std::thread worker;
#endif

    DspState dsp_state = DspState::Off;
    std::array<std::vector<u8>, num_dsp_pipe> pipe_data{};

public:
    HLE::DspMemory* dsp_memory;

private:
    std::array<HLE::Source, HLE::num_sources> sources{{
        HLE::Source(0),  HLE::Source(1),  HLE::Source(2),  HLE::Source(3),  HLE::Source(4),
        HLE::Source(5),  HLE::Source(6),  HLE::Source(7),  HLE::Source(8),  HLE::Source(9),
        HLE::Source(10), HLE::Source(11), HLE::Source(12), HLE::Source(13), HLE::Source(14),
        HLE::Source(15), HLE::Source(16), HLE::Source(17), HLE::Source(18), HLE::Source(19),
        HLE::Source(20), HLE::Source(21), HLE::Source(22), HLE::Source(23),
    }};
    HLE::Mixers mixers{};

    HLE::DspMemory backup_dsp_memory;

    DspHle& parent;
    Core::Timing& core_timing;
    Core::TimingEventType* tick_event{};
    Core::TimingEventType* early_event{}; // dspearly: posts the frame ahead of the tick
    bool posted_early = false;
    void EarlyCallback();

    std::unique_ptr<HLE::DecoderBase> aac_decoder{};

    std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> interrupt_handler{};

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        Join(JoinCause::Sync);
        if (pub_pending) // dspdbuf: a state holds the results in guest memory (none pending after a load)
            PublishResults();
        ar& boost::serialization::make_binary_object(backup_dsp_memory.raw_memory.data(),
                                                     backup_dsp_memory.raw_memory.size());
        ar & dsp_state;
        ar & pipe_data;
        ar & sources;
        ar & mixers;
        // interrupt_handler is reregistered when loading state from DSP_DSP
    }
    friend class boost::serialization::access;
};

DspHle::Impl::Impl(DspHle& parent_, Memory::MemorySystem& memory, Core::Timing& timing)
    : memory_system(memory), parent(parent_), core_timing(timing) {
    dsp_memory = reinterpret_cast<HLE::DspMemory*>(memory.GetDspMemory(0));
    dsp_memory->raw_memory.fill(0);

    for (auto& source : sources) {
        source.SetMemory(memory);
    }

    aac_decoder = std::make_unique<HLE::AACDecoder>(memory);
    tick_event =
        core_timing.RegisterEvent("AudioCore::DspHle::tick_event", [this](u64, s64 cycles_late) {
            this->AudioTickCallback(cycles_late);
        });
    early_event = core_timing.RegisterEvent("AudioCore::DspHle::early_event",
                                            [this](u64, s64) { this->EarlyCallback(); });
    core_timing.ScheduleEvent(audio_frame_ticks, tick_event);
    if (g_dsp_async)
        StartWorker();
}

DspHle::Impl::~Impl() {
    StopWorker();
    core_timing.UnscheduleEvent(tick_event, 0);
    core_timing.UnscheduleEvent(early_event, 0);
}

namespace {
DspHle::Impl* g_async_impl = nullptr;
} // namespace

void DspHle::Impl::StartWorker() {
    memory_system.SetDspJoin(
        [](void* ctx) { static_cast<Impl*>(ctx)->Join(JoinCause::Memory); }, this);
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
    g_async_impl = this;
    LOG_INFO(Audio_DSP, "dspasync: audio frames computed on core 0");
}

void DspHle::Impl::StopWorker() {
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
    if (g_async_impl == this)
        g_async_impl = nullptr;
}

void DspHle::Impl::WorkerLoop() {
    std::unique_lock lock{job_mutex};
    for (;;) {
        job_cv.wait(lock, [this] { return job_go || job_quit; });
        if (job_quit)
            return;
        if (!job_go) // taken by the join (dspinline) meanwhile
            continue;
        job_go = false;
        pickup_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - job_posted)
                                          .count());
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

void DspHle::Impl::Join(JoinCause cause) {
    if (!pending)
        return;
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Dsp);
    joins[static_cast<std::size_t>(cause)]++;
    const auto w0 = std::chrono::steady_clock::now();
    const bool log_join = Memory::g_dsp_log && cause == JoinCause::Memory;
    const bool was_done = job_done_flag.load(std::memory_order_acquire);
    {
        std::unique_lock lock{job_mutex};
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
    wait_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - w0)
                                    .count());
    if (log_join) [[unlikely]] {
        const auto now = std::chrono::steady_clock::now();
        LogJoin(was_done,
                static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(w0 - job_posted).count()),
                static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(now - w0).count()));
    }
    pending = false;
    memory_system.DspTrap(false);
}

void DspHle::Impl::LogJoin(bool was_done, u64 since_post_us, u64 wait_us) {
    using HLE::SharedMemory;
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

    const u8* const base = dsp_memory->raw_memory.data();
    const std::size_t r0 = reinterpret_cast<const u8*>(&dsp_memory->regions.region_0) - base;
    const std::size_t r1 = reinterpret_cast<const u8*>(&dsp_memory->regions.region_1) - base;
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

DspState DspHle::Impl::GetDspState() const {
    return dsp_state;
}

u16 DspHle::Impl::RecvData(u32 register_number) {
    ASSERT_MSG(register_number == 0, "Unknown register_number {}", register_number);

    // Application reads this after requesting DSP shutdown, to verify the DSP has indeed shutdown
    // or slept.

    switch (GetDspState()) {
    case AudioCore::DspState::On:
        return 0;
    case AudioCore::DspState::Off:
    case AudioCore::DspState::Sleeping:
        return 1;
    default:
        UNREACHABLE();
        break;
    }
}

bool DspHle::Impl::RecvDataIsReady(u32 register_number) const {
    ASSERT_MSG(register_number == 0, "Unknown register_number {}", register_number);
    return true;
}

std::vector<u8> DspHle::Impl::PipeRead(DspPipe pipe_number, std::size_t length) {
    const std::size_t pipe_index = static_cast<std::size_t>(pipe_number);

    if (pipe_index >= num_dsp_pipe) {
        LOG_ERROR(Audio_DSP, "pipe_number = {} invalid", pipe_index);
        return {};
    }

    if (length > UINT16_MAX) { // Can only read at most UINT16_MAX from the pipe
        LOG_ERROR(Audio_DSP, "length of {} greater than max of {}", length, UINT16_MAX);
        return {};
    }

    std::vector<u8>& data = pipe_data[pipe_index];

    if (length > data.size()) {
        LOG_WARNING(
            Audio_DSP,
            "pipe_number = {} is out of data, application requested read of {} but {} remain",
            pipe_index, length, data.size());
        length = static_cast<u32>(data.size());
    }

    if (length == 0)
        return {};

    std::vector<u8> ret(data.begin(), data.begin() + length);
    data.erase(data.begin(), data.begin() + length);
    return ret;
}

size_t DspHle::Impl::GetPipeReadableSize(DspPipe pipe_number) const {
    const std::size_t pipe_index = static_cast<std::size_t>(pipe_number);

    if (pipe_index >= num_dsp_pipe) {
        LOG_ERROR(Audio_DSP, "pipe_number = {} invalid", pipe_index);
        return 0;
    }

    return pipe_data[pipe_index].size();
}

void DspHle::Impl::PipeWrite(DspPipe pipe_number, std::span<const u8> buffer) {
    switch (pipe_number) {
    case DspPipe::Audio: {
        if (buffer.size() != 4) {
            LOG_ERROR(Audio_DSP, "DspPipe::Audio: Unexpected buffer length {} was written",
                      buffer.size());
            return;
        }

        enum class StateChange {
            Initialize = 0,
            Shutdown = 1,
            Wakeup = 2,
            Sleep = 3,
        };

        // Waking up from sleep garbles some of the structs in the memory region. (TODO:
        // Implement this.) Applications store away the state of these structs before
        // sleeping and reset it back after wakeup on behalf of the DSP.

        switch (static_cast<StateChange>(buffer[0])) {
        case StateChange::Initialize:
            LOG_INFO(Audio_DSP, "Application has requested initialization of DSP hardware (tick {})",
                     core_timing.GetGlobalTicks());
            Initialize();
            AudioPipeWriteStructAddresses();
            dsp_state = DspState::On;
            break;
        case StateChange::Shutdown:
            LOG_INFO(Audio_DSP, "Application has requested shutdown of DSP hardware");
            dsp_state = DspState::Off;
            break;
        case StateChange::Wakeup:
            LOG_INFO(Audio_DSP, "Application has requested wakeup of DSP hardware");
            Wakeup();
            AudioPipeWriteStructAddresses();
            dsp_state = DspState::On;
            break;
        case StateChange::Sleep:
            LOG_INFO(Audio_DSP, "Application has requested sleep of DSP hardware");
            Sleep();
            AudioPipeWriteStructAddresses();
            dsp_state = DspState::Sleeping;
            break;
        default:
            LOG_ERROR(Audio_DSP,
                      "Application has requested unknown state transition of DSP hardware {}",
                      buffer[0]);
            dsp_state = DspState::Off;
            break;
        }

        return;
    }
    case DspPipe::Binary: {
        // TODO(B3N30): Make this async, and signal the interrupt
        HLE::BinaryMessage request{};
        if (sizeof(request) != buffer.size()) {
            LOG_CRITICAL(Audio_DSP, "got binary pipe with wrong size {}", buffer.size());
            UNIMPLEMENTED();
            return;
        }
        std::memcpy(&request, buffer.data(), buffer.size());
        if (request.header.codec != HLE::DecoderCodec::DecodeAAC) {
            LOG_CRITICAL(Audio_DSP, "got unknown codec {}", static_cast<u16>(request.header.codec));
            UNIMPLEMENTED();
            return;
        }
        const HLE::BinaryMessage response = aac_decoder->ProcessRequest(request);
        pipe_data[static_cast<u32>(pipe_number)].resize(sizeof(response));
        std::memcpy(pipe_data[static_cast<u32>(pipe_number)].data(), &response, sizeof(response));

        interrupt_handler(InterruptType::Pipe, DspPipe::Binary);
        break;
    }
    default:
        LOG_CRITICAL(Audio_DSP, "pipe_number = {} unimplemented",
                     static_cast<std::size_t>(pipe_number));
        UNIMPLEMENTED();
        return;
    }
}

void DspHle::Impl::SetInterruptHandler(
    std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> handler) {
    interrupt_handler = handler;
}

void DspHle::Impl::Initialize() {
    // TODO(PabloMK7): This is NOT the right way to do this,
    // but it is close enough. This makes sure the DSP state
    // is clean and consistent every time the HW is initialized,
    // but what is exactly reset needs to be figured out.
    dsp_memory->raw_memory.fill(0);
    mixers.Reset();
    for (auto& s : sources) {
        s.Reset();
    }
    aac_decoder->Reset();
    ResetPipes();
}

void DspHle::Impl::Sleep() {
    // TODO(PabloMK7): This is NOT the right way to do this,
    // but it is close enough. What state is saved on
    // real hardware still not figured out.
    backup_dsp_memory.raw_memory = dsp_memory->raw_memory;
    mixers.Sleep();
    for (auto& s : sources) {
        s.Sleep();
    }
    // TODO(PabloMK7): Figure out if we need to save the state
    // of the AAC decoder, probably not.
}

void DspHle::Impl::Wakeup() {
    // TODO(PabloMK7): This is NOT the right way to do this,
    // but it is close enough. What state is restored on
    // real hardware still not figured out.
    dsp_memory->raw_memory = backup_dsp_memory.raw_memory;
    backup_dsp_memory.raw_memory.fill(0);
    mixers.Wakeup();
    for (auto& s : sources) {
        s.Wakeup();
    }
    aac_decoder->Reset();
    ResetPipes();
}

void DspHle::Impl::ResetPipes() {
    for (auto& data : pipe_data) {
        data.clear();
    }
}

void DspHle::Impl::WriteU16(DspPipe pipe_number, u16 value) {
    const std::size_t pipe_index = static_cast<std::size_t>(pipe_number);

    std::vector<u8>& data = pipe_data.at(pipe_index);
    // Little endian
    data.emplace_back(value & 0xFF);
    data.emplace_back(value >> 8);
}

void DspHle::Impl::AudioPipeWriteStructAddresses() {
    // These struct addresses are DSP dram addresses.
    // See also: DSP_DSP::ConvertProcessAddressFromDspDram
    static const std::array<u16, 15> struct_addresses = {
        0x8000 + offsetof(HLE::SharedMemory, frame_counter) / 2,
        0x8000 + offsetof(HLE::SharedMemory, source_configurations) / 2,
        0x8000 + offsetof(HLE::SharedMemory, source_statuses) / 2,
        0x8000 + offsetof(HLE::SharedMemory, adpcm_coefficients) / 2,
        0x8000 + offsetof(HLE::SharedMemory, dsp_configuration) / 2,
        0x8000 + offsetof(HLE::SharedMemory, dsp_status) / 2,
        0x8000 + offsetof(HLE::SharedMemory, final_samples) / 2,
        0x8000 + offsetof(HLE::SharedMemory, intermediate_mix_samples) / 2,
        0x8000 + offsetof(HLE::SharedMemory, compressor) / 2,
        0x8000 + offsetof(HLE::SharedMemory, dsp_debug) / 2,
        0x8000 + offsetof(HLE::SharedMemory, unknown10) / 2,
        0x8000 + offsetof(HLE::SharedMemory, unknown11) / 2,
        0x8000 + offsetof(HLE::SharedMemory, unknown12) / 2,
        0x8000 + offsetof(HLE::SharedMemory, unknown13) / 2,
        0x8000 + offsetof(HLE::SharedMemory, unknown14) / 2,
    };

    // Begin with a u16 denoting the number of structs.
    WriteU16(DspPipe::Audio, static_cast<u16>(struct_addresses.size()));
    // Then write the struct addresses.
    for (u16 addr : struct_addresses) {
        WriteU16(DspPipe::Audio, addr);
    }
    // Signal that we have data on this pipe.
    interrupt_handler(InterruptType::Pipe, DspPipe::Audio);
}

size_t DspHle::Impl::CurrentRegionIndex() const {
    // The region with the higher frame counter is chosen unless there is wraparound.
    // This function only returns a 0 or 1.
    const u16 frame_counter_0 = dsp_memory->regions.region_0.frame_counter;
    const u16 frame_counter_1 = dsp_memory->regions.region_1.frame_counter;

    if (frame_counter_0 == 0xFFFFu && frame_counter_1 != 0xFFFEu) {
        // Wraparound has occurred.
        return 1;
    }

    if (frame_counter_1 == 0xFFFFu && frame_counter_0 != 0xFFFEu) {
        // Wraparound has occurred.
        return 0;
    }

    return (frame_counter_0 > frame_counter_1) ? 0 : 1;
}

HLE::SharedMemory& DspHle::Impl::ReadRegion() {
    return CurrentRegionIndex() == 0 ? dsp_memory->regions.region_0 : dsp_memory->regions.region_1;
}

HLE::SharedMemory& DspHle::Impl::WriteRegion() {
    return CurrentRegionIndex() != 0 ? dsp_memory->regions.region_0 : dsp_memory->regions.region_1;
}

StereoFrame16 DspHle::Impl::GenerateCurrentFrame() {
    return GenerateFrame(ReadRegion(), WriteRegion());
}

StereoFrame16 DspHle::Impl::RunPostedFrame() {
    return dbuf_job ? GenerateFrame(*shadow_in, *shadow_out) : GenerateCurrentFrame();
}

void DspHle::Impl::SnapshotInputs(HLE::SharedMemory& read) {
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

void DspHle::Impl::PublishResults() {
    HLE::SharedMemory& write =
        pub_region == 0 ? dsp_memory->regions.region_0 : dsp_memory->regions.region_1;
    write.source_statuses = shadow_out->source_statuses;
    write.dsp_status = shadow_out->dsp_status;
    write.intermediate_mix_samples = shadow_out->intermediate_mix_samples;
    write.final_samples = shadow_out->final_samples;
    pub_pending = false;
    parent.OutputFrame(std::move(shadow_frame)); // (emulation thread: the audio hash stays per tick)
    dbuf_publishes++;
}

StereoFrame16 DspHle::Impl::GenerateFrame(HLE::SharedMemory& read, HLE::SharedMemory& write) {
    std::array<QuadFrame32, 3> intermediate_mixes = {};

    // BB4 measurement: steady_clock time per part of the frame (sources, mixes, final mixers, output)
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    u64 tick_ns = 0, mix_ns = 0;
    u32 active = 0;
    // Generate intermediate mixes
    for (std::size_t i = 0; i < HLE::num_sources; i++) {
        const auto a = Clock::now();
        write.source_statuses.status[i] =
            sources[i].Tick(read.source_configurations.config[i], read.adpcm_coefficients.coeff[i]);
        const auto b = Clock::now();
        active += write.source_statuses.status[i].is_enabled ? 1 : 0;
        for (std::size_t mix = 0; mix < 3; mix++) {
            sources[i].MixInto(intermediate_mixes[mix], mix);
        }
        tick_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count();
        mix_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - b).count();
    }

    // Generate final mix
    const auto t1 = Clock::now();
    write.dsp_status = mixers.Tick(read.dsp_configuration, read.intermediate_mix_samples,
                                   write.intermediate_mix_samples, intermediate_mixes);
    const auto t2 = Clock::now();

    StereoFrame16 output_frame = mixers.GetOutput();

    // Write current output frame to the shared memory region
    for (std::size_t samplei = 0; samplei < output_frame.size(); samplei++) {
        for (std::size_t channeli = 0; channeli < output_frame[0].size(); channeli++) {
            write.final_samples.pcm16[samplei][channeli] = s16_le(output_frame[samplei][channeli]);
        }
    }

    const auto t3 = Clock::now();
    const auto ns = [](auto d) { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); };
    prof_frames++;
    prof_active += active;
    prof_tick_ns += tick_ns;
    prof_mix_ns += mix_ns;
    prof_final_ns += ns(t2 - t1);
    prof_out_ns += ns(t3 - t2);
    prof_total_ns += ns(t3 - t0);
    return output_frame;
}

bool DspHle::Impl::Tick() {
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Dsp);
    bool is_on = GetDspState() == DspState::On;

    if (is_on) {
        StereoFrame16 current_frame = {};

        if (async) {
            // The guest sees the frame's results exactly as before: until the join, every access
            // to the shared memory (and every DSP call) waits for it
            post_write_region = CurrentRegionIndex() != 0 ? 0 : 1; // the region this frame writes
            dbuf_job = g_dsp_dbuf;
            if (dbuf_job) {
                // dspdbuf: the previous frame (joined at this tick) becomes visible now; this one
                // runs on a snapshot and stays invisible until the next tick: no trap
                if (!shadow_in) {
                    shadow_in = std::make_unique<HLE::SharedMemory>();
                    shadow_out = std::make_unique<HLE::SharedMemory>();
                }
                if (pub_pending)
                    PublishResults();
                SnapshotInputs(ReadRegion());
                // (the synchronous frame overwrites these in place; start from the region's values)
                shadow_out->intermediate_mix_samples = WriteRegion().intermediate_mix_samples;
                pub_region = post_write_region;
                pub_pending = true;
            } else {
                memory_system.DspTrap(true);
            }
            {
                std::scoped_lock lock{job_mutex};
                job_done = false;
                job_done_flag.store(false, std::memory_order_release);
                job_posted = std::chrono::steady_clock::now();
                job_go = true;
            }
            job_cv.notify_one();
            pending = true;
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
            if (prof_frames >= 400) { // with the dspasync line, ~every 2 s (not per frame: UDP flood)
                LOG_INFO(Audio_DSP,
                         "DSPPROF per frame: total {:.0f} us = sources {:.0f} + mixes {:.0f} + final mixers {:.0f} + "
                         "output {:.0f}; active sources {:.1f}",
                         prof_total_ns / 1e3 / prof_frames, prof_tick_ns / 1e3 / prof_frames,
                         prof_mix_ns / 1e3 / prof_frames, prof_final_ns / 1e3 / prof_frames,
                         prof_out_ns / 1e3 / prof_frames, double(prof_active) / prof_frames);
                prof_frames = prof_active = 0;
                prof_tick_ns = prof_mix_ns = prof_final_ns = prof_out_ns = prof_total_ns = 0;
            }
            return is_on;
        }

        // TODO: Check dsp::DSP semaphore (which indicates emulated application has finished writing
        // to shared memory region)
        current_frame = GenerateCurrentFrame();

        parent.OutputFrame(std::move(current_frame));
    }

    return is_on;
}

void DspHle::Impl::EarlyCallback() {
    // dspearly (design B): the frame is computed from the shared memory as it is now, a fraction of a
    // frame before its tick, so the worker is usually done when the game reads the results after the
    // interrupt. A game write in that last fraction lands in the next frame (the timing change).
    if (!async || g_dsp_dbuf || GetDspState() != DspState::On) // (dspdbuf: always at the tick)
        return;
    Join(JoinCause::Tick);
    Tick();
    posted_early = true;
}

void DspHle::Impl::AudioTickCallback(s64 cycles_late) {
    if (posted_early) {
        posted_early = false;
        if (GetDspState() == DspState::On)
            interrupt_handler(InterruptType::Pipe, DspPipe::Audio);
    } else {
        Join(JoinCause::Tick);
        if (Tick()) {
            // TODO(merry): Signal all the other interrupts as appropriate.
            interrupt_handler(InterruptType::Pipe, DspPipe::Audio);
        }
    }

    // Reschedule recurrent event
    const double time_scale =
        Settings::values.enable_realtime_audio
            ? std::max(0.01, // Arbitrary small value to prevent time_scale from approaching zero
                       Core::System::GetInstance().GetStableFrameTimeScale())
            : 1.0;
    s64 adjusted_ticks = static_cast<s64>(audio_frame_ticks / time_scale - cycles_late);
    core_timing.ScheduleEvent(adjusted_ticks, tick_event);
    if (async && g_dsp_early > 0 && g_dsp_early < 100) {
        const s64 lead = static_cast<s64>(audio_frame_ticks / time_scale * g_dsp_early / 100);
        if (adjusted_ticks > lead)
            core_timing.ScheduleEvent(adjusted_ticks - lead, early_event);
    }
}

DspHle::DspHle(Core::System& system, Memory::MemorySystem& memory, Core::Timing& timing)
    : DspInterface(system), impl(std::make_unique<Impl>(*this, memory, timing)) {}
DspHle::~DspHle() = default;

u16 DspHle::RecvData(u32 register_number) {
    impl->Join(Impl::JoinCause::Service);
    return impl->RecvData(register_number);
}

bool DspHle::RecvDataIsReady(u32 register_number) const {
    impl->JoinConst(Impl::JoinCause::Service);
    return impl->RecvDataIsReady(register_number);
}

void DspHle::SetSemaphore(u16 semaphore_value) {
    // Do nothing in HLE
}

std::vector<u8> DspHle::PipeRead(DspPipe pipe_number, std::size_t length) {
    impl->Join(Impl::JoinCause::Service);
    return impl->PipeRead(pipe_number, length);
}

size_t DspHle::GetPipeReadableSize(DspPipe pipe_number) const {
    impl->JoinConst(Impl::JoinCause::Service);
    return impl->GetPipeReadableSize(pipe_number);
}

void DspHle::PipeWrite(DspPipe pipe_number, std::span<const u8> buffer) {
    impl->Join(Impl::JoinCause::Service);
    impl->PipeWrite(pipe_number, buffer);
}

void DspHle::SetInterruptHandler(
    std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> handler) {
    impl->Join(Impl::JoinCause::Service);
    impl->SetInterruptHandler(handler);
};

void DspHle::LoadComponent(std::span<const u8> component_data) {
    // HLE doesn't need DSP program. Only log some info here
    LOG_INFO(Service_DSP, "Firmware hash: {:#018x}",
             Common::ComputeHash64<Common::HashAlgo64::CityHash>(component_data.data(),
                                                                 component_data.size()));
    // Some versions of the firmware have the location of DSP structures listed here.
    if (component_data.size() > 0x37C) {
        LOG_INFO(
            Service_DSP, "Structures hash: {:#018x}",
            Common::ComputeHash64<Common::HashAlgo64::CityHash>(component_data.data() + 0x340, 60));
    }
}

void DspHle::UnloadComponent() {
    // Do nothing
}

void DspSync() {
    // (dspdbuf: the frame in flight reaches the sink and the hash at the next tick, not this vblank)
    if (g_async_impl && !g_async_impl->DbufInFlight())
        g_async_impl->Join(DspHle::Impl::JoinCause::Sync);
}

} // namespace AudioCore
