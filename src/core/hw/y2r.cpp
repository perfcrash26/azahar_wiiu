// Copyright 2015 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstring>
#include "common/logging/log.h"
#include "common/microprofile.h"
#include "core/hle/service/cam/y2r_u.h"
#include "core/hw/y2r.h"
#include "core/hw/y2r_fast.h"
#include "core/hw/y2r_ref.h"
#include "core/hw/y2r_prof.h"
#if defined(__WIIU__) && !defined(CITRA_WIIU_RELEASE)
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include "common/wiiu/op_prof.h"
#include "common/wiiu/perf.h"
#endif
#include "core/memory.h"

namespace HW::Y2R {

bool g_fast = true; // key y2rfast (default on)

MICROPROFILE_DEFINE(Y2R_PerformConversion, "Y2R", "PerformConversion", MP_RGB(185, 66, 245));

namespace {

Fast::Scratch g_scratch;

#ifndef CITRA_WIIU_RELEASE
// diag builds, key on: one Y2RFAST line per new configuration (first 16), so a kit shows which path a game takes
void LogConfig(const Service::Y2R::ConversionConfiguration& c, Fast::Path why) {
    static Service::Y2R::ConversionConfiguration last{};
    static bool any = false;
    static int lines = 0;
    if (lines >= 16 || (any && std::memcmp(&c.input_format, &last.input_format, 8) == 0 &&
                        c.coefficients == last.coefficients && c.src_Y.transfer_unit == last.src_Y.transfer_unit &&
                        c.src_Y.gap == last.src_Y.gap && c.dst.transfer_unit == last.dst.transfer_unit &&
                        c.dst.gap == last.dst.gap && c.src_YUYV.transfer_unit == last.src_YUYV.transfer_unit))
        return;
    any = true;
    last = c;
    ++lines;
    LOG_INFO(Service_Y2R,
             "Y2RFAST {} in={} out={} rot={} blk={} {}x{} coef={},{},{},{},{},{},{},{} srcY {}/{} srcU {}/{} "
             "yuyv {}/{} dst {}/{} alpha={}",
             Fast::PathName(why), static_cast<int>(c.input_format), static_cast<int>(c.output_format),
             static_cast<int>(c.rotation), static_cast<int>(c.block_alignment), c.input_line_width,
             c.input_lines, c.coefficients[0], c.coefficients[1], c.coefficients[2], c.coefficients[3],
             c.coefficients[4], c.coefficients[5], c.coefficients[6], c.coefficients[7], c.src_Y.transfer_unit,
             c.src_Y.gap, c.src_U.transfer_unit, c.src_U.gap, c.src_YUYV.transfer_unit, c.src_YUYV.gap,
             c.dst.transfer_unit, c.dst.gap, c.alpha);
}

#endif
} // namespace

#if defined(__WIIU__) && !defined(CITRA_WIIU_RELEASE)
// fbprof (core/hw/y2r_prof.h): the table, its hooks into the fast path, a window logged after each PERF report
namespace Prof {

bool g_on = false;

namespace {
const void* owner = nullptr;
OpProf::Table<kOps> table{(1u << static_cast<unsigned>(Op::Ipc)) | (1u << static_cast<unsigned>(Op::Signal))};
constexpr const char* kNames[kOps] = {"ipc",     "signal", "start", "flush", "call",   "ref",    "plan",   "gather",
                                      "kernel",  "kernel_s", "hot", "send",  "direct", "staged", "refused"};
static_assert(kNames[kOps - 1] != nullptr, "an operation without a name");
constexpr OpProf::Unit KB{"KB"};
constexpr OpProf::Unit kUnits[kOps] = {{}, {}, {}, {}, {}, {}, {}, KB, KB, KB, KB, KB, KB, KB, {}};
std::uint32_t epoch = 0, frames_mark = 0;

void Poll() {
    const std::uint32_t e = WiiUPerf::ReportEpoch();
    if (e == epoch)
        return;
    epoch = e;
    const std::uint32_t done = WiiUPerf::FramesDone();
    const std::uint32_t frames = done - frames_mark;
    frames_mark = done;
    const double ticks_per_ms = static_cast<double>(OSMicrosecondsToTicks(1000000)) / 1000.0;
    for (const auto& line : table.Lines("Y2RPROF", kNames, kUnits, frames, ticks_per_ms))
        LOG_INFO(Service_Y2R, "{}", line);
    table.Reset();
}

void HookEnter(Fast::Phase phase) {
    table.Enter(kFirstPhase + static_cast<unsigned>(phase), WiiUPerf::Now());
}
void HookExit(std::uint64_t bytes) {
    table.AddBytes(bytes);
    table.Exit(WiiUPerf::Now());
}
void HookNote(Fast::Phase phase, std::uint64_t bytes) {
    table.Note(kFirstPhase + static_cast<unsigned>(phase), bytes);
}
const Fast::Hooks kHooks{HookEnter, HookExit, HookNote, 8};
} // namespace

bool Live() {
    const void* self = OSGetCurrentThread();
    if (!owner) {
        owner = self;
        epoch = WiiUPerf::ReportEpoch();
        frames_mark = WiiUPerf::FramesDone();
        LOG_INFO(Service_Y2R, "Y2RPROF on (emulation thread): lines after each PERF report");
    }
    return self == owner;
}

void Enter(Op op) {
    if (table.Depth() == 0)
        Poll();
    table.Enter(static_cast<unsigned>(op), WiiUPerf::Now());
}

void Exit(std::uint64_t bytes) {
    table.AddBytes(bytes);
    table.Exit(WiiUPerf::Now());
}

void NoteRefused() {
    if (g_on && Live())
        table.Note(static_cast<unsigned>(Op::Refused));
}

} // namespace Prof
#endif

/**
 * Performs a Y2R colorspace conversion: the reference (y2r_ref.h: upstream's converter, with its notes on the
 * hardware) or, with the y2rfast key, the bit-exact fast path (y2r_fast.h) for the configurations it accepts.
 */
void PerformConversion(Memory::MemorySystem& memory, Service::Y2R::ConversionConfiguration cvt) {
    MICROPROFILE_SCOPE(Y2R_PerformConversion);
    Prof::Scope prof(Prof::Op::Call);
    if (g_fast) {
        Fast::Path why;
#if defined(__WIIU__) && !defined(CITRA_WIIU_RELEASE)
        g_scratch.hooks = Prof::g_on && Prof::Live() ? &Prof::kHooks : nullptr;
#endif
        const bool done = Fast::Convert(memory, cvt, g_scratch, &why);
#if defined(__WIIU__) && !defined(CITRA_WIIU_RELEASE)
        if (!done && Prof::g_on)
            Prof::NoteRefused();
#endif
#ifndef CITRA_WIIU_RELEASE // diag builds only (release builds log nothing)
        LogConfig(cvt, why);
#endif
        if (done)
            return;
    }
    Prof::Scope ref_prof(Prof::Op::Ref);
    Ref::PerformConversion(memory, cvt);
}

} // namespace HW::Y2R
