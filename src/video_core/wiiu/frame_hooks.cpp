// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include "video_core/pica/pica_core.h"
#include "video_core/wiiu/frame_hooks.h"
#include "video_core/renderer_gx2/diag/census.h"
#include "video_core/wiiu_meas.h"

namespace VideoCore {

std::atomic<u64> present_ticks{0};

namespace {
std::function<void()> vblank_hook;
}

void SetVBlankHook(std::function<void()> hook) {
    vblank_hook = std::move(hook);
}

void RunVBlankHook() {
    if (vblank_hook)
        vblank_hook();
}

void TopScreenSwap(Pica::PicaCore& pica, PAddr shown) {
    if (WiiUMeas::g_on) {
        static PAddr meas_last = 0;
        if (shown != meas_last) {
            meas_last = shown;
            WiiUMeas::Frame();
        }
    }
    if (GX2::Census::g_copies || GX2::Census::g_waits) {
        static PAddr census_last = 0;
        if (shown != census_last) {
            census_last = shown;
            GX2::Census::g_frames.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (pica.frameskip != 0) {
        static PAddr last_shown = 0;
        if (shown != last_shown) {
            last_shown = shown;
            pica.shown_frame_skipped = pica.skip_draws;
            pica.skip_draws = (++pica.game_frames % (pica.frameskip + 1)) != 0;
        }
    }
}

} // namespace VideoCore
