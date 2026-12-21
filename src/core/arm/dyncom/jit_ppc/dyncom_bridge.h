// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// What dyncom provides to the JIT: the exact fallbacks generated code calls for instructions
// without native code (defined in arm_dyncom_interpreter.cpp and vfpsingle.cpp).

#pragma once

#include "common/common_types.h"

struct ARMul_State;

/// Translates the one ARM instruction at pc for JitRunOne (false: no room, or it branches)
bool JitTranslateOne(ARMul_State* cpu, u32 pc, u32* offset);
/// Runs one instruction translated by JitTranslateOne through its dyncom handler
void JitRunOne(ARMul_State* cpu, u32 offset, u32 cls);
/// jitexcl: LDREX / STREX (up to a word) and MRC / MCR p15 without the interpreter loop
void JitRunFast(ARMul_State* cpu, u32 inst, u32 cls);
/// A VFP data-processing instruction through dyncom's cpdo routines
void JitVfpCdp(ARMul_State* cpu, u32 inst);
/// All-normal VMLA family: dyncom's steps in plain C (exact)
bool JitVmlaNormal(ARMul_State* state, u32 inst);

/// jitsvc: SVC 0x28 GetSystemTick from inside a region, as dyncom's SWI with svctick: the timer is
/// charged cpu->jit_tick_base + executed (executed: instructions this run of linked regions has
/// run, the SVC included), r0 / r1 = the ticks, exclusive state cleared
void JitSvcTick(ARMul_State* cpu, u32 executed);
