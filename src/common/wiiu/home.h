// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Where the app's files are on the SD card: the one place that names them. Release zips follow one layout for all of
// the owner's Wii U builds: the tile in wiiu/apps/<owner>_<app>/, the data in wiiu/<owner>/<app>/. The owner comes
// from the build (AZAHAR_GH_OWNER: -DGH_OWNER, else git config gh.owner, else "githubdev";
// CMakeModules/GhOwner.cmake; a release: the publishing GitHub account). The scripts read the app name here.
#ifndef AZAHAR_GH_OWNER
#error "AZAHAR_GH_OWNER is set by CMake (CMakeModules/GhOwner.cmake)"
#endif
#define AZAHAR_WIIU_APP "azahar"

/// The data folder relative to the SD root: "wiiu/<owner>/azahar/"
#define AZAHAR_WIIU_DATA_REL "wiiu/" AZAHAR_GH_OWNER "/" AZAHAR_WIIU_APP "/"
/// The tile folder relative to the SD root: "wiiu/apps/<owner>_azahar/"
#define AZAHAR_WIIU_APPS_REL "wiiu/apps/" AZAHAR_GH_OWNER "_" AZAHAR_WIIU_APP "/"
/// The data folder as Cafe OS's file functions open it, and as the user sees it (on-screen messages)
#define AZAHAR_WIIU_HOME "fs:/vol/external01/" AZAHAR_WIIU_DATA_REL
#define AZAHAR_WIIU_HOME_SD "sd:/" AZAHAR_WIIU_DATA_REL

#ifdef __cplusplus
extern "C" {
#endif

/// The app's data folder, with a trailing slash: AZAHAR_WIIU_HOME (created when missing; the folders of Exp6 and
/// older are not read). Elsewhere: "./".
const char* WiiUHomeDir(void);

#ifdef __cplusplus
}

#include <string>

namespace Common {

/// A file or folder in the app's data folder
inline std::string WiiUHome(const char* sub = "") {
    return std::string(WiiUHomeDir()) + sub;
}

/// Creates the data folder `home` (a path with a trailing slash that starts with `root`, the SD root: only the
/// folders below it are made) and its games/ folder; folders that exist are left as they are. True when
/// home + "games" is a folder afterwards. WiiUHomeDir calls it once on the console.
bool EnsureDataDirs(const std::string& root, const std::string& home);

/// A path from a setting file: absolute ("fs:/...") as is, else relative to the SD root
/// (AZAHAR_WIIU_DATA_REL "..." goes to the data folder).
std::string WiiUSdPath(const std::string& path);

} // namespace Common
#endif
