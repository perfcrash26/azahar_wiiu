// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of vertex/inplace.h (I4 gx2_vtxinplace, I5 gx2_lutring):
//  1. place: random guest layouts (stride, base alignment, stream offsets, index ranges, u8 / u16
//     indices): every element GX2 fetches through the in-place binding with the guest's own indices
//     == the element the old path fetches (array copied from vertex min, indices rebased); the
//     binding never reads past its size; refusals only for the documented reasons.
//  2. fences: a fake GPU (submissions retire after a random lag, never early) with draws bound to
//     the current slot of a 4-slot ring: no slot is rewritten while a queued draw reads it, and no
//     wait is for a timestamp that was never submitted (would hang).
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).
// Result line: result inplace layouts=N fetches=F bad=B refused=R ring_steps=S stale=X hang=H

#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>
#include <deque>
#include <random>
#include <vector>
#include "video_core/renderer_gx2/vertex/inplace.h"

using namespace GX2::InPlace;

namespace {

struct FakeGpu {
    std::uint64_t submitted = 0, retired = 0;
    std::uint32_t queued_unsubmitted = 0; // draws in the open command buffer
    std::deque<std::pair<std::uint64_t, std::uint32_t>> pending; // (timestamp, slot read)
    std::vector<std::uint32_t> open_slots;                       // slots read by unsubmitted draws
    std::mt19937* rng = nullptr;
    std::uint64_t hangs = 0;

    std::uint64_t LastSubmitted() const { return submitted; }
    std::uint64_t Retired() const { return retired; }
    void Flush() {
        submitted++;
        for (auto s : open_slots)
            pending.emplace_back(submitted, s);
        open_slots.clear();
    }
    void Wait(std::int64_t t) {
        if (static_cast<std::uint64_t>(t) > submitted) {
            hangs++; // GX2WaitTimeStamp on an unsubmitted timestamp never returns
            return;
        }
        RetireUpTo(t);
    }
    void RetireUpTo(std::uint64_t t) {
        if (t > retired)
            retired = t;
        while (!pending.empty() && pending.front().first <= retired)
            pending.pop_front();
    }
    void Lag() { // the GPU makes some progress
        if (submitted > retired && ((*rng)() % 3) == 0)
            RetireUpTo(retired + 1 + (*rng)() % (submitted - retired));
    }
    bool Reads(std::uint32_t slot) const {
        for (auto& p : pending)
            if (p.second == slot)
                return true;
        for (auto s : open_slots)
            if (s == slot)
                return true;
        return false;
    }
};

} // namespace

