// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of the I5 gx2_lutring fences in vertex/inplace.h: FenceRing (a ring of LUT slots)
// and FencedLru (the light+fog LUT cache, lutcache + lutring), on a fake GPU whose submissions
// retire after a random lag, never early. Draws read the bound slot / texture; the CPU writes a
// slot when the ring advances into it and a cache texture when it is created or rewritten.
// Checks:
//  1. ring: no slot is written while a queued draw still reads it (stale); no wait for a timestamp
//     never submitted (hang); the ring visits slots in order and wraps; waits happen only when the
//     slot's readers are still queued (needless waits counted)
//  2. lru: same checks for cache rewrites; a key in the cache is a hit (no create, no rewrite, no
//     wait); at most Max textures; a full cache evicts the least recently used key
//  3. mutants: planted bugs (fence without +1, no flush before a wait, wrong retire comparison,
//     LRU without wait, fence not taken on leaving, LRU evicting the most recent) must be caught
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).
// Result line: result lutring steps=N waits=W needless=X stale=S hang=H order=O lru_uses=U
//              hits=K lru_bad=B mutants_caught=M/T

#include <catch2/catch_test_macros.hpp>
#include <array>
#include <cstdio>
#include <deque>
#include <random>
#include <vector>
#include "video_core/renderer_gx2/vertex/inplace.h"

using namespace GX2::InPlace;

namespace {

struct FakeGpu {
    std::uint64_t submitted = 0, retired = 0, hangs = 0;
    std::deque<std::pair<std::uint64_t, std::uint32_t>> reads; // (retires with, slot)
    std::mt19937* rng = nullptr;
    std::uint32_t retire_div = 3; // retires on 1 in retire_div ticks (the GPU lag)

