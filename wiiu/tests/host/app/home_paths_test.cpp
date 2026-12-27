// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// common/wiiu/home.h: the SD folders of the release zip layout (tile in wiiu/apps/<owner>_<app>/, data in
// wiiu/<owner>/<app>/) and how setting-file paths map onto them. Built twice (wiiu/tests/host/CMakeLists.txt):
// owner perfcrash26 in wiiu_host_tests, a fork's owner fork-user_2 in home_owner_tests.
#include <string>
#include <catch2/catch_test_macros.hpp>
#include "common/wiiu/home.h"

#ifdef AZAHAR_HOST_TEST_FORK_OWNER
#define OWNER "fork-user_2"
#else
#define OWNER "perfcrash26"
#endif

TEST_CASE("home: the owner's folders", "[app][paths]") {
    CHECK(std::string(AZAHAR_WIIU_OWNER) == OWNER);
    CHECK(std::string(AZAHAR_WIIU_DATA_REL) == "wiiu/" OWNER "/azahar/");
    CHECK(std::string(AZAHAR_WIIU_APPS_REL) == "wiiu/apps/" OWNER "_azahar/");
    CHECK(std::string(AZAHAR_WIIU_HOME) == "fs:/vol/external01/wiiu/" OWNER "/azahar/");
    CHECK(std::string(AZAHAR_WIIU_HOME_SD) == "sd:/wiiu/" OWNER "/azahar/");
}

TEST_CASE("home: setting-file paths", "[app][paths]") {
    // off the console the data folder is "./"
    CHECK(std::string(WiiUHomeDir()) == "./");
    CHECK(Common::WiiUHome("states") == "./states");
    CHECK(Common::WiiUSdPath("wiiu/" OWNER "/azahar/games/nsmb2.cci") == "./games/nsmb2.cci");
    CHECK(Common::WiiUSdPath("fs:/vol/external01/x.cci") == "fs:/vol/external01/x.cci");
    CHECK(Common::WiiUSdPath("") == "");
    // the Exp6-and-older folder, and another owner's, are ordinary SD paths, not the data folder
    CHECK(Common::WiiUSdPath("wiiu/azahar/games/nsmb2.cci") == "fs:/vol/external01/wiiu/azahar/games/nsmb2.cci");
    CHECK(Common::WiiUSdPath("wiiu/someone/azahar/x.cci") == "fs:/vol/external01/wiiu/someone/azahar/x.cci");
    CHECK(Common::WiiUSdPath("roms/a.cci") == "fs:/vol/external01/roms/a.cci");
}
