// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include <vector>
#include "common/common_types.h"

namespace InputScript {

// Scripted input for unattended runs, timed in emulated frames (one per PollEvents), so a
// script behaves the same at any emulation speed. One action per line, '#' starts a comment:
//   <frame> press <button> [frames]   buttons: A B X Y L R ZL ZR UP DOWN LEFT RIGHT START SELECT
//   <frame> touch <x> <y> [frames]    bottom-screen pixel, 0-319 x 0-239
//   <frame> stick <x> <y> [frames]    Circle Pad, -100 to 100, y up
//   <frame> log <text>                prints "SCRIPT <frame> <text>"
//   <frame> exit                      ends emulation cleanly
struct Action {
    enum class Type { Press, Touch, Stick, Log, Exit } type;
    u32 frame = 0;
    u32 frames = 1;
    u32 button_mask = 0; // InputWiiU button bits
    int x = 0, y = 0;
    std::string text;
};

struct State {
    u32 buttons = 0;     // buttons held by the script this frame
    bool touch = false;  // touching this frame
    int x = 0, y = 0;    // touch position (bottom-screen pixels)
    bool exit = false;   // an exit action fired
};

bool Load(const std::string& path);
bool Active();
// Called once per emulated frame; returns the scripted state for that frame
State Step(u32 frame);

} // namespace InputScript
