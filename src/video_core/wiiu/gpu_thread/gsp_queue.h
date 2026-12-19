// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// GSP command handoff to the GPU thread (emulation thread side): the write-map marks of each
// command, its interrupt prediction (predictirq, IrqPredictor), and the GPU-thread item that runs
// it. predasync moves the marks and the prediction to a worker on core 0 (bet G); predasyncchk
// checks for guest writes the handoff could miss. GPU::Execute and GPU::WriteReg call in here
// while the GPU thread is on.

#pragma once

#include <functional>
#include "common/common_types.h"
#include "core/hle/service/gsp/gsp_command.h"

namespace Kernel {
class KernelSystem;
class Process;
} // namespace Kernel
namespace Memory {
class MemorySystem;
}
namespace Pica {
class PicaCore;
}

namespace VideoCore {
class GPU;
}

namespace VideoCore::GspQueue {

/// What the handoff needs from the GPU (set once, by its constructor)
struct Binding {
    GPU* gpu = nullptr;
    Pica::PicaCore* pica = nullptr; // the instance command lists run on (the predictor's model)
    Memory::MemorySystem* memory = nullptr;
    Kernel::KernelSystem* kernel = nullptr;
    std::function<PAddr(VAddr)> to_physical;
    /// GPU::ExecuteOn: runs a command (on the GPU thread)
    std::function<void(const Service::GSP::Command&, Kernel::Process&)> execute;
};
void Bind(Binding binding);

/// Emulation thread, GPU thread on: marks, predicts and queues a GSP command
void Submit(const Service::GSP::Command& command);

/// Emulation thread, GPU thread on: a direct GPU register write is about to be queued. Writes that
/// start GPU work the write map can't see turn the map off; the predictor resyncs before the next
/// prediction (such work is not predicted)
void DirectRegWrite(u32 offset, u32 data, bool lcd);

/// The predictor resyncs from the PicaCore before the next prediction (state load, direct writes)
void MarkStale();

/// Stops the predasync worker (GPU teardown)
void Stop();

/// Every 300 vblanks: the PREDASYNC line (with predasync or predasyncchk)
void LogStats();

} // namespace VideoCore::GspQueue
