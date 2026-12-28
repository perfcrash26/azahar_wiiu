// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// The save-state hotkey, without the pads (host tested: wiiu/tests/host/app/save_hotkey_test.cpp).
// The left stick click saves when held ~1 s (any frontend); the GamePad TV button saves on one
// press (native frontend; the console may report it for a single poll only).

#include <atomic>
#include "common/common_types.h"

namespace InputWiiU {

/// A press latched on its rising edge until it is taken: Poll on the input thread, Take on the
/// emulation thread. One press however long it is held, even if it was down for a single poll.
class PressLatch {
public:
    void Poll(bool down) {
        if (down && !was_down)
            pressed.store(true, std::memory_order_relaxed);
        was_down = down;
    }
    /// True once per press since the last Take
    bool Take() {
        return pressed.exchange(false, std::memory_order_relaxed);
    }

private:
    std::atomic<bool> pressed{false};
    bool was_down = false;
};

/// Once per emulated frame: true when a save should start. held = the left stick click is down
/// (saves after HoldFrames frames, once per hold); pressed = a taken TV press (saves at once).
class SaveHotkey {
public:
    static constexpr u32 HoldFrames = 60; // ~1 s

    bool Frame(bool held, bool pressed) {
        hold_frames = held ? hold_frames + 1 : 0;
        return hold_frames == HoldFrames || pressed;
    }

private:
    u32 hold_frames = 0;
};

} // namespace InputWiiU
