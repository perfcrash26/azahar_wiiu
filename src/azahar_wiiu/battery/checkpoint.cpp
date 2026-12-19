// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Battery checkpoints: HASH lines (both screens and the DSP output) and the dump=1 frame files.
// Same code in the Wii U and the reference build.

#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>
#include <tuple>
#include <fmt/format.h>
#include "azahar_wiiu/battery/battery.h"
#include "common/logging/log.h"
#include "core/core.h"
#include "video_core/gpu.h"
#include "video_core/renderer_software/renderer_software.h"
#ifdef __WIIU__
#include "common/settings.h"
#include "video_core/renderer_gx2/core/renderer_gx2.h"
#endif

namespace AudioCore { // dsp_interface.cpp
extern u32 wiiu_audio_hash;
extern u64 wiiu_audio_frames;
extern u64 wiiu_audio_nonzero;
} // namespace AudioCore

namespace Battery {

const std::vector<u8>* ScreenPixels(Core::System& system, int screen_id, u32* height) {
    auto& renderer = system.GPU().Renderer();
    const auto screen = static_cast<VideoCore::ScreenId>(screen_id);
#ifdef __WIIU__
    if (Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::GX2) {
        const auto& info = static_cast<GX2::RendererGX2&>(renderer).Screen(screen);
        *height = info.height;
        return info.pixels.empty() ? nullptr : &info.pixels;
    }
#endif
    const auto& info = static_cast<SwRenderer::RendererSoftware&>(renderer).Screen(screen);
    *height = info.height;
    return info.pixels.empty() ? nullptr : &info.pixels;
}

namespace {
std::mutex snap_mutex;
std::map<u32, std::tuple<u32, u64, u64>> audio_snaps; // frame -> hash, frames, nonzero
} // namespace

void SnapAudio(u32 frame) {
    static const std::vector<u32> hash_frames = Frames("hash");
    if (std::find(hash_frames.begin(), hash_frames.end(), frame) == hash_frames.end())
        return;
    std::scoped_lock lock{snap_mutex};
    audio_snaps[frame] = {AudioCore::wiiu_audio_hash, AudioCore::wiiu_audio_frames,
                          AudioCore::wiiu_audio_nonzero};
}

std::string Checkpoint(Core::System& system, u32 frame) {
    // The vblank snapshot when there is one (GPU thread: the DSP has run on since), else now
    std::tuple<u32, u64, u64> snap;
    bool snapped = false;
    {
        std::scoped_lock lock{snap_mutex};
        if (const auto it = audio_snaps.find(frame); it != audio_snaps.end()) {
            snap = it->second;
            snapped = true;
        }
    }
    if (!snapped)
        snap = {AudioCore::wiiu_audio_hash, AudioCore::wiiu_audio_frames,
                AudioCore::wiiu_audio_nonzero};
    const auto [a_hash, a_frames, a_nonzero] = snap;
    u32 h = 0x811C9DC5u;
    const bool dump = Active() && Flag("dump");
    for (const auto id : {VideoCore::ScreenId::TopLeft, VideoCore::ScreenId::Bottom}) {
        u32 height = 0;
        const auto* pixels = ScreenPixels(system, static_cast<int>(id), &height);
        if (!pixels)
            continue;
        for (const u8 b : *pixels)
            h = (h ^ b) * 0x01000193u;
        // dump=1: raw RGBA8 rows of `height` pixels (frame-<n>-<top|bottom>-<w>x<h>.rgba), to
        // compare renderers on the PC
        if (dump && height) {
            const u32 rows = static_cast<u32>(pixels->size() / (height * 4));
            const std::string path =
                fmt::format("{}frame-{}-{}-{}x{}.rgba", RunDir(), frame,
                            id == VideoCore::ScreenId::TopLeft ? "top" : "bottom", height, rows);
            if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fwrite(pixels->data(), 1, pixels->size(), f);
                std::fclose(f);
            }
        }
    }
    LOG_INFO(Frontend, "HASH frame={} v={:08x} a={:08x} audio_frames={} audio_nonzero={} tick={}",
             frame, h, a_hash, a_frames, a_nonzero, VideoCore::present_ticks.load());
    return fmt::format("v{}={:08x} a{}={:08x}", frame, h, frame, a_hash);
}

} // namespace Battery
