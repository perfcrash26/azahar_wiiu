// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// The Wii U port's environment switches (reference runner, debug dumps): AZAHAR_<name>, else the
// old CITRA_<name>, so scripts written for either name keep working.

#include <cstdlib>
#include <string>

namespace Common {

/// The value of AZAHAR_<name> (else CITRA_<name>), or nullptr when neither is set
inline const char* AzaharEnv(const char* name) {
    if (const char* v = std::getenv((std::string("AZAHAR_") + name).c_str()))
        return v;
    return std::getenv((std::string("CITRA_") + name).c_str());
}

} // namespace Common
