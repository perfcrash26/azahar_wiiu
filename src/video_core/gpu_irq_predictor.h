// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// predictirq (default on with the GPU thread): the interrupts a queued GSP command will raise,
// worked out on the emulation thread when it is queued, so the emulation thread need not wait
// for the GPU thread before delivering them (GpuThread::SetPredict). Mirrors
// PicaCore::ProcessCmdList's command counting, register writes and IRQ/draw/jump handling, and
// the GPU's fill/transfer/DMA delays. The GPU thread checks every prediction against what it
// raises (GpuThread::MismatchCount), so a drift from PicaCore shows up as MISMATCH lines.

#pragma once

#include <utility>
#include <vector>
#include "common/common_types.h"
#include "core/hle/service/gsp/gsp_command.h"
#include "core/hle/service/gsp/gsp_interrupt.h"
#include "video_core/pica/pica_core.h"

namespace Memory {
class MemorySystem;
}

namespace VideoCore {

class GPU;

/// predzero (default 1 since console p43): dcbz the fresh list copy's cache lines before filling them, so the stores
/// don't first read each line from memory (p42: the copy is ~75% of Predict on the console)
inline bool g_pred_zero = false;
/// predsplit=1 (with meas=1): the list read pass timed apart from the copy (R3 ceiling)
extern bool g_pred_split;

class IrqPredictor {
public:
    /// Posts the interrupts `command` will raise (GpuThread::PostPredicted). False when it can't
    /// tell: the command must then be queued as unpredicted.
    bool Predict(const Service::GSP::Command& command, GPU& gpu, Pica::PicaCore& pica,
                 Memory::MemorySystem& memory);

    /// Resync from the PicaCore before the next prediction (start, state load, direct GPU
    /// register writes)
    void MarkStale() {
        stale = true;
    }

    /// The submitted list's words (host order) and the lists it jumps to, as read when queued:
    /// the GPU thread runs these instead of guest memory the game may have rewritten since
    PAddr first_addr = 0;
    std::vector<u32> first_list;
    std::vector<std::pair<PAddr, std::vector<u32>>> sub_lists;

private:
    void WalkList(Memory::MemorySystem& memory, PAddr list, u32 size);

    bool stale = true;
    Pica::PicaCore::Regs all{};   // the GPU registers as the GPU thread will see them
    Pica::DelayGenerator delay{}; // the PICA's delay generator
    std::vector<std::pair<Service::GSP::InterruptId, u64>> out;
    std::vector<u64> info; // per P3D in out: commands << 32 | triangles (MISMATCH lines)
    bool failed = false;   // something it can't follow: this command goes unpredicted
};

} // namespace VideoCore