    std::uint64_t LastSubmitted() const { return submitted; }
    std::uint64_t Retired() const { return retired; }
    void Flush() { submitted++; }
    void Wait(std::int64_t t) {
        if (static_cast<std::uint64_t>(t) > submitted) {
            hangs++; // GX2WaitTimeStamp on an unsubmitted timestamp never returns
            return;
        }
        RetireUpTo(static_cast<std::uint64_t>(t));
    }
    void RetireUpTo(std::uint64_t t) {
        if (t > retired)
            retired = t;
        while (!reads.empty() && reads.front().first <= retired)
            reads.pop_front();
    }
    void Draw(std::uint32_t slot) { reads.emplace_back(submitted + 1, slot); }
    bool Busy(std::uint32_t slot) const {
        for (auto& [t, s] : reads)
            if (s == slot && t > retired)
                return true;
        return false;
    }
    void Tick() { // the GPU progresses; the CPU submits now and then
        if ((*rng)() % 4 == 0)
            Flush();
        if (retired < submitted && (*rng)() % retire_div == 0)
            RetireUpTo(retired + 1 + (*rng)() % (submitted - retired));
    }
};

struct RingCounts {
    std::uint64_t steps = 0, waits = 0, needless = 0, stale = 0, hang = 0, order = 0;
};

template <class Ring, std::uint32_t N>
RingCounts RunRing(std::uint32_t seed) {
    std::mt19937 rng(seed);
    FakeGpu gpu;
    gpu.rng = &rng;
    Ring ring;
    RingCounts c;
    for (int i = 0; i < 200000; i++) {
        gpu.Tick();
        for (std::uint32_t d = rng() % 4; d; d--)
            gpu.Draw(ring.cur);
        if (rng() % 3 == 0) { // a LUT changed: next slot, then written
            const std::uint32_t before = ring.cur;
            const std::uint32_t next = (before + 1) % N;
            const bool busy = gpu.Busy(next) || (next == before);
            const std::uint64_t hangs = gpu.hangs;
            const bool waited = ring.Advance(gpu);
            c.steps++;
            c.waits += waited;
            c.needless += waited && !busy;
            c.hang += gpu.hangs != hangs;
            c.order += ring.cur != next;
            c.stale += gpu.Busy(ring.cur); // the CPU writes it now
        }
    }
    return c;
}

// Planted ring bugs
template <std::uint32_t N>
struct RingNoPlusOne : FenceRing<N> {
    template <class Gpu>
    bool Advance(Gpu& gpu) {
        this->fence[this->cur] = static_cast<std::int64_t>(gpu.LastSubmitted());
        this->cur = (this->cur + 1) % N;
        return FenceRing<N>::WaitFor(gpu, this->fence[this->cur]);
    }
};
template <std::uint32_t N>
struct RingNoFlush : FenceRing<N> {
    template <class Gpu>
    bool Advance(Gpu& gpu) {
        this->fence[this->cur] = static_cast<std::int64_t>(gpu.LastSubmitted()) + 1;
        this->cur = (this->cur + 1) % N;
        const std::int64_t f = this->fence[this->cur];
        if (f == 0 || static_cast<std::int64_t>(gpu.Retired()) >= f)
            return false;
        gpu.Wait(f);
        return true;
    }
};
template <std::uint32_t N>
struct RingRetiredOffByOne : FenceRing<N> {
    template <class Gpu>
    bool Advance(Gpu& gpu) {
        this->fence[this->cur] = static_cast<std::int64_t>(gpu.LastSubmitted()) + 1;
        this->cur = (this->cur + 1) % N;
        const std::int64_t f = this->fence[this->cur];
        if (f == 0 || static_cast<std::int64_t>(gpu.Retired()) + 1 >= f)
            return false;
        if (f > static_cast<std::int64_t>(gpu.LastSubmitted()))
            gpu.Flush();
        gpu.Wait(f);
        return true;
    }
};

bool RingBad(const RingCounts& c) { return c.stale || c.hang || c.order; }

struct LruCounts {
    std::uint64_t uses = 0, hits = 0, bad = 0, stale = 0, hang = 0;
};

// Lru: Use(key, gpu, fenced) -> Pick; entries / size as FencedLru
template <class Lru, std::uint32_t Max>
LruCounts RunLru(std::uint32_t seed) {
    std::mt19937 rng(seed);
    FakeGpu gpu;
    gpu.rng = &rng;
    gpu.retire_div = 24; // a slow GPU: evicted textures may still have readers
    Lru lru;
    LruCounts c;
    std::vector<std::uint64_t> recent; // keys by last use, most recent last
    for (int i = 0; i < 200000; i++) {
        gpu.Tick();
        if (lru.current >= 0)
            for (std::uint32_t d = rng() % 4; d; d--)
                gpu.Draw(static_cast<std::uint32_t>(lru.current));
        if (rng() % 8 == 0)
            continue;
        // keys from a working set a bit larger than the cache, so it evicts
        const std::uint64_t key = 1000 + rng() % (Max + 4);
        bool known = false;
        for (std::uint32_t k = 0; k < lru.size; k++)
            known |= lru.entries[k].key == key;
        std::uint64_t lru_key = 0;
        if (!known && lru.size == Max) {
            for (auto it = recent.begin(); it != recent.end(); ++it) {
                bool in = false;
                for (std::uint32_t k = 0; k < lru.size; k++)
                    in |= lru.entries[k].key == *it;
                if (in) {
                    lru_key = *it;
                    break;
                }
            }
        }
        const std::uint64_t hangs = gpu.hangs;
        const auto pick = lru.Use(key, gpu, true);
        c.uses++;
        c.hang += gpu.hangs != hangs;
        if (pick.index >= Max || lru.size > Max || lru.entries[pick.index].key != key)
            c.bad++;
        if (known) {
            c.hits++;
            c.bad += pick.created || pick.rewrite || pick.waited;
        } else if (lru.size < Max || pick.created) {
            c.bad += !pick.created;
        } else {
            c.bad += !pick.rewrite;
            if (lru_key) { // the evicted texture must be the least recently used key's
                bool gone = true;
                for (std::uint32_t k = 0; k < lru.size; k++)
                    gone &= lru.entries[k].key != lru_key;
                c.bad += !gone;
            }
        }
        if ((pick.created || pick.rewrite) && gpu.Busy(pick.index))
            c.stale++; // the CPU writes it now
        std::erase(recent, key);
        recent.push_back(key);
    }
    return c;
}

// Planted LRU bugs (FencedLru with one change each)
template <std::uint32_t Max, int Bug>
struct LruMutant : FencedLru<Max> {
    using Base = FencedLru<Max>;
    template <class Gpu>
    typename Base::Pick Use(std::uint64_t key, Gpu& gpu, bool fenced) {
        auto& e = this->entries;
        this->clock++;
        typename Base::Pick pick{0, false, false, false};
        std::int32_t hit = -1;
        for (std::uint32_t i = 0; i < this->size; i++)
            if (e[i].key == key)
                hit = static_cast<std::int32_t>(i);
        if (hit < 0 && this->size < Max) {
            hit = static_cast<std::int32_t>(this->size++);
            e[hit] = typename Base::Entry{key, 0, 0};
            pick.created = true;
        } else if (hit < 0) {
            hit = 0;
            for (std::uint32_t i = 1; i < this->size; i++)
                if (Bug == 2 ? e[i].last_use > e[hit].last_use : e[i].last_use < e[hit].last_use)
                    hit = static_cast<std::int32_t>(i);
            if (fenced && Bug != 0)
                pick.waited = FenceRing<1>::WaitFor(gpu, e[hit].fence);
            e[hit].key = key;
            pick.rewrite = true;
        }
        e[hit].last_use = this->clock;
        if (Bug != 1 && this->current >= 0 && this->current != hit)
            e[this->current].fence = static_cast<std::int64_t>(gpu.LastSubmitted()) + 1;
        this->current = hit;
        pick.index = static_cast<std::uint32_t>(hit);
        return pick;
    }
};

bool LruBad(const LruCounts& c) { return c.bad || c.stale || c.hang; }

} // namespace

