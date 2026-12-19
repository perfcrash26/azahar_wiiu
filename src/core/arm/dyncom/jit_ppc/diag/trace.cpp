// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// DiagTrace (jitdiag=8): compile / run lines to the frontend's raw UDP sink

#include <cstdarg>
#include <cstdio>
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/diag/hooks.h"

namespace ArmJitPPC {

void (*g_trace)(const char* line, int len) = nullptr;

void Trace(const char* fmt_str, ...) {
    if (!(g_diag & DiagTrace) || !g_trace)
        return;
    char line[160];
    va_list args;
    va_start(args, fmt_str);
    const int n = std::vsnprintf(line, sizeof(line), fmt_str, args);
    va_end(args);
    if (n > 0)
        g_trace(line, n < static_cast<int>(sizeof(line)) ? n : static_cast<int>(sizeof(line)) - 1);
}

void TraceRun(u32 pc, const void* code, int ran) {
    static u32 runs = 0;
    if (ran < 0)
        runs++;
    if (runs > 64 && (runs & 0xfff) != 0)
        return;
    if (ran < 0)
        Trace("[azahar jit] run #%u pc=%08x code=%p", static_cast<unsigned>(runs),
              static_cast<unsigned>(pc), code);
    else
        Trace("[azahar jit] ret #%u ran=%d", static_cast<unsigned>(runs), ran);
}

} // namespace ArmJitPPC
