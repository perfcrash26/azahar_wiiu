// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Wii U hooks at frame boundaries: the emulated vblank (battery harness, frontend) and top-screen
// buffer swaps (frameskip, the meas=1 frame count).

#pragma once

#include <atomic>
#include <functional>
#include "common/common_types.h"

namespace Pica {
class PicaCore;
}

namespace VideoCore {

/// Emulated ticks at the vblank being presented (taken on the emulation thread; for the battery
/// checkpoints, which run on the present path)
extern std::atomic<u64> present_ticks;
/// Frontend work that must follow emulated time (battery input scripts, audio snapshots): runs on
/// the emulation thread at each vblank, where the present (and so PollEvents) runs without the
/// GPU thread. With the GPU thread PollEvents runs on that thread, as much as two frames late.
void SetVBlankHook(std::function<void()> hook);
/// GPU::VBlankCallback: runs the hook (emulation thread)
void RunVBlankHook();

/// GPU::SetBufferSwap, top screen (the thread that runs it): a swap to another buffer ends a game
/// frame. Wii U frameskip: games at 30 fps swap every other VBlank, so counting VBlanks would skip
/// none or all of their draws; some games re-swap the same buffer every VBlank, which counts not.
void TopScreenSwap(Pica::PicaCore& pica, PAddr shown);

} // namespace VideoCore
