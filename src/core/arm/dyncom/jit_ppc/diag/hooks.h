// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The JIT core's other calls into diag/ (each behind its key; nothing happens with the key off)

#pragma once

#include "common/common_types.h"

struct ARMul_State;
namespace Memory {
class MemorySystem;
}

namespace ArmJitPPC {

class Jit;

/// DiagTrace (jitdiag=8): a printf-style line to g_trace (diag/trace.cpp)
void Trace(const char* fmt_str, ...) __attribute__((format(printf, 1, 2)));
/// fptest=1 (Wii U): native single-precision ops vs dyncom's, once (diag/fp_exact_test.cpp)
void RunFpExactTest(ARMul_State& cpu);
/// jitdup: the JITs whose regions DupReport counts (diag/dup_report.cpp)
void DupAttach(Jit* jit);
void DupDetach(Jit* jit);
/// jitdump=<pc>,... / AZAHAR_JIT_DUMP: logs a region's ARM and PPC words (diag/region_dump.cpp)
void DumpRegion(Memory::MemorySystem& memory, u32 pc, u32 n, const u32* code, const u32* body,
                const u32* tail, const u32* end);

} // namespace ArmJitPPC
