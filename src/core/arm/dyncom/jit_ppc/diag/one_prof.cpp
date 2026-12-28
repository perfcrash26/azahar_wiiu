// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// onepc=1 (diag/one_prof_core.h): hand-backs by guest PC, operation and guest thread (JITONEPC line per stats window)
// cdpmode=1 (diag/cdp_mode_core.h): the FPSCR mode at each VFP fallback (JITCDPMODE line per stats window)

#ifndef CITRA_WIIU_RELEASE // diag builds only (jit_diag.h has the release no-ops)

#include "common/logging/log.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/diag/cdp_mode_core.h"
#include "core/arm/dyncom/jit_ppc/diag/one_prof_core.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/memory.h"
#include "video_core/wiiu_meas.h"

namespace ArmJitPPC {

bool g_one_prof = false;
bool g_cdp_mode = false;

namespace {
OneProf::Tracker g_one_tracker;
CdpMode::Tracker g_cdp_mode_tracker;
constexpr double TicksPerMs = 62156.25; // time base 62.15625 MHz
} // namespace

void OneProfAdd(ARMul_State* cpu, u32 pc, u32 ticks) {
    const bool thumb = cpu->TFlag & 1;
    g_one_tracker.Add(pc | (thumb ? 1u : 0u), WiiUMeas::g_guest_thread, ticks, [cpu, thumb](u32 at) {
        return thumb ? 0xffffffffu : cpu->memory.Read32(at); // (Thumb: tagged, OpName says "thumb")
    });
}

void LogOneProf() {
    if (!g_one_prof)
        return;
    LOG_INFO(Core_ARM11, "JITONEPC {}", g_one_tracker.Report(TicksPerMs));
}

void CdpModeAdd(u32 fpscr, u32 ticks) {
    g_cdp_mode_tracker.Add(fpscr, ticks);
}

void LogCdpMode() {
    if (!g_cdp_mode)
        return;
    LOG_INFO(Core_ARM11, "JITCDPMODE {}", g_cdp_mode_tracker.Report(TicksPerMs));
}

} // namespace ArmJitPPC

#endif // CITRA_WIIU_RELEASE
