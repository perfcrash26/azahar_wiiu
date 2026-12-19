// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Memory slow paths generated code calls (the same accessors dyncom uses), timed for the ledger

#pragma once

#include "common/common_types.h"

struct ARMul_State;

namespace ArmJitPPC {

u32 Read32(ARMul_State* cpu, u32 addr);
u32 Read16(ARMul_State* cpu, u32 addr);
u32 Read8(ARMul_State* cpu, u32 addr);
void Write32(ARMul_State* cpu, u32 addr, u32 value);
void Write16(ARMul_State* cpu, u32 addr, u32 value);
void Write8(ARMul_State* cpu, u32 addr, u32 value);

} // namespace ArmJitPPC
