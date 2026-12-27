// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstring>
#include <sys/stat.h>
#include "common/wiiu/home.h"

namespace {
constexpr const char* SdRoot = "fs:/vol/external01/";
constexpr const char* Home = AZAHAR_WIIU_HOME;

bool IsDir(std::string path) {
    path.pop_back(); // no trailing slash for stat
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
} // namespace

extern "C" const char* WiiUHomeDir(void) {
#if defined(__WIIU__)
    static const char* const home = [] {
        if (!IsDir(Home)) {
            // each folder below the SD root ("fs:/vol/external01/" itself can't be created)
            const std::string home_dir = Home;
            for (auto slash = home_dir.find('/', std::strlen(SdRoot)); slash != std::string::npos;
                 slash = home_dir.find('/', slash + 1))
                mkdir(home_dir.substr(0, slash).c_str(), 0777);
        }
        // the game picker's folder, so users only drop their games in (no-op when it exists)
        mkdir((std::string(Home) + "games").c_str(), 0777);
        return Home;
    }();
    return home;
#else
    return "./";
#endif
}

namespace Common {

std::string WiiUSdPath(const std::string& path) {
    if (path.empty() || path.rfind("fs:/", 0) == 0)
        return path;
    const std::string p = AZAHAR_WIIU_DATA_REL;
    if (path.rfind(p, 0) == 0)
        return WiiUHome() + path.substr(p.size());
    return SdRoot + path;
}

} // namespace Common
