// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <coreinit/cache.h>
#include <coreinit/core.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <sndcore2/core.h>
#include <sndcore2/device.h>
#include <sndcore2/voice.h>
#include "audio_core/audio_types.h"
#include "audio_core/wiiu_ax_sink.h"
#include "common/logging/log.h"
#include "common/wiiu_perf.h"

namespace AudioCore {

/// axcore=<0|1|2> (pa7): the core AX is initialised (and quit) on. AX runs its interrupt-service
/// thread ({SYS AX IST}, priority 14) on that core: on core 2 (the main thread's, default before
/// pa7) it took ~1/3 of the GPU thread's core in MK7 (pa4 profile)
int g_ax_core = 0;

namespace {
// Runs fn on a short-lived thread pinned to `core`, waits for it
template <typename F>
void RunOnCore(int core, F&& fn) {
    if (core < 0 || core > 2 || static_cast<int>(OSGetCoreId()) == core) {
        fn();
        return;
    }
    struct Ctx {
        F* fn;
    } ctx{&fn};
    static OSThread thread;
    alignas(16) static u8 stack[64 * 1024];
    const auto entry = [](int, const char** argv) -> int {
        auto* c = reinterpret_cast<Ctx*>(argv);
        (*c->fn)();
        return 0;
    };
    const u32 affinity = core == 0 ? OS_THREAD_ATTRIB_AFFINITY_CPU0
                         : core == 1 ? OS_THREAD_ATTRIB_AFFINITY_CPU1
                                     : OS_THREAD_ATTRIB_AFFINITY_CPU2;
    if (!OSCreateThread(&thread, entry, 0, reinterpret_cast<char*>(&ctx), stack + sizeof(stack),
                        sizeof(stack), 16, static_cast<OSThreadAttributes>(affinity))) {
        fn();
        return;
    }
    OSResumeThread(&thread);
    int result = 0;
    OSJoinThread(&thread, &result);
}
} // namespace

namespace {
constexpr u32 RING_FRAMES = 4096; // per channel, ~125 ms at 32728 Hz
constexpr u32 AHEAD_FRAMES = 1536; // how far the sink keeps ahead of playback (~47 ms)
constexpr u32 CHUNK_FRAMES = 512;  // the most one callback is asked for (as SDL did)
} // namespace

struct WiiUAXSink::Impl {
    std::array<s16*, 2> ring{};
    std::array<AXVoice*, 2> voice{};
    u32 write_pos = 0;
    std::function<void(s16*, std::size_t)> cb;
    std::mutex cb_mutex;
    std::atomic<bool> running{false};
    std::thread feeder;
    std::array<s16, CHUNK_FRAMES * 2> chunk{};
    bool ok = false;

    // Level report every ~5 s, as the SDL sink's (starvation shows as peak 0)
    u64 stat_frames = 0, stat_calls = 0;
    int stat_peak = 0;
    // pa8: playback catching up with the feeder (the ring ran dry: a glitch) and the lowest lead
    u32 stat_overtaken = 0, stat_min_ahead = RING_FRAMES;
    double stat_sum_sq = 0;

    u32 PlayPos() {
        AXVoiceOffsets offsets{};
        AXGetVoiceOffsets(voice[0], &offsets);
        return offsets.currentOffset % RING_FRAMES;
    }

    void Fill(u32 frames) {
        {
            std::lock_guard lock{cb_mutex};
            if (cb)
                cb(chunk.data(), frames);
            else
                std::fill(chunk.begin(), chunk.begin() + frames * 2, 0);
        }
        for (u32 i = 0; i < frames; i++) {
            const u32 pos = (write_pos + i) % RING_FRAMES;
            ring[0][pos] = chunk[2 * i];
            ring[1][pos] = chunk[2 * i + 1];
            stat_peak = std::max({stat_peak, std::abs(static_cast<int>(chunk[2 * i])),
                                  std::abs(static_cast<int>(chunk[2 * i + 1]))});
            stat_sum_sq += static_cast<double>(chunk[2 * i]) * chunk[2 * i] +
                           static_cast<double>(chunk[2 * i + 1]) * chunk[2 * i + 1];
        }
        // Flush what was written (one or two runs, the ring wraps)
        const u32 first = std::min(frames, RING_FRAMES - write_pos);
        for (s16* channel : ring) {
            DCFlushRange(channel + write_pos, first * sizeof(s16));
            if (first < frames)
                DCFlushRange(channel, (frames - first) * sizeof(s16));
        }
        write_pos = (write_pos + frames) % RING_FRAMES;
        stat_frames += frames;
        stat_calls++;
        if (stat_frames >= 5ull * native_sample_rate) {
            LOG_INFO(Audio_Sink,
                     "audio: {} frames in {} callbacks, peak {}, rms {:.0f} (AX); ring ran dry {}x, lowest lead "
                     "{} frames",
                     stat_frames, stat_calls, stat_peak, std::sqrt(stat_sum_sq / (stat_frames * 2)),
                     stat_overtaken, stat_min_ahead);
            stat_overtaken = 0;
            stat_min_ahead = RING_FRAMES;
            stat_frames = stat_calls = 0;
            stat_peak = 0;
            stat_sum_sq = 0;
        }
    }

