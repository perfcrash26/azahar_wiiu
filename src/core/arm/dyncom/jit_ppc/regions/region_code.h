// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The layout of one compiled region, as the compile steps and the code map see it

#pragma once

#include "common/common_types.h"

namespace ArmJitPPC {

struct RegionCode {
    const u32* code = nullptr; // prologue (C++ entry)
    u32* body = nullptr;       // after the prologue (linked regions enter here)
    const u32* tail = nullptr; // exits and epilogue
    const u32* end = nullptr;
    u32 pc = 0;                // ARM PC of the first instruction
    u32 n = 0;                 // ARM instructions
};

} // namespace ArmJitPPC
