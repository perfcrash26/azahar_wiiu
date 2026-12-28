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
constexpr u32 PageSize = 1u << PageBits;
constexpr u32 Pages = FcramSize >> PageBits;
constexpr u32 VramPages = VramSize >> PageBits;

inline std::atomic<u32> bits[Pages / 32];
/// vrammap=1: VRAM pages too (otherwise VRAM always counts as written). They start marked: only a
/// CPU read that waited for the GPU thread clears one (PageMarks::FlushClear)
inline std::atomic<u32> vram_bits[VramPages / 32];
/// markexact=1: per FCRAM page, the bytes marked as two pieces (MergeSpan; 0: none). A CPU access
/// outside them doesn't count as written (SM3DL: game data on the page where a screen buffer ends)
inline std::atomic<u32> spans[Pages];
inline std::atomic<bool> disabled{false};
inline bool enabled = true; // battery key flushskip=0 turns the shortcut off
inline bool vram_map = false;
inline bool exact = false;

inline void Disable(const char* why) {
    if (!disabled.exchange(true))
        LOG_WARNING(HW_GPU, "GPU write map off ({}): CPU reads wait for the GPU thread again", why);
}

/// [addr, addr + size) clipped to FCRAM or (vrammap) VRAM: fn(bit array, region base, first page,
/// last page inclusive, end clipped); false outside both
template <typename Fn>
inline bool ForPages(PAddr addr, u32 size, Fn&& fn) {
    const auto range = [&](std::atomic<u32>* a, PAddr base, u32 span) {
        const u64 end = std::min<u64>(u64{addr} + (size ? size : 1), u64{base} + span);
        fn(a, base, (addr - base) >> PageBits, static_cast<u32>(((end - 1) - base) >> PageBits), end);
        return true;
    };
    if (addr >= FcramBase && addr - FcramBase < FcramSize)
        return range(bits, FcramBase, FcramSize);
    if (vram_map && addr >= VramBase && addr - VramBase < VramSize)
        return range(vram_bits, VramBase, VramSize);
    return false;
}

/// The bytes of page p (from base) that [addr, end) covers, as a range lo | hi << 16
inline u32 PageSpan(PAddr addr, u64 end, PAddr base, u32 p) {
    const u64 ps = u64{base} + (u64{p} << PageBits);
    const u32 lo = addr > ps ? static_cast<u32>(addr - ps) : 0;
    const u32 hi = end < ps + PageSize ? static_cast<u32>(end - ps) : PageSize;
    return lo | (hi << 16);
}

/// A page's record (spans[p]) is h | t << 16: the GPU may write [0, h) and [t, PageSize). Buffers
/// end at the start of a page or begin later on it, so two pieces keep the game data between them
/// (SM3DL: one buffer ends 0x9a0 into a page, another starts after the data it reads at 0x9b0)
constexpr u32 NoSpan = PageSize << 16;
constexpr u32 FullSpan = PageSize | (PageSize << 16);

/// Adds the range r (lo | hi << 16) to the record s (0: none yet). A range inside the page grows
/// whichever piece it adds fewer bytes to
inline u32 MergeSpan(u32 s, u32 r) {
    if (s == 0)
        s = NoSpan;
    u32 h = s & 0xFFFF, t = s >> 16;
    const u32 lo = r & 0xFFFF, hi = r >> 16;
    const u32 head_cost = hi > h ? hi - h : 0, tail_cost = t > lo ? t - lo : 0;
    if (lo == 0 || (hi != PageSize && head_cost <= tail_cost))
        h = std::max(h, hi);
    else
        t = std::min(t, lo);
    return h | (t << 16);
}

/// Whether the range r (lo | hi << 16) touches the bytes the record s says the GPU may write
inline bool SpanHits(u32 s, u32 r) {
    return (r & 0xFFFF) < (s & 0xFFFF) || (r >> 16) > (s >> 16);
}

/// A display transfer's output bytes per pixel: 4 unless markexact (then the output format, flags bits
/// 12-14: RGBA8 4, RGB8 3, RGB565 / RGB5A1 / RGBA4 2; a texture-copy-mode transfer stays 4)
inline u32 TransferBytesPerPixel(u32 flags) {
    if (!exact || (flags & 8))
        return 4;
    const u32 format = (flags >> 12) & 7;
    return format == 0 ? 4 : format == 1 ? 3 : format <= 4 ? 2 : 4;
}

