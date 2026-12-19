// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include <gx2/shaders.h>
#include "common/common_types.h"

// gx2_psshare (default on; 0 = the code before: each pipeline compiles its own pixel shader):
// vertex and pixel shaders are compiled, cached and shared per stage, keyed by their GLSL. CafeGLSL
// in block mode gives the same code for a stage whatever the other stage is, and many pipelines
// differ only in the other stage or in registers the GLSL doesn't depend on (logged pipelines of
// MK7 + NSMB2 + Pokemon OR + SM3DL: 673 pipelines, 209 different pixel shaders).
// With gx2async the stages compile on the compile thread, vertex shaders first (nothing can be
// drawn on the GPU without one).
namespace GX2::SharedShaders {

extern bool g_on;
extern u32 g_slow_vs, g_slow_ps; // diag: compile time factors

enum class State { Pending, Ready, Failed };

/// The shader for this GLSL: from this run, the SD cache, or compiled (async: queued, Pending)
State GetVertex(const std::string& source, u64 key, bool async, GX2VertexShader** shader);
State GetPixel(const std::string& source, u64 key, bool async, GX2PixelShader** shader);
/// The state of a shader asked for before
State FindVertex(u64 key, GX2VertexShader** shader);
State FindPixel(u64 key, GX2PixelShader** shader);

/// The hash of a stage's GLSL, the key above
u64 Key(const std::string& source);

/// One CafeGLSL compile (any thread; one at a time with every other compile in the app)
GX2VertexShader* CompileVertex(const std::string& source, std::string& log);
GX2PixelShader* CompilePixel(const std::string& source, std::string& log);

/// Totals since start, for the SHSTAT line (every path counts, gx2_psshare on or off)
struct Stats {
    u32 vs_compiles, ps_compiles;     // CafeGLSL runs
    u64 vs_us, ps_us;                 // and their time
    u64 vs_max_us, ps_max_us;         // the longest
    u32 vs_async, ps_async;           // of them on the compile thread (core 0)
    u64 wait_max_us;                  // longest time from queueing to the end of the compile
    u64 first_ms, last_ms;            // system time: first pipeline asked for, last compile ended
    u32 cache_hits;                   // shaders (or pairs) read from the SD cache
    u32 pipelines;                    // pipelines asked for
    u32 skipped_vs, skipped_ps;       // draws dropped: vertex / only the pixel shader compiling
    u32 skipped_config;               // of skipped_ps: gx2_standin doesn't cover the configuration
    u32 standin, standin_cpu;         // draws with a general pixel shader; of them CPU vertices
    u32 cpu_pending;                  // draws moved to the CPU path: their pipeline is compiling
    u32 loops, loops_bad;             // shaders with loops; of them without the loop constant
};
extern Stats g_stats;
/// Counts a program with loops, and whether its struct has the constant they count with (loopVars;
/// without it the console skips the loop bodies, Cemu runs them)
void CountLoops(const void* program, u32 size, u32 loop_vars);
/// Counts one CafeGLSL run (the caller holds the compile lock)
void CountCompile(bool vertex, u64 us);
void LogStats();

} // namespace GX2::SharedShaders
