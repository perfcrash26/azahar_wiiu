// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <sys/stat.h>
#include "common/wiiu_home.h"

namespace {
constexpr const char* SdRoot = "fs:/vol/external01/";
constexpr const char* NewHome = "fs:/vol/external01/wiiu/azahar/";
constexpr const char* OldHome = "fs:/vol/external01/wiiu/citra/";

bool IsDir(std::string path) {
    path.pop_back(); // no trailing slash for stat
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
} // namespace

extern "C" const char* WiiUHomeDir(void) {
#if defined(__WIIU__)
    static const char* const home = [] {
        if (IsDir(NewHome))
            return NewHome;
        if (IsDir(OldHome))
            return OldHome;
        mkdir("fs:/vol/external01/wiiu", 0777);
        mkdir("fs:/vol/external01/wiiu/azahar", 0777);
        return NewHome;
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
    for (const char* prefix : {"wiiu/azahar/", "wiiu/citra/"}) {
        const std::string p = prefix;
        if (path.rfind(p, 0) == 0)
            return WiiUHome() + path.substr(p.size());
    }
    return SdRoot + path;
}

} // namespace Common
