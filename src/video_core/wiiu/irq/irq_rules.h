// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Pure rules of the GPU thread's interrupt prediction (irq_predictor.cpp, gpu_thread.cpp): when a
// predicted interrupt must come from the GPU thread instead, or wait for a copy. No state, no memory
// system: the caller passes what it knows (host unit test wiiu/tests/host/gpu/irq_rules_test.cpp).
#pragma once

#include <algorithm>
#include "common/common_types.h"
#include "core/wiiu/pagemarks/write_map.h"

namespace VideoCore::IrqRules {

constexpr bool InFcram(PAddr a) {
    return a >= GpuWriteMap::FcramBase && a - GpuWriteMap::FcramBase < GpuWriteMap::FcramSize;
}

/// fcramwait: the GPU will write [a, a + size) in FCRAM and a CPU access to part of it would not wait
/// for the GPU thread yet, because caches_all(start, size) (the rasterizer caches every page) is false
/// for the FCRAM part.
template <typename CachesAll>
bool WritesOpenFcram(PAddr a, u32 size, CachesAll&& caches_all) {
    if (size == 0 || !InFcram(a))
        return false;
    return !caches_all(a, std::min(size, GpuWriteMap::FcramBase + GpuWriteMap::FcramSize - a));
}

/// One framebuffer write of a draw: enabled, where, how many bytes
struct FbWrite {
    bool on;
    PAddr addr;
    u32 bytes;
};

/// fcramwait: a draw writes open FCRAM through its colour or depth buffer
template <typename CachesAll>
bool DrawWritesOpenFcram(const FbWrite& color, const FbWrite& depth, CachesAll&& caches_all) {
    return (color.on && WritesOpenFcram(color.addr, color.bytes, caches_all)) ||
           (depth.on && WritesOpenFcram(depth.addr, depth.bytes, caches_all));
}

/// copysrcwait: a DMA / display transfer / texture copy reading FCRAM: nothing holds a CPU write to
/// its source back until the copy has run, so its interrupt waits for the GPU thread
constexpr bool CopySourceWaits(PAddr source) {
    return InFcram(source);
}

/// predcopywait: interrupts up to seq `last` are delivered while the predictor (lean mode) still has
/// unfinished slots from first_pending on: the delivery waits until those lists are copied
constexpr bool PredDeliveryWaits(bool lean, bool pred_copy_wait, u64 first_pending, u64 last) {
    return lean && pred_copy_wait && first_pending != 0 && first_pending <= last;
}

/// predcopywait: the newest pending slot with seq <= `seq` (pending ordered by seq; 0 = none).
/// seq_of(item) reads an item's sequence number.
template <typename Range, typename SeqOf>
u64 NewestSlotUpTo(const Range& pending, u64 seq, SeqOf&& seq_of) {
    u64 last = 0;
    for (const auto& s : pending) {
        if (seq_of(s) > seq)
            break;
        last = seq_of(s);
    }
    return last;
}

} // namespace VideoCore::IrqRules
