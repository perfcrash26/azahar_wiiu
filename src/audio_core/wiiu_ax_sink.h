// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <memory>
#include <string_view>
#include "audio_core/sink.h"

namespace AudioCore {

/// Wii U audio straight through AX (the SDL-free frontend): two looping voices (left, right)
/// on a ring the sink keeps a few tens of milliseconds ahead of playback
/// axcore=<0|1|2>: the core AX (and its interrupt-service thread) runs on
extern int g_ax_core;

class WiiUAXSink final : public Sink {
public:
    explicit WiiUAXSink(std::string_view device_id);
    ~WiiUAXSink() override;

    unsigned int GetNativeSampleRate() const override;
    void SetCallback(std::function<void(s16*, std::size_t)> cb) override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl;
};

} // namespace AudioCore
