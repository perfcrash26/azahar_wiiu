// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The host-independent parts of I4 gx2_vtxinplace and I5 gx2_lutring, unit tested on x86
// (wiiu/tests/host/gx2/inplace_test.cpp): where an in-place vertex array is bound and what GX2 fetches from it,
// the index copies (with and without rebase), and the GX2-timestamp fences of the LUT texture rings.

#pragma once

#include <array>
#include <cstdint>

namespace GX2::InPlace {

/// A guest vertex array bound in place at vertex 0 (I4): base = address of vertex 0 rounded down
/// to the buffer alignment, every stream offset moved up by delta, size covering vertex max
struct Binding {
    bool ok = false;
    std::uintptr_t base = 0;
    std::uint32_t delta = 0;
    std::uint32_t size = 0;
};

/// p0 / pmin: host addresses of vertex 0 and vertex min (null: unmapped); offsets: the loader's
/// stream offsets. Not ok (the old path) when the stride, the base or an offset is not 4-byte
/// aligned (Latte fetches 32-bit elements only at 4-byte aligned addresses) or the range is not
/// contiguous in host memory.
inline Binding Place(std::uintptr_t p0, std::uintptr_t pmin, std::uint32_t min, std::uint32_t max,
                     std::uint32_t stride, const std::uint32_t* offsets, std::uint32_t n,
                     std::uint32_t align) {
    Binding b;
    if (!p0 || !pmin || (stride & 3) != 0 || (p0 & 3) != 0 ||
        pmin != p0 + std::uintptr_t{min} * stride)
        return b;
    for (std::uint32_t s = 0; s < n; s++)
        if ((offsets[s] & 3) != 0)
            return b;
    b.ok = true;
    b.delta = static_cast<std::uint32_t>(p0 & (align - 1));
    b.base = p0 - b.delta;
    b.size = (max + 1) * stride + b.delta + 16; // +16: 3-element 8/16-bit attributes fetch 4
    return b;
}

/// Host address GX2 fetches for vertex index i, stream offset off (after the delta move)
inline std::uintptr_t Fetch(const Binding& b, std::uint32_t i, std::uint32_t stride,
                            std::uint32_t off) {
    return b.base + std::uintptr_t{i} * stride + off + b.delta;
}

/// Guest indices (little-endian u16 or u8) as host u16, unchanged values (no rebase)
inline void HostIndices(std::uint16_t* out, const std::uint8_t* src, std::uint32_t count,
                        bool u16) {
    if (u16)
        for (std::uint32_t k = 0; k < count; k++)
            out[k] = static_cast<std::uint16_t>(src[2 * k] | (src[2 * k + 1] << 8));
    else
        for (std::uint32_t k = 0; k < count; k++)
            out[k] = src[k];
}

/// Guest indices rebased to the first copied vertex (index - min), as host u16 or (wide) u32; or,
/// with compact (gathered copies), each index's new number compact[k]
inline void RebasedIndices(std::uint8_t* out, const std::uint8_t* src, std::uint32_t count, bool u16,
                           std::uint32_t min, bool wide, const std::uint32_t* compact) {
    for (std::uint32_t k = 0; k < count; k++) {
        const std::uint32_t index =
            compact ? compact[k]
                    : (u16 ? static_cast<std::uint32_t>(src[2 * k] | (src[2 * k + 1] << 8)) : src[k]) - min;
        if (wide)
            reinterpret_cast<std::uint32_t*>(out)[k] = index;
        else
            reinterpret_cast<std::uint16_t*>(out)[k] = static_cast<std::uint16_t>(index);
    }
}

/// I5: GX2-timestamp fences of a ring of LUT slots. Gpu: LastSubmitted(), Retired(), Flush()
/// (submits the queued work: the submitted timestamp goes up by one) and Wait(t).
/// Readers of a slot bound now are queued behind the last submitted timestamp, so they retire
/// with the next one: fence = LastSubmitted() + 1, taken when the slot is left.
template <std::uint32_t N>
struct FenceRing {
    std::array<std::int64_t, N> fence{};
    std::uint32_t cur = 0;

    /// Leaves the current slot, enters the next; true if it had to wait for its readers
    template <class Gpu>
    bool Advance(Gpu& gpu) {
        fence[cur] = static_cast<std::int64_t>(gpu.LastSubmitted()) + 1;
        cur = (cur + 1) % N;
        return WaitFor(gpu, fence[cur]);
    }

    template <class Gpu>
    static bool WaitFor(Gpu& gpu, std::int64_t f) {
        if (f == 0 || static_cast<std::int64_t>(gpu.Retired()) >= f)
            return false;
        if (f > static_cast<std::int64_t>(gpu.LastSubmitted()))
            gpu.Flush();
        gpu.Wait(f);
        return true;
    }
};

/// I5 lutcache + lutring: a cache of up to Max textures by contents key (light + fog LUTs), least
/// recently used rewritten when full. With fences (lutring) a rewrite waits only for the readers
/// of that texture (queued while it was the bound one); without, the caller waits for GPU idle.
template <std::uint32_t Max>
struct FencedLru {
    struct Entry {
        std::uint64_t key = 0, last_use = 0;
        std::int64_t fence = 0; // readers retire with this timestamp (0: never bound)
    };
    struct Pick {
        std::uint32_t index; // the texture to bind
        bool created;        // a new texture: create it and write the contents
        bool rewrite;        // an evicted texture: write the new contents
        bool waited;         // waited for the evicted texture's readers
    };
    std::array<Entry, Max> entries{};
    std::uint32_t size = 0;
    std::int32_t current = -1; // the bound texture, -1: none
    std::uint64_t clock = 0;

    template <class Gpu>
    Pick Use(std::uint64_t key, Gpu& gpu, bool fenced) {
        clock++;
        Pick pick{0, false, false, false};
        std::int32_t hit = -1;
        for (std::uint32_t i = 0; i < size; i++)
            if (entries[i].key == key)
                hit = static_cast<std::int32_t>(i);
        if (hit < 0 && size < Max) {
            hit = static_cast<std::int32_t>(size++);
            entries[hit] = Entry{key, 0, 0};
            pick.created = true;
        } else if (hit < 0) {
            hit = 0;
            for (std::uint32_t i = 1; i < size; i++)
                if (entries[i].last_use < entries[hit].last_use)
                    hit = static_cast<std::int32_t>(i);
            if (fenced)
                pick.waited = FenceRing<1>::WaitFor(gpu, entries[hit].fence);
            entries[hit].key = key;
            pick.rewrite = true;
        }
        entries[hit].last_use = clock;
        if (current >= 0 && current != hit) // its readers are queued up to now
            entries[current].fence = static_cast<std::int64_t>(gpu.LastSubmitted()) + 1;
        current = hit;
        pick.index = static_cast<std::uint32_t>(hit);
        return pick;
    }
    void Clear() {
        size = 0;
        current = -1;
    }
};

} // namespace GX2::InPlace
