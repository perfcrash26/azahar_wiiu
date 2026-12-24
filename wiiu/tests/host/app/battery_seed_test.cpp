// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// azahar_wiiu/battery/seed_home.h: the seedhome copy (app folder user data -> battery run folder).
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <catch2/catch_test_macros.hpp>
#include <stdlib.h>
#include "azahar_wiiu/battery/seed_home.h"

namespace fs = std::filesystem;
using namespace Battery::SeedHome;

namespace {
struct TempDir {
    std::string path;
    TempDir() {
        std::string tmpl = (fs::temp_directory_path() / "seedhome-XXXXXX").string();
        path = mkdtemp(tmpl.data());
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void Write(const std::string& path, const std::string& text) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

std::string Read(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// relative path -> contents ("<dir>" for directories) plus mtime: everything a copy could change
std::map<std::string, std::string> Snapshot(const std::string& root) {
    std::map<std::string, std::string> out;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        const std::string rel = fs::relative(e.path(), root).string();
        const auto t = fs::last_write_time(e.path()).time_since_epoch().count();
        out[rel] = (e.is_directory() ? std::string("<dir>") : Read(e.path().string())) + "@" +
                   std::to_string(t);
    }
    return out;
}

// A home folder like the console's: nested title folders, an empty folder, a binary file
void MakeHome(const std::string& home) {
    Write(home + "/sdmc/Nintendo 3DS/id0/id1/title/00040000/00055f00/data/00000001/save.bin",
          "save-luigi");
    Write(home + "/sdmc/Nintendo 3DS/id0/id1/title/00040000/0011c400/data/00000001/system.dat",
          "save-mhgen");
    fs::create_directories(home + "/sdmc/Nintendo 3DS/id0/id1/extdata/empty");
    std::string big(600 * 1024 + 7, '\0'); // more than one copy buffer, with zero bytes
    for (std::size_t i = 0; i < big.size(); i++)
        big[i] = static_cast<char>(i * 31 + 7);
    Write(home + "/nand/data/sysdata.bin", big);
    Write(home + "/sysdata/aes_keys.txt", "keys");
    Write(home + "/shadercache/0004000000055F00.bin", "not copied");
    Write(home + "/battery/bc8/x/marker", "not copied");
}
} // namespace

TEST_CASE("seedhome: nested and empty folders, every byte", "[app][battery]") {
    TempDir t;
    const std::string home = t.path + "/home/", run = t.path + "/run/";
    MakeHome(t.path + "/home");
    fs::create_directories(run);
    Stats s;
    REQUIRE(Seed(home, run, s));
    CHECK(s.error.empty());
    CHECK(s.skipped == 0);
    CHECK(s.files == 4);
    CHECK(s.bytes == 10 + 10 + (600 * 1024 + 7) + 4);
    CHECK(Read(run + "sdmc/Nintendo 3DS/id0/id1/title/00040000/00055f00/data/00000001/save.bin") ==
          "save-luigi");
    CHECK(Read(run + "nand/data/sysdata.bin") == Read(home + "nand/data/sysdata.bin"));
    CHECK(Read(run + "sysdata/aes_keys.txt") == "keys");
    CHECK(fs::is_directory(run + "sdmc/Nintendo 3DS/id0/id1/extdata/empty"));
    CHECK(fs::is_empty(run + "sdmc/Nintendo 3DS/id0/id1/extdata/empty"));
    // only the core's folders: not the shader cache, not the battery state
    CHECK_FALSE(fs::exists(run + "shadercache"));
    CHECK_FALSE(fs::exists(run + "battery"));
}

TEST_CASE("seedhome: missing source folders are skipped", "[app][battery]") {
    TempDir t;
    const std::string home = t.path + "/home/", run = t.path + "/run/";
    Write(home + "sysdata/only.txt", "x");
    fs::create_directories(run);
    Stats s;
    REQUIRE(Seed(home, run, s));
    CHECK(s.skipped == 2);
    CHECK(s.files == 1);
    CHECK_FALSE(fs::exists(run + "sdmc"));
    CHECK_FALSE(fs::exists(run + "nand"));
    CHECK(Read(run + "sysdata/only.txt") == "x");

    Stats none;
    REQUIRE(CopyTree(t.path + "/nowhere", t.path + "/dst", none));
    CHECK(none.skipped == 1);
    CHECK(none.files == 0);
    CHECK_FALSE(fs::exists(t.path + "/dst"));
}

TEST_CASE("seedhome: destination already there (fresh run folder, or fresh=0)", "[app][battery]") {
    TempDir t;
    const std::string home = t.path + "/home/", run = t.path + "/run/";
    MakeHome(t.path + "/home");
    // the run folder exists (MakeRunDir), with an old copy of one file and an extra one
    Write(run + "sysdata/aes_keys.txt", "old keys, longer than the new ones");
    Write(run + "sdmc/extra.txt", "kept");
    Stats s;
    REQUIRE(Seed(home, run, s));
    CHECK(Read(run + "sysdata/aes_keys.txt") == "keys"); // overwritten, truncated
    CHECK(Read(run + "sdmc/extra.txt") == "kept");
    // a second seed over the first: same result
    Stats again;
    REQUIRE(Seed(home, run, again));
    CHECK(again.files == s.files);
    CHECK(again.bytes == s.bytes);
    CHECK(again.dirs == 0);
}

TEST_CASE("seedhome: the source is never changed", "[app][battery]") {
    TempDir t;
    const std::string home = t.path + "/home/", run = t.path + "/run/";
    MakeHome(t.path + "/home");
    fs::create_directories(run);
    const auto before = Snapshot(t.path + "/home");
    Stats s;
    REQUIRE(Seed(home, run, s));
    CHECK(Snapshot(t.path + "/home") == before);
}

TEST_CASE("seedhome: errors stop the copy with a reason", "[app][battery]") {
    TempDir t;
    MakeHome(t.path + "/home");
    // destination inside the source
    Stats inside;
    CHECK_FALSE(CopyTree(t.path + "/home/sdmc", t.path + "/home/sdmc/copy", inside));
    CHECK(inside.error.rfind("destination inside source", 0) == 0);
    CHECK_FALSE(fs::exists(t.path + "/home/sdmc/copy"));
    // a file where a destination folder must go
    Write(t.path + "/run/nand", "a file");
    Stats blocked;
    CHECK_FALSE(Seed(t.path + "/home/", t.path + "/run/", blocked));
    CHECK(blocked.error.rfind("mkdir ", 0) == 0);
}