/// markwatch=<hex paddr> (diagnostic): logs the marks that cover that address (first 40)
inline PAddr mark_watch = 0;
inline void WatchMark(PAddr addr, u32 size, const char* why) {
    static int logged = 0;
    if (mark_watch - addr < size && logged < 40) {
        logged++;
        LOG_INFO(HW_GPU, "MARKWATCH {:08x} covered by {} {:08x}+{:x}", mark_watch, why, addr, size);
    }
}

/// markwords (exp5): Mark sets the bits a 32-page word at a time and skips a word whose bits are
/// all set already and a span that wouldn't change (MarkTargets marks two 4 MB targets, 2048 pages,
/// for every queued list). The map left is the same as page at a time; a word with a changed span
/// is still or'ed (release), so a reader that sees the bit sees the span
inline bool mark_words = true;
inline void MarkWords(PAddr addr, u32 size) {
    ForPages(addr, size, [&](std::atomic<u32>* a, PAddr base, u32 first, u32 last, u64 end) {
        const bool spanned = exact && a == bits;
        for (u32 p = first; p <= last;) {
            const u32 w = p / 32;
            const u32 stop = std::min(last, w * 32 + 31);
            bool span_changed = false;
            if (spanned) {
                for (u32 q = p; q <= stop; q++) {
                    const u32 s = PageSpan(addr, end, base, q);
                    u32 old = spans[q].load(std::memory_order_relaxed);
                    if (s == (PageSize << 16)) {
                        if (old != FullSpan) {
                            spans[q].store(FullSpan, std::memory_order_relaxed);
                            span_changed = true;
                        }
                        continue;
                    }
                    for (;;) {
                        const u32 merged = MergeSpan(old, s);
                        if (merged == old)
                            break;
                        if (spans[q].compare_exchange_weak(old, merged, std::memory_order_relaxed)) {
                            span_changed = true;
                            break;
                        }
                    }
                }
            }
            const u32 n = stop - p + 1;
            const u32 mask = (n == 32 ? ~0u : ((1u << n) - 1)) << (p % 32);
            if (span_changed || (a[w].load(std::memory_order_relaxed) & mask) != mask)
                a[w].fetch_or(mask, std::memory_order_release);
            p = stop + 1;
        }
    });
}

/// Marks a physical range the GPU may write (other memory needs no mark). markexact: the FCRAM
/// span first, then the bit (release), so a reader that sees the bit sees the span
inline void Mark(PAddr addr, u32 size, const char* why = "?") {
    if (size == 0)
        return;
    if (mark_watch) [[unlikely]]
        WatchMark(addr, size, why);
    if (mark_words) {
        MarkWords(addr, size);
        return;
    }
    ForPages(addr, size, [&](std::atomic<u32>* a, PAddr base, u32 first, u32 last, u64 end) {
        const bool spanned = exact && a == bits;
        for (u32 p = first; p <= last; p++) {
            if (spanned) {
                const u32 s = PageSpan(addr, end, base, p);
                if (s == (PageSize << 16)) { // the whole page: lo 0, hi PageSize
                    spans[p].store(FullSpan, std::memory_order_relaxed);
                } else {
                    u32 old = spans[p].load(std::memory_order_relaxed);
                    while (!spans[p].compare_exchange_weak(old, MergeSpan(old, s), std::memory_order_relaxed)) {
                    }
                }
            }
            a[p / 32].fetch_or(1u << (p % 32), std::memory_order_release);
        }
    });
}
/// vrammap: turns the VRAM map on with every page marked (whatever the GPU wrote before is unknown)
inline void EnableVramMap() {
    for (auto& w : vram_bits)
        w.store(~0u, std::memory_order_relaxed);
    vram_map = true;
}

/// The colour and depth buffers the PICA renders to (0x11C depth, 0x11D colour), as last set by a
/// queued list or register write. vrammap: every queued list marks them again (MarkTargets), since a
/// list may draw without setting them
inline std::atomic<PAddr> target[2];
inline void MarkTarget(u32 id, PAddr addr) {
    constexpr u32 RenderTargetSpan = 4u << 20; // generous: 1024 x 1024 x 4 bytes
    target[id & 1].store(addr, std::memory_order_relaxed);
    Mark(addr, RenderTargetSpan, id & 1 ? "colour target" : "depth target");
}
inline void MarkTargets() {
    if (!vram_map)
        return;
    for (u32 i = 0; i < 2; i++)
        if (const PAddr a = target[i].load(std::memory_order_relaxed))
            Mark(a, 4u << 20, "current target");
}

