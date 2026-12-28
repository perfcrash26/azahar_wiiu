// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// JIT measurement (diag/): the switches and reports the frontend and dyncom use. Every switch is
// a key that is off by default (set by ApplyKeys); with all of them off no generated code and no
// emulation path changes. Included by arm_jit.h.

#pragma once

#include <string>
#include <unordered_map>
#include "common/common_types.h"

struct ARMul_State;

namespace ArmJitPPC {

/// jitldcount=1: count single loads/stores at run time by base register:
/// [kind * 2 + store], kinds SP, PC, other first use in the region, other reused
constexpr u32 LdStKinds = 8;
extern bool g_ldst_count;
extern u32 g_ldst_runs[LdStKinds];

/// ledger=1: memory slow paths by page type, region and top pages (translate/slow_paths.cpp)
extern bool g_ledger_detail;
extern std::unordered_map<u32, u32> g_slow_pages;

/// jitdup=1: how often guest instructions are compiled into more than one region
extern bool g_jit_dup;
/// dispstat=1: C++ dispatch round trips: why each one did not stay in generated code, what ran in
/// between, their cost, and the guest PCs they land on (DISPSTAT lines per stats window)
extern bool g_dispstat;
void DispStat(u32 pc, u32 reason, bool thumb);
void DispRegionReturn(u64 num_instrs);
void DispRegionEnter(u64 num_instrs);
std::string DispReport();

/// threadtime=1: core-1 time and sync SVCs per guest thread, every 5 s
extern bool g_thread_time;
void ThreadSvc(u32 tid, u32 svc);
extern void (*g_thread_svc_hook)(u32 svc);

/// onepc=1 (implies threadtime=1): hand-backs (JitRunOne / JitRunFast) by guest PC, operation and guest thread,
/// with their time: a JITONEPC line per stats window (diag/one_prof.cpp, diag/one_prof_core.h). Diag builds only
/// (onepc and cdpmode are compiled out of release builds)
#ifdef CITRA_WIIU_RELEASE
inline constexpr bool g_one_prof = false;
inline void OneProfAdd(ARMul_State*, u32, u32) {}
inline void LogOneProf() {}
#else
extern bool g_one_prof;
void OneProfAdd(ARMul_State* cpu, u32 pc, u32 ticks);
void LogOneProf();
#endif

/// cdpmode=1: the guest FPSCR mode (RMode, LEN, STRIDE, FZ, DN) at each JitVfpCdp call, with its time: a
/// JITCDPMODE line per stats window (diag/one_prof.cpp, diag/cdp_mode_core.h)
#ifdef CITRA_WIIU_RELEASE
inline constexpr bool g_cdp_mode = false;
inline void CdpModeAdd(u32, u32) {}
inline void LogCdpMode() {}
#else
extern bool g_cdp_mode;
void CdpModeAdd(u32 fpscr, u32 ticks);
void LogCdpMode();
#endif

/// fptest=1: at JIT start, native PPC single-precision ops vs dyncom's VFP routines on random
/// normal operands (bit-exactness for the native fast paths); results over the log
extern bool g_fptest;

/// The 5 s stats window (dyncom): the FASTMEM line, then (JIT on) the JIT, LEDGER,
/// time split, FUSAMP and JITLDST lines (diag/window_report.cpp); svc_ms: SVC time
void ReportFastmemWindow();
void ReportWindow(u64 svc_ms);

} // namespace ArmJitPPC
