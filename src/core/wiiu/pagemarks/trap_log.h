// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Wii U page-mark counters and the dspjoinlog trap record (core/wiiu/pagemarks/page_marks.cpp)

#pragma once

#include "common/common_types.h"

namespace Memory {

/// dspjoinlog=1 (diagnostic): the guest access that hit the DSP trap, set right before the join
/// (offset in DSP RAM, kind 0 read 1 write 2 pointer 3 block read 4 block write, guest PC)
inline bool g_dsp_log = false;
inline u32 g_page_changes = 0; // accesses done again: the GPU thread (un)marked the page meanwhile
inline u32 g_dsp_trap_off = 0, g_dsp_trap_pc = 0;
inline u8 g_dsp_trap_kind = 0;

} // namespace Memory
