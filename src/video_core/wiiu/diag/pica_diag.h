// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Measurement families in the PICA command processor (pica_core.cpp), off unless their keys are set;
// none of them changes emulation:
//   listrep=1 (gate 2): command lists equal to the last one at their address, and their GPU-thread time

#pragma once

#include <optional>
#include "common/common_types.h"
#include "video_core/pica/regs_internal.h"

namespace Memory {
class MemorySystem;
}

namespace Pica {

class PicaCore;

/// listrep=1 (gate 2): repeated command lists and their GPU-thread time
void SetListRep(bool on);

// Debug (GX2 HWVS line): draws the PICA side kept off the hardware vertex path, and their vertices
extern u64 not_accelerated, not_accelerated_vertices;

namespace PicaDiag {

/// A processed command list (listrep: its time, its draws included)
class ListScope {
public:
    ListScope(PAddr addr, u32 words);
    ~ListScope();
    ListScope(const ListScope&) = delete;
    ListScope& operator=(const ListScope&) = delete;

private:
    PAddr addr;
    u32 words;
    u64 t0_ns;
    bool on;
};

/// A list starts (jump: a sub-list a jump reaches): listrep's hash
void ListBegin(PicaCore& pica, Memory::MemorySystem& memory, PAddr addr, const u32* words,
               u32 count, bool jump);
/// A drawn (not frameskipped) draw: the HWVS line's CPU-shaded draws
inline void DrawPath(const RegsInternal& regs, bool accelerate) {
    if (!accelerate) {
        not_accelerated++;
        not_accelerated_vertices += regs.pipeline.num_vertices;
    }
}

} // namespace PicaDiag
} // namespace Pica
