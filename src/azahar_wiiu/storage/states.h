// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Save-state files: the emulated frame (4 bytes, host order) and then System::SaveStateBuffer's
// bytes. States are endian-specific: make them with the PPC build (Cemu).

#include <string>
#include <vector>
#include "common/common_types.h"

namespace AppStorage {

// False when the file is missing or short
bool ReadStateFile(const std::string& path, u32& frame, std::vector<u8>& buffer);
bool WriteStateFile(const std::string& path, u32 frame, const std::vector<u8>& buffer);
// The save-state hotkey's file: sd:/wiiu/azahar/states/<game>-<frame>.state (makes the folder)
std::string HotkeyStatePath(const std::string& game_path, u32 frame);

} // namespace AppStorage
