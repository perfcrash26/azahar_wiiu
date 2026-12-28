// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// common/wiiu/home.h: the SD folders of the release zip layout (tile in wiiu/apps/<owner>_<app>/, data in
// wiiu/<owner>/<app>/) and how setting-file paths map onto them. Built twice (wiiu/tests/host/CMakeLists.txt):
// owner perfcrash26 in wiiu_host_tests, a fork's owner fork-user_2 in home_owner_tests.
// The data folder and its games/ folder (EnsureDataDirs) in a temporary folder.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <catch2/catch_test_macros.hpp>
#include "common/wiiu/home.h"

#ifdef AZAHAR_HOST_TEST_FORK_OWNER
#define OWNER "fork-user_2"
#else
#define OWNER "perfcrash26"
#endif

TEST_CASE("home: the owner's folders", "[app][paths]") {
    CHECK(std::string(AZAHAR_GH_OWNER) == OWNER);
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

namespace {
bool IsDir(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
} // namespace

TEST_CASE("home: the data and games folders are created", "[app][paths][games]") {
    char tmpl[] = "/tmp/azahar-home-XXXXXX";
    REQUIRE(mkdtemp(tmpl) != nullptr);
    const std::string root = std::string(tmpl) + "/"; // stands in for the SD root (not created by the call)
    const std::string home = root + "wiiu/" OWNER "/azahar/";

    // first start: nothing below the root yet
    CHECK(Common::EnsureDataDirs(root, home));
    CHECK(IsDir(root + "wiiu"));
    CHECK(IsDir(root + "wiiu/" OWNER));
    CHECK(IsDir(home + "games"));

    // later starts: the folders and what the user put in them stay as they are
    const std::string game = home + "games/a.cci";
    std::FILE* f = std::fopen(game.c_str(), "w");
    REQUIRE(f != nullptr);
    std::fputs("x", f);
    std::fclose(f);
    CHECK(Common::EnsureDataDirs(root, home));
    struct stat st;
    CHECK(stat(game.c_str(), &st) == 0);
    CHECK(st.st_size == 1);

    // a data folder without games/ (made by an older build): games/ is added
    const std::string other = root + "wiiu/other/azahar/";
    CHECK(Common::EnsureDataDirs(root, other));
    CHECK(IsDir(other + "games"));
    rmdir((other + "games").c_str());
    CHECK(Common::EnsureDataDirs(root, other));
    CHECK(IsDir(other + "games"));

    std::remove(game.c_str());
    for (const std::string d : {home + "games", home, root + "wiiu/" OWNER, other + "games", other,
                                root + "wiiu/other", root + "wiiu", root})
        rmdir(d.c_str());
}
