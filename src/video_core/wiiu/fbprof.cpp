// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// fbprof glue (Wii U diag builds): one OpProf table for the GPU thread, logged as FBPROF lines once per PERF window.

#include "video_core/wiiu/fbprof.h"

#if defined(__WIIU__) && !defined(CITRA_WIIU_RELEASE)

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include "common/logging/log.h"
#include "common/wiiu/op_prof.h"
#include "common/wiiu/perf.h"

namespace FbProf {

bool g_on = false;
const void* g_owner = nullptr;
std::uint32_t g_queued = 0;

namespace {

constexpr std::uint64_t kContextMask = (std::uint64_t{1} << kContexts) - 1;
OpProf::Table<kOps> table{kContextMask};

constexpr OpProf::Unit KB{"KB"};
constexpr OpProf::Unit kUnits[kOps] = {
    // contexts: dxfer / tcopy / mfill / flush / inval carry the guest bytes
    {}, {}, KB, KB, KB, KB, KB, {}, {},
    // memohit find create recycle register copy clear blit reinterp ctxswitch
    {}, {"v"}, KB, {}, {}, KB, KB, KB, KB, {},
    // download encode filldl upload decode gpudecode texwrite memset cpuflush release
    KB, KB, KB, KB, KB, KB, KB, KB, KB, {},
    // waits: draws queued before the wait
    {"q"}, {"q"}, {"q"}, {"q"}, {"q"}, {"q"}, {"q"}};

std::uint32_t epoch = 0, frames_mark = 0;
std::uint64_t foreign = 0;
} // namespace

bool OnOwner() {
    if (OSGetCurrentThread() == g_owner) [[likely]]
        return true;
    foreign++;
    return false;
}

void Enter(Op op, std::uint64_t bytes) {
    table.Enter(static_cast<unsigned>(op), WiiUPerf::Now(), bytes);
}

void Exit() {
    table.Exit(WiiUPerf::Now());
}

void AddBytes(std::uint64_t bytes) {
    table.AddBytes(bytes);
}

void Note(Op op, std::uint64_t bytes) {
    if (g_on && OnOwner())
        table.Note(static_cast<unsigned>(op), bytes);
}

void FrameTick() {
    if (!g_on)
        return;
    if (!g_owner) {
        g_owner = OSGetCurrentThread();
        epoch = WiiUPerf::ReportEpoch();
        frames_mark = WiiUPerf::FramesDone();
        LOG_INFO(Render, "FBPROF on (GPU thread): lines after each PERF report");
        return;
    }
    if (OSGetCurrentThread() != g_owner || table.Depth() != 0)
        return;
    const std::uint32_t e = WiiUPerf::ReportEpoch();
    if (e == epoch)
        return;
    epoch = e;
    const std::uint32_t done = WiiUPerf::FramesDone();
    const std::uint32_t frames = done - frames_mark;
    frames_mark = done;
    const double ticks_per_ms = static_cast<double>(OSMicrosecondsToTicks(1000000)) / 1000.0;
    for (const auto& line : table.Lines("FBPROF", kNames, kUnits, frames, ticks_per_ms))
        LOG_INFO(Render, "{}", line);
    if (foreign)
        LOG_INFO(Render, "FBPROF other-thread scopes skipped={}", foreign);
    table.Reset();
    foreign = 0;
}

} // namespace FbProf

#endif
