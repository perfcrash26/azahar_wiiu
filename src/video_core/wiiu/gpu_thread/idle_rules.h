// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// homeidle: HOME / POWER are answered without a new frame when a game has stopped drawing. The app
// waits for the GX2 thread to release the foreground in HomeWaitMs steps; after a second without a
// frame it asks the GPU thread to run its idle hook (ProcessMessages) once its queue is empty.
// Pure rules, host unit test wiiu/tests/host/gpu/idle_rules_test.cpp.
#pragma once

#include "common/common_types.h"

namespace VideoCore::IdleRules {

constexpr u32 HomeWaitMs = 100;     // one HomeRelease wait
constexpr u32 PollAfterTries = 10;  // 1 s without a frame: a hung game, or a long load

/// After the tries-th HomeRelease wait without an answer (tries from 1): ask for an idle poll now
constexpr bool PollDue(u32 tries) {
    return tries % PollAfterTries == 0;
}

/// GPU thread woken: run the idle hook (and clear the request) when a poll was asked for and there is
/// no work; with work queued the request stays until the queue is empty
constexpr bool RunsIdleHook(bool queue_empty, bool idle_poll) {
    return queue_empty && idle_poll;
}

} // namespace VideoCore::IdleRules
