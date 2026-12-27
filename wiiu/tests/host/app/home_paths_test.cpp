// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// common/wiiu/home.h: the SD folders of the release zip layout (tile in wiiu/apps/<owner>_<app>/, data in
// wiiu/<owner>/<app>/, owner spelled as on GitHub) and how setting-file paths map onto them.
#include <string>
#include <catch2/catch_test_macros.hpp>
#include "common/wiiu/home.h"

TEST_CASE("home: the owner's folders", "[app][paths]") {
    CHECK(std::string(AZAHAR_WIIU_OWNER) == "perfcrash26");
    CHECK(std::string(AZAHAR_WIIU_DATA_REL) == "wiiu/perfcrash26/azahar/");
    CHECK(std::string(AZAHAR_WIIU_APPS_REL) == "wiiu/apps/perfcrash26_azahar/");
    CHECK(std::string(AZAHAR_WIIU_HOME) == "fs:/vol/external01/wiiu/perfcrash26/azahar/");
    CHECK(std::string(AZAHAR_WIIU_HOME_SD) == "sd:/wiiu/perfcrash26/azahar/");
}

TEST_CASE("home: setting-file paths", "[app][paths]") {
    // off the console the data folder is "./"
    CHECK(std::string(WiiUHomeDir()) == "./");
    CHECK(Common::WiiUHome("states") == "./states");
    CHECK(Common::WiiUSdPath("wiiu/perfcrash26/azahar/games/nsmb2.cci") == "./games/nsmb2.cci");
    CHECK(Common::WiiUSdPath("fs:/vol/external01/x.cci") == "fs:/vol/external01/x.cci");
    CHECK(Common::WiiUSdPath("") == "");
    // the Exp6-and-older folder is an ordinary SD path now, not the data folder
    CHECK(Common::WiiUSdPath("wiiu/azahar/games/nsmb2.cci") == "fs:/vol/external01/wiiu/azahar/games/nsmb2.cci");
    CHECK(Common::WiiUSdPath("roms/a.cci") == "fs:/vol/external01/roms/a.cci");
}
