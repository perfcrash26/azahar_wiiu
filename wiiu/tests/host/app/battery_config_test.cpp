// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// azahar_wiiu/battery/config.h: battery.cfg parsing (globals, run lines, next.txt, flags, frame lists).
#include <catch2/catch_test_macros.hpp>
#include "azahar_wiiu/battery/config.h"

using namespace Battery::Config;

TEST_CASE("battery.cfg: globals, runs, comments and blank lines", "[app][battery]") {
    const File f = Parse("battery=p1   # id\r\n"
                         "\n"
                         "  deterministic = 0\n"
                         "# a comment line\n"
                         "run=hello;app=hello.3dsx;seconds=30;hash=60,120\n"
                         "noequals\n"
                         "run= nsmb2 ;game=wiiu/perfcrash26/azahar/games/nsmb2.cci\n");
    CHECK(f.globals.size() == 2);
    CHECK(f.globals.at("battery") == "p1");
    CHECK(f.globals.at("deterministic") == "0");
    REQUIRE(f.runs.size() == 2);
    CHECK(f.runs[0] == "hello;app=hello.3dsx;seconds=30;hash=60,120");
    CHECK(RunName(f.runs[1]) == "nsmb2");
}

TEST_CASE("battery.cfg: run keys go on top of the globals", "[app][battery]") {
    Keys keys{{"seconds", "10"}, {"fresh", "1"}};
    AddRunKeys("r1; seconds = 30 ;hash=60;bad;fresh=0", keys);
    CHECK(keys.at("seconds") == "30");
    CHECK(keys.at("hash") == "60");
    CHECK(keys.at("fresh") == "0");
    CHECK(keys.count("bad") == 0);
    Keys none;
    AddRunKeys("only-a-name", none);
    CHECK(none.empty());
}

TEST_CASE("battery.cfg: a run by name (reference runner)", "[app][battery]") {
    const std::vector<std::string> runs{"a;x=1", "b", " c ;y=2"};
    CHECK(FindRun(runs, "a") == 0);
    CHECK(FindRun(runs, "b") == 1);
    CHECK(FindRun(runs, "c") == 2);
    CHECK(FindRun(runs, "d") == -1);
}

TEST_CASE("battery: next.txt wraps to the first run", "[app][battery]") {
    CHECK(NextRun("", 3) == 0);
    CHECK(NextRun("2", 3) == 2);
    CHECK(NextRun("3", 3) == 0);
    CHECK(NextRun("-1", 3) == 0);
    CHECK(NextRun("junk", 3) == 0);
}

TEST_CASE("battery: flags and frame lists", "[app][battery]") {
    CHECK(IsOn("1"));
    CHECK(IsOn("yes"));
    CHECK_FALSE(IsOn("0"));
    CHECK_FALSE(IsOn("false"));
    CHECK_FALSE(IsOn("no"));
    CHECK(ParseFrames("60,120,0,-5,x,300") == std::vector<u32>{60, 120, 300});
    CHECK(ParseFrames("").empty());
    CHECK(Trim("  a b \t\r") == "a b");
}
