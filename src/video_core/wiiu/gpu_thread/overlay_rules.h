// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Pure rules of the GPU thread's vertex data copies (GpuThread::OverlayPointer): which copy, if any,
// a draw reads for a guest range, and which threads see the copies (host unit test
// wiiu/tests/host/gpu/overlay_test.cpp).
#pragma once

#include "common/common_types.h"

namespace VideoCore::Overlay {

/// ovlrange: a copy of [start, end) serves [addr, addr + size) only if it holds all of it. Every draw's
/// range that the CPU wrote into has a copy of its own, so a copy holding only a part belongs to
/// another draw (reading past its end gave stretched geometry).
constexpr bool Holds(PAddr start, PAddr end, PAddr addr, u32 size) {
    return addr >= start && addr < end && size <= end - addr;
}

/// ovlhelpers: the GPU thread always reads the copies; another thread only if ovlhelpers is on and it
/// reads vertex data for the GPU thread (a registered vertex worker)
constexpr bool ThreadSeesCopies(bool on_gpu_thread, bool helpers, bool registered_reader) {
    return on_gpu_thread || (helpers && registered_reader);
}

/// The copy's bytes for [addr, addr + size), or nullptr. Node: origin, start, end, data (u8 array
/// holding [start, end)), next. range_rule = ovlrange; off, the old rule: a loader's base (origin)
/// first, then any copy holding addr.
template <typename Node>
u8* Find(Node* head, PAddr addr, u32 size, bool range_rule) {
    if (!range_rule) {
        for (Node* c = head; c; c = c->next)
            if (c->origin == addr)
                return c->data.get() - (c->start - c->origin);
        size = 1;
    }
    for (Node* c = head; c; c = c->next)
        if (Holds(c->start, c->end, addr, size))
            return c->data.get() + (addr - c->start);
    return nullptr;
}

} // namespace VideoCore::Overlay
