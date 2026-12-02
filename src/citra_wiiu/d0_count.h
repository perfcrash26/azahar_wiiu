// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.
#pragma once
#include "common/common_types.h"
// D0 (battery key d0=1): GX2 call / submit counts and PICA register writes per play-window frame
namespace D0 {
void Enable(bool on);
void PlayStart(u32 frame); // the play window starts: counters reset
void Report(u32 frame);    // per-frame averages since PlayStart (final report)
} // namespace D0
