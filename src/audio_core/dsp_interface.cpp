// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <cstddef>
#include "audio_core/dsp_interface.h"
#include "audio_core/sink.h"
#include "audio_core/sink_details.h"
#include "common/assert.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/dumping/backend.h"

namespace AudioCore {

#ifdef CITRA_WIIU_FRONTEND
std::string wiiu_audio_dump_path; // set by the Wii U frontend
// Running FNV-1a hash of every DSP output sample value (byte order independent), for the
// battery's correctness checks; plus the number of stereo frames and non-zero frames
u32 wiiu_audio_hash = 0x811C9DC5u;
u64 wiiu_audio_frames = 0;
u64 wiiu_audio_nonzero = 0;
#endif

DspInterface::DspInterface(Core::System& system_) : system(system_) {}

DspInterface::~DspInterface() = default;

void DspInterface::SetSink(AudioCore::SinkType sink_type, std::string_view audio_device) {
    // Dispose of the current sink first to avoid contention.
    sink.reset();

    sink = AudioCore::GetSinkDetails(sink_type).create_sink(audio_device);
    sink->SetCallback(
        [this](s16* buffer, std::size_t num_frames) { OutputCallback(buffer, num_frames); });
    time_stretcher.SetOutputSampleRate(sink->GetNativeSampleRate());
}

Sink& DspInterface::GetSink() {
    ASSERT(sink);
    return *sink.get();
}

void DspInterface::EnableStretching(bool enable) {
    enable_time_stretching = enable;
}

void DspInterface::OutputFrame(StereoFrame16 frame) {
    if (!sink) {
        return;
    }
#ifdef CITRA_WIIU_FRONTEND
    {
        // Level of what the DSP produces (before the FIFO and time stretching), and an optional
        // raw dump of it (s16 stereo, host endian, 32728 Hz) that doesn't depend on speed
        static std::FILE* dump = nullptr;
        static bool dump_tried = false;
        if (!dump_tried && !wiiu_audio_dump_path.empty()) {
            dump_tried = true;
            dump = std::fopen(wiiu_audio_dump_path.c_str(), "wb");
            LOG_INFO(Audio_DSP, "Audio dump {}: {}", wiiu_audio_dump_path, dump ? "open" : "failed");
        }
        if (dump)
            std::fwrite(frame.data(), sizeof(frame[0]), frame.size(), dump);
        static u64 frames_out = 0;
        static int peak = 0;
        for (const auto& s : frame) {
            peak = std::max({peak, std::abs(static_cast<int>(s[0])), std::abs(static_cast<int>(s[1]))});
        }
        for (const auto& s : frame) {
            for (const s16 v : s) {
                const u16 u = static_cast<u16>(v);
                wiiu_audio_hash = (wiiu_audio_hash ^ (u & 0xFF)) * 0x01000193u;
                wiiu_audio_hash = (wiiu_audio_hash ^ (u >> 8)) * 0x01000193u;
            }
            wiiu_audio_nonzero += (s[0] | s[1]) != 0;
        }
        wiiu_audio_frames += frame.size();
        frames_out += frame.size();
        if (frames_out >= 32768) { // about 1 s of emulated audio
            LOG_INFO(Audio_DSP, "dsp out: {} frames, peak {}", frames_out, peak);
            if (dump)
                std::fflush(dump);
            frames_out = 0;
            peak = 0;
        }
    }
#endif

    if (sink->ImmediateSubmission()) {
        sink->PushSamples(frame.data(), frame.size());
    } else {
        fifo.Push(frame.data(), frame.size());
    }

    auto video_dumper = system.GetVideoDumper();
    if (video_dumper && video_dumper->IsDumping()) {
        video_dumper->AddAudioFrame(std::move(frame));
    }
}

void DspInterface::OutputSample(std::array<s16, 2> sample) {
    if (!sink) {
        return;
    }

    if (sink->ImmediateSubmission()) {
        sink->PushSamples(&sample, 1);
    } else {
        fifo.Push(&sample, 1);
    }

    auto video_dumper = system.GetVideoDumper();
    if (video_dumper && video_dumper->IsDumping()) {
        video_dumper->AddAudioSample(std::move(sample));
    }
}

void DspInterface::OutputCallback(s16* buffer, std::size_t num_frames) {
    // Determine if we should stretch based on the current emulation speed.
    // TODO: Only activate audio stretching when emulation speed goes below 95% threshold
    //       (see #2487) -OS
    if (performing_time_stretching && !enable_time_stretching) {
        // If we just stopped stretching, flush the stretcher before returning to normal output.
        flushing_time_stretcher = true;
    }
    performing_time_stretching = enable_time_stretching.load();

    std::size_t frames_written = 0;
    if (performing_time_stretching) {
        const std::vector<s16> in{fifo.Pop()};
        const std::size_t num_in{in.size() / 2};
        frames_written = time_stretcher.Process(in.data(), num_in, buffer, num_frames);
    } else {
        if (flushing_time_stretcher) {
            time_stretcher.Flush();
            frames_written = time_stretcher.Process(nullptr, 0, buffer, num_frames);
            flushing_time_stretcher = false;

            // Make sure any frames that did not fit are cleared from the time stretcher,
            // so that they do not bleed into the next time the stretcher is enabled.
            time_stretcher.Clear();
        }
        frames_written += fifo.Pop(buffer, num_frames - frames_written);
    }

    if (frames_written > 0) {
        std::memcpy(&last_frame[0], buffer + 2 * (frames_written - 1), 2 * sizeof(s16));
    }

    // Hold last emitted frame; this prevents popping.
    for (std::size_t i = frames_written; i < num_frames; i++) {
        std::memcpy(buffer + 2 * i, &last_frame[0], 2 * sizeof(s16));
    }

    // Implementation of the hardware volume slider
    // A cubic curve is used to approximate a linear change in human-perceived loudness
    const float linear_volume = std::clamp(Settings::Volume(), 0.0f, 1.0f);
    if (linear_volume != 1.0) {
        const float volume_scale_factor = linear_volume * linear_volume * linear_volume;
        for (std::size_t i = 0; i < num_frames; i++) {
            buffer[i * 2 + 0] = static_cast<s16>(buffer[i * 2 + 0] * volume_scale_factor);
            buffer[i * 2 + 1] = static_cast<s16>(buffer[i * 2 + 1] * volume_scale_factor);
        }
    }
}

} // namespace AudioCore
