// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// video_core/wiiu/gpu_thread/idle_rules.h: homeidle, HOME is answered after a second without a frame.
#include <catch2/catch_test_macros.hpp>
#include "video_core/wiiu/gpu_thread/idle_rules.h"

using namespace VideoCore::IdleRules;

TEST_CASE("homeidle: the idle poll is asked for once per second without a frame", "[gpu][homeidle]") {
    CHECK(HomeWaitMs * PollAfterTries == 1000);
    u32 polls = 0, first = 0;
    for (u32 tries = 1; tries <= 35; tries++)
        if (PollDue(tries)) {
            polls++;
            first = first ? first : tries;
        }
    CHECK(first == 10);
    CHECK(polls == 3);
}

TEST_CASE("homeidle: the GPU thread runs the hook only with an empty queue", "[gpu][homeidle]") {
    CHECK(RunsIdleHook(true, true));
    CHECK_FALSE(RunsIdleHook(false, true)); // work first; the request stays
    CHECK_FALSE(RunsIdleHook(true, false));
    CHECK_FALSE(RunsIdleHook(false, false));
}