/// Whether the GPU may have written (or be about to write) the physical range
/// flushclear=1: after a CPU read waited for the GPU thread (the queue drained, the page flushed),
/// the page is clean until the next queued GPU work marks it again
inline bool clear_after_sync = false;
/// invlog=1 (diagnostic): CPU writes that wait for the GPU thread to invalidate cached pages, per page,
/// logged every 5 s (core/memory.cpp)
inline bool inv_log = false;
/// asyncinv (Pokemon A/B; default on, asyncinv=0 turns it off): a CPU write to a rasterizer-cached page the GPU never
/// writes queues the page invalidation behind pending GPU work instead of waiting for it (RunSync)
inline bool async_inv = false;
/// invexact (Exp7; default on, invexact=0 turns it off): asyncinv invalidates only the bytes of the end pages the
/// GPU doesn't write (markexact's gap between the two spans), not the whole pages. Whole pages also
/// dropped the GPU's unflushed rows of the screen buffers on either side (Pokemon USUM: the two bottom
/// buffers end 0x880 / start 0x980 into one page, CPU writes between them: black edge bands)
inline bool inv_exact = false;

/// asyncinv: the physical range [lo, hi) to invalidate for a CPU write to [addr, addr + size) that
/// MayBeWritten says the GPU doesn't write. Whole pages; invexact (FCRAM, markexact): on the first
/// and last page, only the gap between the spans the GPU may write
struct InvRange {
    PAddr lo, hi;
};
inline InvRange AsyncInvRange(PAddr addr, u32 size) {
    const PAddr first = addr & ~(PageSize - 1);
    const PAddr last = (addr + (size ? size : 1) - 1) & ~(PageSize - 1);
    InvRange r{first, last + PageSize};
    if (!inv_exact || !exact)
        return r;
    // The span record of a marked FCRAM page (h | t << 16: the GPU may write [0, h) and [t, end)), else 0
    const auto span = [](PAddr page) -> u32 {
        if (page < FcramBase || page - FcramBase >= FcramSize)
            return 0;
        const u32 p = (page - FcramBase) >> PageBits;
        if (!(bits[p / 32].load(std::memory_order_acquire) & (1u << (p % 32))))
            return 0;
        return spans[p].load(std::memory_order_relaxed);
    };
    // A page marked without spans counts as written whole: not expected here, so keep the whole page
    if (const u32 s = span(first); s != 0 && (s & 0xFFFF) <= addr - first)
        r.lo = first + (s & 0xFFFF);
    if (const u32 s = span(last); s != 0 && (s >> 16) >= addr + size - last)
        r.hi = last + (s >> 16);
    return r;
}

/// The pages wholly inside [addr, addr + size): unmarked
inline void Clear(PAddr addr, u32 size) {
    if (size == 0)
        return;
    const PAddr up = (addr + PageSize - 1) & ~(PageSize - 1);
    const u64 end = u64{addr} + size;
    if (end < u64{up} + PageSize)
        return; // no whole page
    const u32 whole = static_cast<u32>(((end - up) >> PageBits) << PageBits);
    ForPages(up, whole, [](std::atomic<u32>* a, PAddr, u32 first, u32 last, u64) {
        for (u32 p = first; p <= last; p++) {
            a[p / 32].fetch_and(~(1u << (p % 32)), std::memory_order_relaxed);
            if (a == bits)
                spans[p].store(0, std::memory_order_relaxed);
        }
    });
}

inline bool MayBeWritten(PAddr addr, u32 size) {
    if (!enabled || disabled.load(std::memory_order_relaxed))
        return true;
    bool marked = false;
    if (!ForPages(addr, size, [&](std::atomic<u32>* a, PAddr base, u32 first, u32 last, u64 end) {
            for (u32 p = first; p <= last && !marked; p++) {
                if (!(a[p / 32].load(std::memory_order_acquire) & (1u << (p % 32))))
                    continue;
                // markexact: a page marked before the key's spans existed has span 0: written
                const u32 s = exact && a == bits ? spans[p].load(std::memory_order_relaxed) : 0;
                marked = s == 0 || SpanHits(s, PageSpan(addr, end, base, p));
            }
        }))
        return true; // VRAM without vrammap, or not expected here: be safe
    return marked;
}
/// GPU thread backstop: a surface became dirty on an FCRAM (vrammap: or VRAM) page nobody marked
inline void CheckDirty(PAddr addr, u32 size) {
    const bool mapped = (addr >= FcramBase && addr - FcramBase < FcramSize) ||
                        (vram_map && addr >= VramBase && addr - VramBase < VramSize);
    if (!disabled.load(std::memory_order_relaxed) && mapped && !MayBeWritten(addr, size)) {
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
        if (id == 0x11C || id == 0x11D)
            MarkTarget(id, value << 3);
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