static int Run() {
    constexpr std::uint32_t N = 4, Max = 16;
    RingCounts rc{};
    for (std::uint32_t seed = 1; seed <= 4; seed++) {
        const auto c = RunRing<FenceRing<N>, N>(seed);
        rc.steps += c.steps, rc.waits += c.waits, rc.needless += c.needless;
        rc.stale += c.stale, rc.hang += c.hang, rc.order += c.order;
    }
    // A 1-slot ring (the gx2_lut WaitFor helper) and a 2-slot ring too
    const auto r1 = RunRing<FenceRing<1>, 1>(9);
    const auto r2 = RunRing<FenceRing<2>, 2>(9);
    rc.stale += r1.stale + r2.stale, rc.hang += r1.hang + r2.hang, rc.order += r1.order + r2.order;

    LruCounts lc{};
    for (std::uint32_t seed = 1; seed <= 4; seed++) {
        const auto c = RunLru<FencedLru<Max>, Max>(seed);
        lc.uses += c.uses, lc.hits += c.hits, lc.bad += c.bad, lc.stale += c.stale, lc.hang += c.hang;
    }
    const auto l2 = RunLru<FencedLru<2>, 2>(5);
    lc.bad += l2.bad, lc.stale += l2.stale, lc.hang += l2.hang;

    int caught = 0, total = 0, mask = 0;
    const auto expect = [&](bool caught_it) { // mask: the mutants that were not caught
        mask |= !caught_it << total++;
        caught += caught_it;
    };
    expect(RingBad(RunRing<RingNoPlusOne<N>, N>(3)));
    expect(RingBad(RunRing<RingNoFlush<N>, N>(3)));
    expect(RingBad(RunRing<RingRetiredOffByOne<N>, N>(3)));
    expect(LruBad(RunLru<LruMutant<Max, 0>, Max>(3)));  // no wait on rewrite
    expect(LruBad(RunLru<LruMutant<Max, 1>, Max>(3)));  // no fence on leaving
    expect(LruBad(RunLru<LruMutant<Max, 2>, Max>(3)));  // evicts the most recent
    expect(!LruBad(RunLru<LruMutant<Max, 3>, Max>(3))); // control: == FencedLru

    std::printf("result lutring steps=%llu waits=%llu needless=%llu stale=%llu hang=%llu order=%llu "
                "lru_uses=%llu hits=%llu lru_bad=%llu lru_stale=%llu lru_hang=%llu mutants_caught=%d/%d missed_mask=%x\n",
                (unsigned long long)rc.steps, (unsigned long long)rc.waits,
                (unsigned long long)rc.needless, (unsigned long long)rc.stale,
                (unsigned long long)rc.hang, (unsigned long long)rc.order,
                (unsigned long long)lc.uses, (unsigned long long)lc.hits, (unsigned long long)lc.bad,
                (unsigned long long)lc.stale, (unsigned long long)lc.hang, caught, total, mask);
    return (RingBad(rc) || LruBad(lc) || caught != total) ? 1 : 0;
}

TEST_CASE("gx2 LUT ring and LRU: no stale entry, no hang, order kept", "[gx2][lutring]") {
    REQUIRE(Run() == 0);
}
