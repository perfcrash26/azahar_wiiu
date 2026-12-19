// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// The app's measurement hooks (meas repeat-draw hashes, the CITRA_WIIU_OPHIST report). The
// one-off measurement families are on the azahar-wiiu-diag branch (plan decision D1). The kept
// diagnostic tools (stallwatch, memrace, threaddump) are in run_watch.h.

#include "common/common_types.h"

namespace Measure {

// Keys read before the game loads
void Configure();
// After the run, with the emulated frame count (> 0)
void Report(u32 frames);

} // namespace Measure
