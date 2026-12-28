// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// azahar_wiiu/input/save_hotkey.h: the save-state hotkey. The GamePad TV button saves on one press, even
// one reported for a single poll; the left stick click saves when held ~1 s; never two saves for one press.
#include <catch2/catch_test_macros.hpp>
#include "azahar_wiiu/input/save_hotkey.h"

using InputWiiU::PressLatch;
using InputWiiU::SaveHotkey;

TEST_CASE("save hotkey: a single-poll TV pulse is latched", "[app][hotkey]") {
    PressLatch tv;
    tv.Poll(false);
    tv.Poll(true); // the console reports TV for one poll only
    tv.Poll(false);
    tv.Poll(false);
    CHECK(tv.Take());
    CHECK_FALSE(tv.Take());
}

TEST_CASE("save hotkey: a held TV press is one press", "[app][hotkey]") {
    PressLatch tv;
    tv.Poll(true);
    CHECK(tv.Take());
    for (int i = 0; i < 300; ++i)
        tv.Poll(true);
    CHECK_FALSE(tv.Take());
    tv.Poll(false);
    tv.Poll(true); // released and pressed again
    CHECK(tv.Take());
}

TEST_CASE("save hotkey: TV saves at once, once", "[app][hotkey]") {
    SaveHotkey hk;
    PressLatch tv;
    int saves = 0;
    for (int frame = 0; frame < 120; ++frame) {
        tv.Poll(frame >= 10 && frame < 70); // held ~1 s
        saves += hk.Frame(false, tv.Take());
        if (frame == 10)
            CHECK(saves == 1);
    }
    CHECK(saves == 1);
}

TEST_CASE("save hotkey: the left stick saves after ~1 s held", "[app][hotkey]") {
    SaveHotkey hk;
    for (u32 f = 1; f < SaveHotkey::HoldFrames; ++f)
        CHECK_FALSE(hk.Frame(true, false));
    CHECK(hk.Frame(true, false)); // frame 60
    int more = 0;
    for (int f = 0; f < 600; ++f) // kept held: no second save
        more += hk.Frame(true, false);
    CHECK(more == 0);
    CHECK_FALSE(hk.Frame(false, false)); // released and held again: saves again
    for (u32 f = 1; f < SaveHotkey::HoldFrames; ++f)
        CHECK_FALSE(hk.Frame(true, false));
    CHECK(hk.Frame(true, false));
}

TEST_CASE("save hotkey: a short left stick click does not save", "[app][hotkey]") {
    SaveHotkey hk;
    int saves = 0;
    for (int i = 0; i < 10; ++i) {
        for (int f = 0; f < 30; ++f)
            saves += hk.Frame(true, false);
        saves += hk.Frame(false, false);
    }
    CHECK(saves == 0);
}
