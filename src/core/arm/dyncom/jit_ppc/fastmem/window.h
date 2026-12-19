// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Fastmem internals shared by the window, the fault handler and the probes

#pragma once

#include "common/common_types.h"

namespace Fastmem {

constexpr u32 WindowSize = 0x40000000; // guest VA 0-0x3FFFFFFF
constexpr u32 Block = 0x20000;         // OSMapMemory granularity

} // namespace Fastmem
