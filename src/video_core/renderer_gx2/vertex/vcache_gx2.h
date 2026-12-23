// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Exp7 vcache on the console: vertex/vcache.h with GX2 buffers from the default heap (MEM2) and
// GX2 timestamps. Used on the GPU thread only (vertex/arrays.cpp, the 2 s log in vertex/draw.cpp).

#pragma once

#include <cstdint>
#include <coreinit/memdefaultheap.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include "video_core/renderer_gx2/vertex/vcache.h"

namespace GX2::VCache {

struct Gx2Mem {
    std::uint8_t* Alloc(std::uint32_t bytes) {
        return static_cast<std::uint8_t*>(MEMAllocFromDefaultHeapEx(bytes, GX2_VERTEX_BUFFER_ALIGNMENT));
    }
    void Free(std::uint8_t* p) {
        MEMFreeToDefaultHeap(p);
    }
};

struct Gx2Gpu {
    std::uint64_t LastSubmitted() const {
        return GX2GetLastSubmittedTimeStamp();
    }
    std::uint64_t Retired() const {
        return GX2GetRetiredTimeStamp();
    }
};

using Gx2Cache = Cache<Gx2Mem, Gx2Gpu>;

/// The cache, made on first use with the vcachemb budget (lives as long as the process: a hit
/// needs identical bytes, so entries from an earlier game are harmless)
inline Gx2Cache& Instance() {
    static Gx2Mem mem;
    static Gx2Gpu gpu;
    static Gx2Cache cache(mem, gpu, g_budget);
    return cache;
}

} // namespace GX2::VCache
