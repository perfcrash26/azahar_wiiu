// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Pages the GPU may write (big-bets A3). With the GPU thread on, a CPU read of rasterizer-cached
// memory waited for the GPU thread to run everything queued (RunSync) so a dirty surface could be
// written back first: up to 76 of those per frame in MK7, which kept the two threads taking turns
// (console p31). But a read only needs that when the GPU can write the page. FCRAM pages the GPU
// may write are marked here on the emulation thread when the work is queued (DMA, memory fill,
// display transfer, texture copy destinations, render targets found in command lists); VRAM always
// counts as written. Anything else that can make the GPU write (direct GPU register writes to the
// transfer engines) turns the shortcut off for good, and so does the GPU thread finding a dirty
// surface on a page nobody marked (a backstop: it logs that once).

#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include "common/common_types.h"
#include "common/logging/log.h"

namespace VideoCore::GpuWriteMap {

constexpr PAddr FcramBase = 0x20000000;
constexpr u32 FcramSize = 0x10000000; // New 3DS size: covers both
constexpr u32 VramBase = 0x18000000, VramSize = 0x00600000;
constexpr u32 PageBits = 12;
constexpr u32 Pages = FcramSize >> PageBits;

inline std::atomic<u32> bits[Pages / 32];
inline std::atomic<bool> disabled{false};
inline bool enabled = true; // battery key flushskip=0 turns the shortcut off

inline void Disable(const char* why) {
    if (!disabled.exchange(true))
        LOG_WARNING(HW_GPU, "GPU write map off ({}): CPU reads wait for the GPU thread again", why);
}

/// Marks a physical range the GPU may write (VRAM and other memory need no mark)
inline void Mark(PAddr addr, u32 size) {
    if (size == 0 || addr < FcramBase || addr >= FcramBase + FcramSize)
        return;
    const u64 end = std::min<u64>(u64{addr} + size, u64{FcramBase} + FcramSize);
    for (u32 p = (addr - FcramBase) >> PageBits; p <= ((end - 1) - FcramBase) >> PageBits; p++)
        bits[p / 32].fetch_or(1u << (p % 32), std::memory_order_relaxed);
}

/// Whether the GPU may have written (or be about to write) the physical range
/// flushclear=1: after a CPU read waited for the GPU thread (the queue drained, the page flushed),
/// the page is clean until the next queued GPU work marks it again
inline bool clear_after_sync = false;
/// invlog=1 (diagnostic): CPU writes that wait for the GPU thread to invalidate cached pages, per page,
/// logged every 5 s (core/memory.cpp)
inline bool inv_log = false;
/// asyncinv=1 (Pokemon A/B, default off): a CPU write to a rasterizer-cached page the GPU never
/// writes queues the page invalidation behind pending GPU work instead of waiting for it (RunSync)
inline bool async_inv = false;

/// The pages wholly inside [addr, addr + size): unmarked
inline void Clear(PAddr addr, u32 size) {
    if (size == 0 || addr < FcramBase || addr >= FcramBase + FcramSize)
        return;
    const u64 end = std::min<u64>(u64{addr} + size, u64{FcramBase} + FcramSize);
    const u32 first = (addr - FcramBase + (1u << PageBits) - 1) >> PageBits;
    const u32 last = static_cast<u32>((end - FcramBase) >> PageBits); // exclusive
    for (u32 p = first; p < last; p++)
        bits[p / 32].fetch_and(~(1u << (p % 32)), std::memory_order_relaxed);
}

inline bool MayBeWritten(PAddr addr, u32 size) {
    if (!enabled || disabled.load(std::memory_order_relaxed))
        return true;
    if (addr >= VramBase && addr < VramBase + VramSize)
        return true;
    if (addr < FcramBase || addr >= FcramBase + FcramSize)
        return true; // not expected here: be safe
    const u64 end = std::min<u64>(u64{addr} + (size ? size : 1), u64{FcramBase} + FcramSize);
    for (u32 p = (addr - FcramBase) >> PageBits; p <= ((end - 1) - FcramBase) >> PageBits; p++)
        if (bits[p / 32].load(std::memory_order_relaxed) & (1u << (p % 32)))
            return true;
    return false;
}

/// GPU thread backstop: a surface became dirty on an FCRAM page nobody marked
inline void CheckDirty(PAddr addr, u32 size) {
    if (!disabled.load(std::memory_order_relaxed) && addr >= FcramBase &&
        addr < FcramBase + FcramSize && !MayBeWritten(addr, size)) {
        LOG_WARNING(HW_GPU, "GPU write map: dirty surface at {:08x}+{:x} was not marked", addr, size);
        Disable("unmarked GPU write");
    }
}

/// A PICA command list about to be queued: marks render targets it sets (color and depth buffer
/// address registers 0x11D/0x11C) and follows the lists it calls (0x238-0x23D). read(paddr, words)
/// returns a pointer to the list's words or nullptr.
template <typename Read>
void ScanCommandList(PAddr list, u32 size_bytes, Read&& read, int depth = 0) {
    const u32* w = read(list, size_bytes / 4);
    if (!w) {
        Disable("unreadable command list");
        return;
    }
    const u32 n = size_bytes / 4;
    u32 call_size[2] = {}, call_addr[2] = {};
    const auto reg = [&](u32 id, u32 value) {
        constexpr u32 RenderTargetSpan = 4u << 20; // generous: 1024 x 1024 x 4 bytes
        if (id == 0x11C || id == 0x11D)
            Mark(value << 3, RenderTargetSpan);
        else if (id == 0x238 || id == 0x239)
            call_size[id - 0x238] = value << 3;
        else if (id == 0x23A || id == 0x23B)
            call_addr[id - 0x23A] = value << 3;
        else if (id == 0x23C || id == 0x23D) {
            const u32 c = id - 0x23C;
            if (depth < 4 && call_size[c])
                ScanCommandList(call_addr[c], call_size[c], read, depth + 1);
            else if (call_size[c])
                Disable("command lists nested too deep");
        }
    };
    // The list is guest memory (little-endian): swap on a big-endian host (the Wii U read every
    // id and address byte-swapped: no render target was ever marked, and Pokemon OR's garbage
    // "calls" turned the map off as an unreadable list)
    const auto word = [w](u32 i) {
        const u32 v = w[i];
        if constexpr (std::endian::native == std::endian::big)
            return ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | (v >> 24);
        else
            return v;
    };
    for (u32 i = 0; i + 1 < n;) {
        const u32 value = word(i), header = word(i + 1);
        const u32 id = header & 0xFFFF;
        const u32 extra = (header >> 20) & 0xFF;
        const bool consecutive = (header >> 31) != 0;
        reg(id, value);
        for (u32 k = 1; k <= extra && i + 1 + k < n; k++)
            reg(consecutive ? id + k : id, word(i + 1 + k));
        i += (2 + extra + 1) & ~1u;
    }
}

} // namespace VideoCore::GpuWriteMap
