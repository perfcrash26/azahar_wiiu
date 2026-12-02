// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>

// Game picker for a standalone launch (SDL-free frontend): lists the games in a folder on the TV
// and GamePad, picked with the GamePad or a Pro / Classic Controller.
namespace Picker {

/// Shows the .cci/.cxi/.3ds/.3dsx files in `dir` (a path ending in '/'), with `last` (a full
/// path) selected if it is there. Returns the chosen game's full path; empty when there are no
/// games or the app is closing (HOME menu -> Close).
std::string Choose(const std::string& dir, const std::string& last);

} // namespace Picker