static int Run() {
    std::mt19937 rng(12345);
    std::uint64_t layouts = 0, fetches = 0, bad = 0, refused = 0, wrong_refusal = 0;
    std::vector<std::uint8_t> guest(1 << 20);
    for (auto& b : guest)
        b = static_cast<std::uint8_t>(rng());
    for (int t = 0; t < 20000; t++) {
        const bool aligned = (rng() % 4) != 0; // mostly 4-byte layouts (the census has no other)
        const std::uint32_t stride = aligned ? 4 * (1 + rng() % 16) : 1 + rng() % 64;
        const std::uint32_t n = 1 + rng() % 4;
        std::uint32_t offs[12]{}, bytes[12]{};
        for (std::uint32_t s = 0; s < n; s++) {
            offs[s] = aligned ? 4 * (rng() % (stride / 4)) : rng() % stride;
            bytes[s] = 1 + rng() % std::min<std::uint32_t>(16, stride - offs[s]);
        }
        const bool u16 = rng() & 1;
        const std::uint32_t lim = u16 ? 4000 : 256;
        const std::uint32_t count = 1 + rng() % 300;
        std::vector<std::uint8_t> idx(count * (u16 ? 2 : 1));
        const std::uint32_t lo = rng() % lim, span = 1 + rng() % (lim - lo);
        std::uint32_t min = 0xFFFF, max = 0;
        for (std::uint32_t k = 0; k < count; k++) {
            const std::uint32_t i = lo + rng() % span;
            if (u16) {
                idx[2 * k] = static_cast<std::uint8_t>(i);
                idx[2 * k + 1] = static_cast<std::uint8_t>(i >> 8);
            } else {
                idx[k] = static_cast<std::uint8_t>(i);
            }
            min = std::min(min, i);
            max = std::max(max, i);
        }
        if (std::uint64_t{max + 1} * stride + 4096 > guest.size())
            continue;
        const std::uint32_t base_off = 64 + (aligned ? 4 * (rng() % 32) : rng() % 128); // vertex 0
        const std::uintptr_t p0 = reinterpret_cast<std::uintptr_t>(guest.data()) + base_off;
        const std::uintptr_t pmin = p0 + std::uintptr_t{min} * stride;
        const Binding b = Place(p0, pmin, min, max, stride, offs, n, 64);
        layouts++;
        if (!b.ok) {
            refused++;
            bool reason = (stride & 3) || (p0 & 3);
            for (std::uint32_t s = 0; s < n; s++)
                reason |= (offs[s] & 3) != 0;
            wrong_refusal += !reason;
            continue;
        }
        if ((b.base & 63) != 0 || b.delta >= 64)
            bad++;
        // the old path: vertices min..max copied, indices rebased
        std::vector<std::uint8_t> copy(guest.begin() + base_off + min * stride,
                                       guest.begin() + base_off + (max + 1) * stride);
        std::vector<std::uint16_t> host(count);
        HostIndices(host.data(), idx.data(), count, u16);
        for (std::uint32_t k = 0; k < count; k++) {
            const std::uint32_t i = u16 ? (idx[2 * k] | idx[2 * k + 1] << 8) : idx[k];
            if (host[k] != i)
                bad++;
            for (std::uint32_t s = 0; s < n; s++) {
                const std::uintptr_t a = Fetch(b, host[k], stride, offs[s]);
                if (a + bytes[s] > b.base + b.size)
                    bad++; // read past the binding
                const std::uint8_t* oldp = copy.data() + (i - min) * stride + offs[s];
                if (std::memcmp(reinterpret_cast<const void*>(a), oldp, bytes[s]) != 0)
                    bad++;
                fetches++;
            }
        }
    }
    // contiguity: a pmin that is not p0 + min * stride is refused
    {
        std::uint32_t o = 0;
        if (Place(4096, 4096 + 7 * 16 + 4, 7, 9, 16, &o, 1, 64).ok)
            bad++;
    }

    // fences
    FakeGpu gpu;
    gpu.rng = &rng;
    FenceRing<4> ring;
    std::uint64_t steps = 0, stale = 0, waits = 0;
    for (int t = 0; t < 200000; t++) {
        const std::uint32_t op = rng() % 10;
        if (op < 6) {
            gpu.open_slots.push_back(ring.cur); // a draw binds the current slot
        } else if (op < 8) {
            gpu.Flush();
        } else {
            waits += ring.Advance(gpu);
            steps++;
            if (gpu.Reads(ring.cur))
                stale++; // the slot about to be rewritten is still read by queued work
        }
        gpu.Lag();
    }
    std::printf("result inplace layouts=%llu fetches=%llu bad=%llu refused=%llu wrong_refusal=%llu "
                "ring_steps=%llu waits=%llu stale=%llu hang=%llu\n",
                (unsigned long long)layouts, (unsigned long long)fetches, (unsigned long long)bad,
                (unsigned long long)refused, (unsigned long long)wrong_refusal,
                (unsigned long long)steps, (unsigned long long)waits, (unsigned long long)stale,
                (unsigned long long)gpu.hangs);
    return bad || wrong_refusal || stale || gpu.hangs ? 1 : 0;
}

TEST_CASE("gx2 in place: bound ranges and fetches", "[gx2][inplace]") {
    REQUIRE(Run() == 0);
}
