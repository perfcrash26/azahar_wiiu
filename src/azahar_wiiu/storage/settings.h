// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Where the app's files are and what they say: the SD folder (sd:/wiiu/azahar/, common/wiiu_home.h),
// the WUHB content, settings.txt and the feature keys, and which game to run.

#include <string>
#include "common/common_types.h"
#include "common/feature_keys.h"

namespace AppStorage {

// A file in the WUHB content (fs:/vol/content/)
std::string ContentPath(const std::string& name = {});
// A file in the SD folder
std::string HomePath(const std::string& name = {});

// First line of a text file, trimmed; empty if the file is missing
std::string ReadLine(const std::string& path);
// A setting file from the SD folder, else the WUHB content; empty if neither has it
std::string SettingFile(const char* name);

// The feature keys: a battery run's battery.cfg entry, else settings.txt (key=value, one per line or
// ';'-separated; the defaults are the console-proven settings)
const Common::FeatureKeys& Keys();
std::string Key(const char* key, const char* def = "");
bool KeyOn(const char* key, bool def);
u32 KeyNum(const char* key, u32 def);

// The game to run: argv[1], the battery run's app / game, game.txt, a boot.* file, else the game
// picker (sd:/wiiu/azahar/games/). Empty when there is none.
std::string FindApplication(int argc, char** argv);

} // namespace AppStorage
