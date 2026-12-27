// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Exp7 vcache: the vertex cache. Vertex arrays the hardware-vertex path must copy (CPU-written or
// overlay pages, so not bound in place) mostly hold the same bytes every frame (MHST field, mhc7:
// 1530 copies / 12.9 MB per frame, 100 % unchanged). A copy is kept in its own GPU buffer per
// (guest address, size, stride); the next draw compares the guest bytes with it and binds it again
// when they match, instead of a new copy in the stream buffer (no copy, no flush, no ring wraps).
// Buffers are never rewritten: a changed array gets a new buffer, and the old one is freed only
// once the GPU has retired every draw that read it (GX2 timestamps, as I5's FenceRing). Nothing
// here waits: when the budget is full and nothing can be freed yet, the caller copies as before.
// vcacheidx: index buffers the same way (GetMade: the buffer holds the host indices, a hit compares
// the guest indices kept beside them). The census counts vertex arrays only; index copies are the
// other per-draw copy of the hardware-vertex path.
// Host-independent (Mem: buffers, Gpu: timestamps), unit tested on x86 (wiiu/tests/host/gx2/vcache_test.cpp).

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace GX2::VCache {

inline bool g_on = false; ///< vcache key (off by default)
constexpr std::uint32_t kDefaultMiB = 24;
/// vcachemb: the budget (live + not yet freed buffers), 4..64 MiB, else the default
constexpr std::uint32_t BudgetBytes(long mib) {
    return (mib >= 4 && mib <= 64 ? static_cast<std::uint32_t>(mib) : kDefaultMiB) << 20;
}
inline std::uint32_t g_budget = BudgetBytes(kDefaultMiB);

constexpr std::uint32_t kTail = 16;   ///< zeroed: a 3-element 8/16-bit attribute is fetched as 4
constexpr std::uint32_t kAlign = 256; ///< buffer sizes rounded up to this
constexpr std::uint32_t kDynamicSkips = 32; ///< uses a key copies as before after changing twice in a row
constexpr std::uint32_t kMaxEntries = 1u << 15;

inline bool g_index = false; ///< vcacheidx key (off by default): index buffers too (alone or with vcache)

/// What a kept buffer holds: the guest bytes (vertex arrays), or what the caller made of them
/// (index buffers: host u16 / u32, rebased by Key::base); a transformed entry also keeps the guest
/// bytes it was made from, and a hit compares those
enum Layout : std::uint32_t {
    kVertex = 0,
    kIndexHost = 1,      ///< u8 / u16le -> host u16, values unchanged (I4 placed draws)
    kIndexRebased16 = 2, ///< -> host u16, index - base
    kIndexRebased32 = 3, ///< -> host u32, index - base
};
constexpr std::uint32_t kPaths = 2; ///< stats: 0 vertex arrays, 1 index buffers
constexpr std::uint32_t PathOf(std::uint32_t layout) {
    return layout == kVertex ? 0 : 1;
}

/// addr / size: the guest bytes compared; stride: the vertex stride (index buffers: the index
/// size); layout and base: how the kept buffer was made from them
struct Key {
    std::uint32_t addr = 0, size = 0, stride = 0;
    std::uint32_t layout = kVertex, base = 0;
    bool operator==(const Key&) const = default;
};
struct KeyHash {
    std::size_t operator()(const Key& k) const {
        std::uint64_t h = (std::uint64_t{k.addr} << 32) | k.size;
        h ^= (std::uint64_t{k.stride} | (std::uint64_t{k.layout} << 8) | (std::uint64_t{k.base} << 32)) *
             0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
        return static_cast<std::size_t>(h * 0xBF58476D1CE4E5B9ull);
    }
};

struct Stats {
    std::uint32_t hits = 0, writes_new = 0, writes_changed = 0;
    std::uint32_t bypass_dynamic = 0, bypass_full = 0, evictions = 0;
    std::uint32_t skip_gather = 0, skip_repack = 0; ///< counted by the caller: copies not offered
    std::uint64_t hit_bytes = 0, write_bytes = 0;
};

/// The buffer to bind (null: copy as before); written: just filled (the caller flushes it)
struct Use {
    std::uint8_t* buffer = nullptr;
    bool written = false;
};

/// Mem: std::uint8_t* Alloc(std::uint32_t bytes) (null: none), void Free(std::uint8_t*).
/// Gpu: std::uint64_t LastSubmitted(), std::uint64_t Retired() (a reader bound now retires with
/// LastSubmitted() + 1).
template <class Mem, class Gpu>
class Cache {
public:
    Cache(Mem& mem, Gpu& gpu, std::uint32_t budget) : mem{mem}, gpu{gpu}, budget{budget} {}
    ~Cache() { // the caller makes sure the GPU is idle
        for (auto& e : entries)
            if (e.buf)
                mem.Free(e.buf);
        for (auto& p : pending)
            mem.Free(p.buf);
    }
    Cache(const Cache&) = delete;
    Cache& operator=(const Cache&) = delete;

    /// The cached copy of src (k.size bytes at guest k.addr) for a draw queued now (k.layout kVertex)
    Use Get(const Key& k, const std::uint8_t* src) {
        return Lookup(k, src, k.size, [&](std::uint8_t* out) { std::memcpy(out, src, k.size); }, false);
    }

    /// What fill made of src (out_size bytes; fill(out) writes them) for a draw queued now: kept
    /// with a copy of src (k.size bytes at guest k.addr), which a hit compares. k.layout says what
    /// fill does (with k.base), so equal keys and equal guest bytes always mean the same output.
    template <class Fill>
    Use GetMade(const Key& k, const std::uint8_t* src, std::uint32_t out_size, Fill&& fill) {
        return Lookup(k, src, out_size, fill, true);
    }

    /// Frees the buffers whose readers have all retired
    void Reclaim() {
        const std::uint64_t retired = gpu.Retired();
        reclaimed_at = retired;
        std::size_t w = 0;
        for (std::size_t r = 0; r < pending.size(); r++) {
            if (pending[r].fence <= retired) {
                mem.Free(pending[r].buf);
                pending_bytes -= pending[r].alloc;
            } else {
                pending[w++] = pending[r];
            }
        }
        pending.resize(w);
    }

    std::uint32_t LiveBytes() const { return live_bytes; }
    std::uint32_t PendingBytes() const { return pending_bytes; }
    std::uint32_t Entries() const { return static_cast<std::uint32_t>(map.size()); }

    Stats stats;             ///< vertex arrays (kVertex)
    Stats index_stats;       ///< index buffers (kIndex*)
    Stats& StatsOf(const Key& k) { return PathOf(k.layout) ? index_stats : stats; }

private:
    template <class Fill>
    Use Lookup(const Key& k, const std::uint8_t* src, std::uint32_t out_size, Fill&& fill, bool made) {
        Stats& s = StatsOf(k);
        if (!pending.empty() && gpu.Retired() != reclaimed_at)
            Reclaim();
        std::uint32_t i;
        auto it = map.find(k);
        if (it != map.end()) {
            i = it->second;
            Entry& e = entries[i];
            Touch(i);
            if (e.skip) {
                e.skip--;
                s.bypass_dynamic++;
                return {};
            }
            if (e.buf && std::memcmp(e.buf + e.source, src, k.size) == 0) {
                e.changes = 0;
                e.fence = Fence();
                s.hits++;
                s.hit_bytes += k.size;
                return {e.buf, false};
            }
            if (e.buf) {
                Retire(e);
                if (++e.changes >= 2) {
                    e.changes = 0;
                    e.skip = kDynamicSkips;
                    s.bypass_dynamic++;
                    return {};
                }
            }
        } else {
            if (map.size() >= kMaxEntries && !EvictOne(~0u)) {
                s.bypass_full++;
                return {};
            }
            i = NewEntry(k);
        }
        Entry& e = entries[i];
        // [output, kTail zeroes][made: the guest bytes it was made from] (the GPU reads only the first part)
        const std::uint32_t source = made ? (out_size + kTail + 31) & ~31u : 0;
        const std::uint32_t used = made ? source + k.size : out_size + kTail;
        const std::uint32_t need = (used + kAlign - 1) & ~(kAlign - 1);
        if (need > budget / 4 || !MakeRoom(need, i)) {
            s.bypass_full++;
            return {};
        }
        std::uint8_t* buf = mem.Alloc(need);
        if (!buf) {
            s.bypass_full++;
            return {};
        }
        fill(buf);
        std::memset(buf + out_size, 0, need - out_size);
        if (made)
            std::memcpy(buf + source, src, k.size);
        (it == map.end() ? s.writes_new : s.writes_changed)++;
        s.write_bytes += out_size;
        e.buf = buf;
        e.source = source;
        e.alloc = need;
        e.fence = Fence();
        live_bytes += need;
        return {buf, true};
    }

    static constexpr std::uint32_t kNone = ~0u;
    struct Entry {
        Key key;
        std::uint8_t* buf = nullptr;
        std::uint32_t source = 0; ///< offset of the guest bytes a hit compares (0: buf holds them)
        std::uint32_t alloc = 0;
        std::uint64_t fence = 0;
        std::uint32_t prev = kNone, next = kNone; // LRU list: head = most recently used
        std::uint32_t skip = 0;
        std::uint8_t changes = 0;
    };
    struct Pending {
        std::uint8_t* buf;
        std::uint32_t alloc;
        std::uint64_t fence;
    };

    std::uint64_t Fence() const { return gpu.LastSubmitted() + 1; }

    std::uint32_t NewEntry(const Key& k) {
        std::uint32_t i;
        if (!free_slots.empty()) {
            i = free_slots.back();
            free_slots.pop_back();
            entries[i] = Entry{};
        } else {
            i = static_cast<std::uint32_t>(entries.size());
            entries.emplace_back();
        }
        entries[i].key = k;
        map.emplace(k, i);
        LinkHead(i);
        return i;
    }

    /// The buffer goes to the pending list until its readers retire
    void Retire(Entry& e) {
        if (e.fence <= gpu.Retired()) {
            mem.Free(e.buf);
        } else {
            pending.push_back({e.buf, e.alloc, e.fence});
            pending_bytes += e.alloc;
        }
        live_bytes -= e.alloc;
        e.buf = nullptr;
        e.alloc = 0;
    }

    /// Drops the least recently used entry other than keep, if its buffer (if any) can be freed now.
    /// LRU order is fence order, so when the tail's readers are pending, everyone's are.
    bool EvictOne(std::uint32_t keep) {
        std::uint32_t t = tail;
        if (t == keep)
            t = entries[t].prev;
        if (t == kNone)
            return false;
        Entry& e = entries[t];
        if (e.buf) {
            if (e.fence > gpu.Retired())
                return false;
            mem.Free(e.buf);
            live_bytes -= e.alloc;
            e.buf = nullptr;
        }
        Unlink(t);
        map.erase(e.key);
        free_slots.push_back(t);
        stats.evictions++;
        return true;
    }

    bool MakeRoom(std::uint32_t need, std::uint32_t keep) {
        while (live_bytes + pending_bytes + need > budget) {
            if (!pending.empty())
                Reclaim();
            if (live_bytes + pending_bytes + need <= budget)
                break;
            if (!EvictOne(keep))
                return false;
        }
        return true;
    }

    void LinkHead(std::uint32_t i) {
        entries[i].prev = kNone;
        entries[i].next = head;
        if (head != kNone)
            entries[head].prev = i;
        head = i;
        if (tail == kNone)
            tail = i;
    }
    void Unlink(std::uint32_t i) {
        Entry& e = entries[i];
        (e.prev != kNone ? entries[e.prev].next : head) = e.next;
        (e.next != kNone ? entries[e.next].prev : tail) = e.prev;
        e.prev = e.next = kNone;
    }
    void Touch(std::uint32_t i) {
        if (head == i)
            return;
        Unlink(i);
        LinkHead(i);
    }

    Mem& mem;
    Gpu& gpu;
    std::uint32_t budget;
    std::vector<Entry> entries;
    std::vector<std::uint32_t> free_slots;
    std::unordered_map<Key, std::uint32_t, KeyHash> map;
    std::vector<Pending> pending;
    std::uint32_t head = kNone, tail = kNone;
    std::uint32_t live_bytes = 0, pending_bytes = 0;
    std::uint64_t reclaimed_at = ~0ull;
};

} // namespace GX2::VCache
