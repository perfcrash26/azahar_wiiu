// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

namespace Core {
class System;
}

namespace FastmemTools {

/// fmprobe=<frame>: one-shot feasibility probe (FMPROBE lines): map range, largest virtual window,
/// FCRAM physical layout, an alias test, and how the page table splits into 128 KB blocks
void FastmemProbe(Core::System& system);

/// fmcount=1 (with the JIT's per-block counters): per frame, JIT data accesses by kind of
/// 128 KB block (FMCOUNT lines every 60 frames)
void FastmemCountFrame(Core::System& system);

} // namespace FastmemTools
