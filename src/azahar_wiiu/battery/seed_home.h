// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// seedhome: a battery run starts from a copy of the app folder's user data (saves, NAND, system
// data) instead of an empty folder. Plain POSIX calls only (no FileUtil, no logging), host-tested
// (wiiu/tests/host/app/battery_seed_test.cpp). The source is only read, never written.

#include <string>
#include "common/common_types.h"

namespace Battery::SeedHome {

// The folders under the user path the core reads (FileUtil: SDMC_DIR, NAND_DIR, SYSDATA_DIR).
// The GX2 shader cache is not here: it stays in the app folder in battery runs too
// (Session::LoadGame, AppStorage::HomePath("shadercache")).
inline constexpr const char* kDirs[] = {"sdmc", "nand", "sysdata"};

struct Stats {
    u64 bytes = 0;
    u32 files = 0;
    u32 dirs = 0;    // directories made in the destination
    u32 skipped = 0; // source folders that don't exist
    std::string error; // first failure: "<what> <path>"
};

// Copies the directory `src` into `dst` (made if missing; files already there are overwritten).
// A missing `src` is skipped (true, stats.skipped + 1). False on the first error (stats.error).
// Refuses a `dst` inside `src`. Paths without a trailing '/'.
bool CopyTree(const std::string& src, const std::string& dst, Stats& stats);

// Each of kDirs from `home` into `run_dir` (both end in '/')
bool Seed(const std::string& home, const std::string& run_dir, Stats& stats);

} // namespace Battery::SeedHome
