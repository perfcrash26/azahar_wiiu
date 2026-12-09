// Copyright 2017-2025 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <array>
#include <memory>
#include <vector>
#include <boost/serialization/export.hpp>
#include "audio_core/audio_types.h"
#include "audio_core/dsp_interface.h"
#include "common/common_types.h"
#include "core/hle/service/dsp/dsp_dsp.h"
#include "core/memory.h"

namespace Core {
class Timing;
}

namespace Memory {
class MemorySystem;
}

namespace AudioCore {

/// dspasync: each audio frame is computed on core 0 while the emulation thread runs on; any
/// guest access to the DSP shared memory, DSP service call or the next tick waits for it first.
/// Set before the DspHle is created.
extern bool g_dsp_async;
/// dspinline: a frame the core-0 worker hasn't picked up yet runs on the emulation thread at the join
extern bool g_dsp_inline;
/// dspspin: the join spins on a flag instead of sleeping on the condition variable
extern bool g_dsp_spin;
/// dspprio=<n>: the core-0 worker's OS priority (default 15; AX's interrupt thread is 14)
extern int g_dsp_prio;
/// dspearly=N (design B, timing change): post each async DSP frame N% of a frame period before its tick
extern int g_dsp_early;
/// dspdbuf (design D, timing change approved 2026-12-06; with dspasync): the async frame reads a snapshot of
/// its inputs and its results are published at the next tick (one audio frame later), so guest accesses to the
/// DSP shared memory never wait for the worker
extern bool g_dsp_dbuf;
/// Emulation thread: waits for an audio frame in flight (before reading the audio hash)
void DspSync();

class DspHle final : public DspInterface {
public:
    explicit DspHle(Core::System& system);
    explicit DspHle(Core::System& system, Memory::MemorySystem& memory, Core::Timing& timing);
    ~DspHle();

    u16 RecvData(u32 register_number) override;
    bool RecvDataIsReady(u32 register_number) const override;
    void SetSemaphore(u16 semaphore_value) override;
    std::vector<u8> PipeRead(DspPipe pipe_number, std::size_t length) override;
    std::size_t GetPipeReadableSize(DspPipe pipe_number) const override;
    void PipeWrite(DspPipe pipe_number, std::span<const u8> buffer) override;

    void SetInterruptHandler(
        std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> handler) override;

    void LoadComponent(std::span<const u8> buffer) override;
    void UnloadComponent() override;

    struct Impl;

private:
    friend struct Impl;
    std::unique_ptr<Impl> impl;

    template <class Archive>
    void serialize(Archive& ar, const unsigned int);
    friend class boost::serialization::access;
};

} // namespace AudioCore
