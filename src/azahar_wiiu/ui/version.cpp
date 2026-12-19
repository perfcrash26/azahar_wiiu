// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include "azahar_wiiu/ui/ui.h"
#include "common/scm_rev.h"
#include "common/wiiu/perf.h"

#ifndef AZAHAR_WIIU_BASE
#define AZAHAR_WIIU_BASE "dev"
#endif
#ifndef AZAHAR_WIIU_LEVEL
#define AZAHAR_WIIU_LEVEL "dev"
#endif

namespace AzaharUi::Version {

std::string Level() {
    std::string level = AZAHAR_WIIU_LEVEL;
    if (!WiiUPerf::kRelease)
        level += " diag"; // logging and profiling on
    return level;
}

std::string Build() {
    std::string commit = Common::g_scm_rev; // full hash (GIT-COMMIT or git), or UNKNOWN
    if (commit.size() > 9)
        commit = commit.substr(0, 9);
    return std::string("(build ") + Common::g_build_number + ", " + commit + ")";
}

std::string Line() {
    return "Version " AZAHAR_WIIU_BASE "  " + Level() + "  " + Build();
}

} // namespace AzaharUi::Version
