// Copyright Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// CafeGLSL forms of the PICA vertex program decompiler (shader/generator/glsl_shader_decompiler.cpp):
// the options keys.cpp sets, and the parts that need no decompiler state (program scans, fixed
// helper text). The decompiler keeps only hooks: an `if (forms.x)` and a call into here.

#pragma once

#include <set>
#include <span>
#include "common/common_types.h"
#include "video_core/pica/shader_setup.h"

namespace GX2::Vertex::Glsl {

struct CafeForms {
    // flatjmp=1 (A/B only): forward-only jumps as guarded blocks instead of
    // while(true){switch(jmp_to)} (on the console CafeGLSL miscompiled NSMB2's skinned quaternion
    // code in the jump-table form)
    bool flat_jumps = false;
    // offreg=1 (A/B): relative uniform reads as a clamped direct index
    bool clamped_offsets = false;
    // mulsel (default on): sanitize_mul as one select (same result; avoids a CafeGLSL miscompile)
    bool single_select_mul = false;
    // gx2_vs_gsel (I1): no data-dependent branch around an ALU op. On the console an exec-mask
    // predicate followed by more ALU groups in the same clause draws nothing (gxlab kdd, gx2-facts):
    // dynamic uniform reads become clamped read + select, RCP/RSQ's NaN guard a select
    bool gather_select = false;
    // gx2_vs_nofma (I1): plain-mul products and dot products as precise ordered sums (Citra's
    // interpreter order, gxlab kiv nofma); with sanitize_mul off only
    bool no_fma = false;
    // gx2_vs_selmax: gsel turns IFs over at most this many ALU ops (both sides, calls inlined) into
    // selects; larger ones stay branches.
    // Default 0 (off): IFs as selects took the scan from 13 to 2 of 78 programs (12-15 sweep, limit
    // 16/32/64/all: 4/2/5/5), but in Cemu NSMB2 lost its dust / coin sparkle particles with them
    // (gx2_vs_selmax=32), and without them gsel draws bit-exact to the CPU path; console check
    // pending (battery i1)
    u32 select_limit = 0;
};

// Set once from the keys (keys.cpp), read by the decompiler
extern CafeForms g_forms;

/**
 * Block starts for a flat subroutine [begin, end) with the given JMP labels: its start, every jump
 * target and the instruction after every jump. False (keep the jump table) if a jump goes
 * backwards, leaves the subroutine, or a jump or target sits inside a nested IF/LOOP body.
 */
bool FlatLabels(const Pica::ProgramCode& code, u32 begin, u32 end, const std::set<u32>& labels,
                std::set<u32>& out);

/// gsel: [begin, end) holds only ALU / MAD / NOP, nested IFs of the same kind and calls of such
/// code (no jump, loop, end or label), so an IF or conditional call over it can run and select
/// per write instead of branching. ops counts the ALU ops walked (calls counted at each call).
bool StraightLine(const Pica::ProgramCode& code, u32 begin, u32 end, u32& ops, u32 depth = 0);

/// nofma (gxlab kiv KIV_MUL 2): the helper functions, one GLSL line each (precise products, sums
/// in the interpreter's order)
std::span<const char* const> NoFmaHelpers();

} // namespace GX2::Vertex::Glsl
