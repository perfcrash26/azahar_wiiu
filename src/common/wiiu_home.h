// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/// The app's SD folder, with a trailing slash: "fs:/vol/external01/wiiu/azahar/", or the older
/// "fs:/vol/external01/wiiu/citra/" when only that one exists (cards set up before the rename).
/// Decided on the first call; the new folder is created when neither exists. Elsewhere: "./".
const char* WiiUHomeDir(void);

#ifdef __cplusplus
}

#include <string>

namespace Common {

/// A file or folder in the app's SD folder
inline std::string WiiUHome(const char* sub = "") {
    return std::string(WiiUHomeDir()) + sub;
}

/// A path from a setting file: absolute ("fs:/...") as is, else relative to the SD root. Paths into
/// either app folder ("wiiu/azahar/..." or the old "wiiu/citra/...") go to the folder in use.
std::string WiiUSdPath(const std::string& path);

} // namespace Common
#endif
