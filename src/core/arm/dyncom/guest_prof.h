// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Guest-code profiler for the PC reference build (env CITRA_PROF=1; off everywhere else):
// exact instruction counts per guest function, exclusive and inclusive (a shadow call stack kept
// at block dispatch), per guest thread; and guest stores into submitted GPU command-list buffers,
// by the function doing them (how much guest work builds command lists).

#pragma once

#include "common/common_types.h"

struct ARMul_State;

namespace GuestProf {

extern bool g_on;

/// The interpreter at a block dispatch: num_instrs = instructions run so far in this slice
void Block(ARMul_State* cpu, u32 num_instrs);
/// ARM_DynCom: a new slice starts, for this guest thread
void Slice(u32 tid);
/// Memory: a guest store (any width) of `size` bytes at vaddr
void Store(u32 vaddr, u32 size);
/// GPU: a command list (virtual address, bytes) was submitted
void List(u32 vaddr, u32 size);
/// Clears the counts (stacks kept)
void Reset();
/// Logs the report (end of a run)
void Report();

} // namespace GuestProf
