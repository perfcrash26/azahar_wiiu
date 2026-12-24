// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Guest hooks: a few ARM PCs that call a host function when the guest reaches them (fmvnative /
// fmvcheck). No guest code is patched. A hooked PC is always the start of a dyncom block and never
// part of a JIT region: dyncom blocks and JIT regions end before it and the JIT never compiles a
// region there, so every arrival (call, branch, fallthrough, mid-block) goes through the
// interpreter's DISPATCH, which calls the hook. Empty table (the default): no effect, and the JIT
// emits the same code.

#pragma once

#include "common/common_types.h"

struct ARMul_State;

namespace AzaharGuestHooks {

constexpr u32 MaxHooks = 8;

struct Result {
    bool replaced = false; // the hook did the guest code's work and set the registers (PC too)
    u32 charge = 0;        // guest instructions to count for it (replaced only)
};

/// Called at DISPATCH with cpu->Reg[15] == the hooked PC (ARM state, budget left). Not replaced:
/// the guest code at the PC runs as usual.
using Fn = Result (*)(ARMul_State& cpu, void* user);

struct Table {
    u32 count = 0;
    u32 pc[MaxHooks]{};
    Fn fn[MaxHooks]{};
    void* user[MaxHooks]{};
    u64 calls[MaxHooks]{};
};

extern Table g_table;

/// The hook index for an ARM PC, or -1
inline int Find(u32 pc) {
    for (u32 i = 0; i < g_table.count; i++)
        if (g_table.pc[i] == pc)
            return static_cast<int>(i);
    return -1;
}

/// Whether pc is hooked (false at once when the table is empty)
inline bool IsHooked(u32 pc) {
    return g_table.count != 0 && Find(pc) >= 0;
}

/// Adds (or replaces the function of) a hook. False: table full, or pc not word-aligned.
/// Drops dyncom's blocks and the JIT's regions (they may run through pc): call it before the guest
/// runs or between runs, from the emulation thread.
bool Install(u32 pc, Fn fn, void* user);
/// Removes every hook (blocks and regions dropped as for Install)
void Clear();

} // namespace AzaharGuestHooks
