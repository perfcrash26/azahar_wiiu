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

#include <atomic>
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
namespace GpuThread {
struct PredSlot;
}

/// predzero (default 1 since console p43): dcbz the fresh list copy's cache lines before filling them, so the stores
/// don't first read each line from memory (p42: the copy is ~75% of Predict on the console)
inline bool g_pred_zero = false;
/// predsplit=1 (with meas=1): the list read pass timed apart from the copy (R3 ceiling)
extern bool g_pred_split;
/// list-walk bound hits (a walk past MaxLists lists / MaxWords words fails; see WalkList)
extern std::atomic<u32> g_pred_bound_hits;
/// listfold=1 (N3, pa29): the predictor marks render-target pages (GPU write map) during its walk of a
/// submitted list, so the separate ScanCommandList pass runs only when prediction fails
inline bool g_list_fold = false;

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

    /// predasync: the worker predicts into this item's slot (its seq; vtxguard ranges, copies and
    /// draw count go there; a resync waits for the items before it without acking)
    GpuThread::PredSlot* slot = nullptr;

    /// predasyncchk: a side-effect-free copy that starts the next prediction from the same state
    /// (resyncs this one first when stale, as Predict would)
    IrqPredictor DryCopy(Pica::PicaCore& pica);
    /// Dry walk only: hashes of what the walk read (list + sub-list words; index + vertex bytes)
    u64 hash_list = 0, hash_data = 0;
    bool Failed() const {
        return failed;
    }
    bool IsStale() const {
        return stale;
    }
    /// predasync=2: lean (emulation thread): walks the guest words in place, no copy, no vtxguard,
    /// no write-map marks; posts the interrupts. quiet (worker): copies, guards, marks, posts
    /// nothing. hashing (predasyncchk): hash_list / hash_data of what the walk read
    bool lean = false, quiet = false, hashing = false;

private:
    class ListWalker; // WalkList's state and steps (irq_predictor.cpp)
    void WalkList(Memory::MemorySystem& memory, PAddr list, u32 size);
    void Resync(Pica::PicaCore& pica);

    bool dry = false; // posts nothing, marks nothing, copies only for its own walk; hashes
    bool stale = true;
    Pica::PicaCore::Regs all{};   // the GPU registers as the GPU thread will see them
    Pica::DelayGenerator delay{}; // the PICA's delay generator
    std::vector<std::pair<Service::GSP::InterruptId, u64>> out;
    std::vector<u64> info; // per P3D in out: commands << 32 | triangles (MISMATCH lines)
    bool failed = false;   // something it can't follow: this command goes unpredicted
    bool waits = false, fcram_write = false; // fcramwait: on for this walk; the command writes open FCRAM
};

} // namespace VideoCore