    void Feed() {
        WiiUPerf::NoteThread("audio_cb");
        while (running.load(std::memory_order_relaxed)) {
            const u32 play = PlayPos();
            u32 ahead = (write_pos + RING_FRAMES - play) % RING_FRAMES;
            if (ahead > RING_FRAMES - AHEAD_FRAMES) {
                // playback passed the write position: the ring ran dry (counted), restart just ahead
                stat_overtaken++;
                write_pos = play;
                ahead = 0;
            }
            stat_min_ahead = std::min(stat_min_ahead, ahead);
            if (ahead < AHEAD_FRAMES) {
                Fill(std::min(AHEAD_FRAMES - ahead, CHUNK_FRAMES));
                continue;
            }
            OSSleepTicks(OSMillisecondsToTicks(2));
        }
    }
};

WiiUAXSink::WiiUAXSink(std::string_view) : impl(std::make_unique<Impl>()) {
    if (!AXIsInit()) {
        RunOnCore(g_ax_core, [] {
            AXInitParams params{};
            params.renderer = AX_INIT_RENDERER_48KHZ;
            params.pipeline = AX_INIT_PIPELINE_SINGLE;
            AXInitWithParams(&params);
        });
        LOG_INFO(Audio_Sink, "AX initialised on core {}", g_ax_core);
    }
    for (int c = 0; c < 2; c++) {
        impl->ring[c] = static_cast<s16*>(MEMAllocFromDefaultHeapEx(RING_FRAMES * sizeof(s16), 64));
        impl->voice[c] = AXAcquireVoice(31, nullptr, nullptr);
        if (!impl->ring[c] || !impl->voice[c]) {
            LOG_CRITICAL(Audio_Sink, "AX sink: no voice or memory");
            return;
        }
        std::memset(impl->ring[c], 0, RING_FRAMES * sizeof(s16));
        DCFlushRange(impl->ring[c], RING_FRAMES * sizeof(s16));
    }
    for (int c = 0; c < 2; c++) {
        AXVoice* v = impl->voice[c];
        AXVoiceBegin(v);
        AXSetVoiceType(v, 0);
        AXVoiceVeData ve{0x8000, 0};
        AXSetVoiceVe(v, &ve);
        // Left voice on channel 0, right on channel 1, on the TV and the GamePad
        AXVoiceDeviceMixData mix[6]{};
        mix[c].bus[0].volume = 0x8000;
        AXSetVoiceDeviceMix(v, AX_DEVICE_TYPE_TV, 0, mix);
        AXSetVoiceDeviceMix(v, AX_DEVICE_TYPE_DRC, 0, mix);
        AXVoiceOffsets offsets{};
        offsets.dataType = AX_VOICE_FORMAT_LPCM16;
        offsets.loopingEnabled = AX_VOICE_LOOP_ENABLED;
        offsets.loopOffset = 0;
        offsets.endOffset = RING_FRAMES - 1;
        offsets.currentOffset = 0;
        offsets.data = impl->ring[c];
        AXSetVoiceOffsets(v, &offsets);
        AXSetVoiceSrcType(v, AX_VOICE_SRC_TYPE_LINEAR);
        AXSetVoiceSrcRatio(v, static_cast<float>(native_sample_rate) / 48000.0f);
        AXVoiceEnd(v);
    }
    // Start both in the same AX frame
    AXVoiceBegin(impl->voice[0]);
    AXVoiceBegin(impl->voice[1]);
    AXSetVoiceState(impl->voice[0], AX_VOICE_STATE_PLAYING);
    AXSetVoiceState(impl->voice[1], AX_VOICE_STATE_PLAYING);
    AXVoiceEnd(impl->voice[1]);
    AXVoiceEnd(impl->voice[0]);
    impl->ok = true;
    impl->running = true;
    impl->feeder = std::thread([this] { impl->Feed(); });
    LOG_INFO(Audio_Sink, "AX sink: {} Hz into the 48 kHz renderer, ring {} frames", native_sample_rate,
             RING_FRAMES);
}

WiiUAXSink::~WiiUAXSink() {
    impl->running = false;
    if (impl->feeder.joinable())
        impl->feeder.join();
    for (int c = 0; c < 2; c++) {
        if (impl->voice[c]) {
            AXVoiceBegin(impl->voice[c]);
            AXSetVoiceState(impl->voice[c], AX_VOICE_STATE_STOPPED);
            AXVoiceEnd(impl->voice[c]);
            AXFreeVoice(impl->voice[c]);
        }
    }
    RunOnCore(g_ax_core, [] { AXQuit(); });
    for (s16* channel : impl->ring)
        if (channel)
            MEMFreeToDefaultHeap(channel);
}

unsigned int WiiUAXSink::GetNativeSampleRate() const {
    return native_sample_rate;
}

void WiiUAXSink::SetCallback(std::function<void(s16*, std::size_t)> cb) {
    std::lock_guard lock{impl->cb_mutex};
    impl->cb = std::move(cb);
}

} // namespace AudioCore
