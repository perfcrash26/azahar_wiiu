// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Diagnostic logs and measurements of the GPU front end (gpu.cpp): P3CALLS (calls into the GPU
// per vblank window), xferlog / wipelog (XFER lines), FBINFO / FBREG (screen setups), and the
// meas=1 GSP command costs (gpu.exec services, LISTMEMO, LISTCHANGE). Off unless their keys are set;
// none of them changes emulation.

#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <vector>
#include "common/common_types.h"
#include "core/hle/service/gsp/gsp_command.h"

namespace Memory {
class MemorySystem;
}
namespace Pica {
struct MemoryFillConfig;
struct DisplayTransferConfig;
} // namespace Pica
namespace Service::GSP {
struct FrameBufferInfo;
}

namespace VideoCore {

/// P3 sizing: CPU-side calls into the GPU per vblank window (logged every 300 vblanks):
/// 0 memory flush, 1 invalidate, 2 flush+invalidate, 3 Execute, 4 WriteReg, 5 ReadReg,
/// 6 buffer swap/colour fill, 7 command lists
extern std::atomic<u32> p3_calls[8]; // updated on the emulation and GPU threads

/// xferlog: XFER lines for fills/transfers/copies between these vblanks
extern u32 g_xfer_first, g_xfer_last;
/// wipelog=1 (with xferlog's window): WIPE lines for draws, cache quads, uploads and downloads
extern bool g_wipe_log;
bool WipeLogActive();
u32 XferVblank();

namespace GpuDiag {

/// At the start of each vblank (emulation thread): the xferlog window's count
void VBlankBegin();
/// At its end: the P3CALLS line every 300 vblanks; true then (the caller adds its own lines)
bool VBlankEnd();

/// XFER lines (xferlog window)
void XferFill(const Pica::MemoryFillConfig& config, bool hw);
void XferTextureCopy(const Pica::DisplayTransferConfig& config, bool hw);
void XferDisplay(const Pica::DisplayTransferConfig& config, bool hw);

/// FBINFO: once per distinct screen setup a game asks for (the 180-pixel-stride RGBA8 question)
void FbInfo(u32 screen_id, const Service::GSP::FrameBufferInfo& info, PAddr left);
/// FBREG: direct writes to a screen's format / stride / address registers (GPU register index)
void FbReg(u32 index, u32 data);

/// meas=1: a GSP command's handoff phases (gpudata D13: mark, predict, push, by command kind) and,
/// for command lists, LISTMEMO (is the list the same as the last one at its address)
class ExecMeas {
public:
    ExecMeas(const Service::GSP::Command& command, Memory::MemorySystem& memory,
             const std::function<PAddr(VAddr)>& to_physical);
    /// The phase just finished: 0 mark, 1 predict, 2 push
    void Lap(u32 phase);
    /// Restarts the phase clock (time spent on checks is not counted)
    void Restart();
    /// Synchronous predictions: the list's mark + predict cost (LISTMEMO line every 600 lists)
    void ListDone();

private:
    using Clock = std::chrono::steady_clock;
    const Service::GSP::Command& command;
    Clock::time_point t0{}, lm0{};
    bool list_meas = false, list_same = false;
    u32 list_bytes = 0;
};

/// meas=1, GPU thread: did the game rewrite a predicted list between its submit and its run
/// (LISTCHANGE line every 600 lists)
void ListChanged(Memory::MemorySystem& memory, PAddr addr, const std::vector<u32>& words);

} // namespace GpuDiag
} // namespace VideoCore
