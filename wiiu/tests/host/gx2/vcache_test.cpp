// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of vertex/vcache.h (Exp7 vcache): hits only on identical bytes, a changed array
// gets a new buffer (never rewritten in place), buffers are freed only after their readers retire,
// the budget holds (live + pending), keys changing twice in a row are skipped for a while, the
// vcachemb clamp; and a random model run (contents, budget, frees) against a fake GPU. vcacheidx: the
// index copies (host / rebased), made buffers (output kept, guest bytes compared), a model with both paths.
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).

#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cstdlib>
#include <map>
#include <random>
#include <vector>
#include "video_core/renderer_gx2/vertex/inplace.h"
#include "video_core/renderer_gx2/vertex/vcache.h"

using namespace GX2::VCache;

namespace {
struct FakeGpu {
    std::uint64_t submitted = 0, retired = 0;
    std::uint64_t LastSubmitted() const { return submitted; }
    std::uint64_t Retired() const { return retired; }
    void Submit() { submitted++; }
    void RetireAll() { retired = submitted; }
};

// Tracks every buffer: the newest fence a draw bound it at, and frees only after that retired
struct FakeMem {
    FakeGpu& gpu;
    std::map<std::uint8_t*, std::uint32_t> live;
    std::map<std::uint8_t*, std::uint64_t> bound; // buffer -> fence of its last reader
    std::uint32_t live_bytes = 0, frees = 0;
    bool early_free = false, fail = false;
    explicit FakeMem(FakeGpu& g) : gpu{g} {}
    ~FakeMem() {
        for (auto& [p, n] : live)
            std::free(p);
    }
    std::uint8_t* Alloc(std::uint32_t n) {
        if (fail)
            return nullptr;
        auto* p = static_cast<std::uint8_t*>(std::malloc(n));
        std::memset(p, 0xCD, n);
        live[p] = n;
        live_bytes += n;
        return p;
    }
    void Free(std::uint8_t* p) {
        REQUIRE(live.count(p) == 1);
        auto b = bound.find(p);
        if (b != bound.end() && b->second > gpu.retired)
            early_free = true;
        if (b != bound.end())
            bound.erase(b);
        live_bytes -= live[p];
        live.erase(p);
        frees++;
        std::free(p);
    }
    void Bind(std::uint8_t* p) { bound[p] = gpu.submitted + 1; }
};

using TestCache = Cache<FakeMem, FakeGpu>;

std::vector<std::uint8_t> Bytes(std::uint32_t n, std::uint8_t seed) {
    std::vector<std::uint8_t> v(n);
    for (std::uint32_t i = 0; i < n; i++)
        v[i] = static_cast<std::uint8_t>(seed + i * 7);
    return v;
}
} // namespace

TEST_CASE("vcache: first use writes, same bytes hit the same buffer", "[vcache]") {
    FakeGpu gpu;
    FakeMem mem(gpu);
    TestCache c(mem, gpu, 1 << 20);
    auto a = Bytes(100, 1);
    const Key k{0x20000000, 100, 20};
    Use u1 = c.Get(k, a.data());
    REQUIRE(u1.buffer);
    REQUIRE(u1.written);
    REQUIRE(std::memcmp(u1.buffer, a.data(), 100) == 0);
    for (std::uint32_t i = 100; i < 100 + kTail; i++)
        REQUIRE(u1.buffer[i] == 0);
    gpu.Submit();
    Use u2 = c.Get(k, a.data());
    REQUIRE(u2.buffer == u1.buffer);
    REQUIRE_FALSE(u2.written);
    REQUIRE(c.stats.hits == 1);
    REQUIRE(c.stats.writes_new == 1);
    REQUIRE(c.stats.hit_bytes == 100);
}

TEST_CASE("vcache: address, size and stride all make the key", "[vcache]") {
    FakeGpu gpu;
    FakeMem mem(gpu);
    TestCache c(mem, gpu, 1 << 20);
    auto a = Bytes(64, 3);
    REQUIRE(c.Get({0x1000, 64, 16}, a.data()).written);
    REQUIRE(c.Get({0x1000, 64, 32}, a.data()).written);
    REQUIRE(c.Get({0x1000, 48, 16}, a.data()).written);
    REQUIRE(c.Get({0x1040, 64, 16}, a.data()).written);
    REQUIRE(c.Entries() == 4);
    REQUIRE_FALSE(c.Get({0x1000, 64, 32}, a.data()).written);
}

TEST_CASE("vcache: a change gets a new buffer; the old one is freed after its readers retire", "[vcache]") {
    FakeGpu gpu;
    FakeMem mem(gpu);
    TestCache c(mem, gpu, 1 << 20);
    const Key k{0x3000, 256, 32};
    auto a = Bytes(256, 1), b = Bytes(256, 2);
    Use u1 = c.Get(k, a.data());
    mem.Bind(u1.buffer);
    Use u2 = c.Get(k, b.data()); // same submission: the old buffer is still read
    REQUIRE(u2.written);
    REQUIRE(u2.buffer != u1.buffer);
    REQUIRE(std::memcmp(u2.buffer, b.data(), 256) == 0);
    REQUIRE(std::memcmp(u1.buffer, a.data(), 256) == 0); // never rewritten
    REQUIRE(mem.live.count(u1.buffer) == 1);
    REQUIRE(c.PendingBytes() > 0);
    gpu.Submit();
    c.Reclaim();
    REQUIRE(mem.live.count(u1.buffer) == 1); // submitted, not retired
    gpu.RetireAll();
    c.Reclaim();
    REQUIRE(mem.live.count(u1.buffer) == 0);
    REQUIRE(c.PendingBytes() == 0);
    REQUIRE_FALSE(mem.early_free);
}

TEST_CASE("vcache: a key changing twice in a row is copied as before for a while", "[vcache]") {
    FakeGpu gpu;
    FakeMem mem(gpu);
    TestCache c(mem, gpu, 1 << 20);
    const Key k{0x4000, 32, 16};
    std::uint8_t seed = 0;
    auto next = [&] { return Bytes(32, ++seed); };
    REQUIRE(c.Get(k, next().data()).written); // new
    REQUIRE(c.Get(k, next().data()).written); // changed once
    REQUIRE(c.Get(k, next().data()).buffer == nullptr); // changed twice: dynamic
    for (std::uint32_t i = 0; i < kDynamicSkips; i++)
        REQUIRE(c.Get(k, next().data()).buffer == nullptr);
    REQUIRE(c.stats.bypass_dynamic == kDynamicSkips + 1);
    auto same = next();
    REQUIRE(c.Get(k, same.data()).written); // tried again
    REQUIRE_FALSE(c.Get(k, same.data()).written);
}

TEST_CASE("vcache: a full budget evicts retired entries, never waits, never frees early", "[vcache]") {
    FakeGpu gpu;
    FakeMem mem(gpu);
    const std::uint32_t budget = 16 * 1024;
    TestCache c(mem, gpu, budget);
    std::vector<std::vector<std::uint8_t>> data;
    for (int i = 0; i < 8; i++)
        data.push_back(Bytes(1000, static_cast<std::uint8_t>(i)));
    // 8 x 1024 = 8 KB live; all bound in submission 1
    for (int i = 0; i < 8; i++)
        mem.Bind(c.Get({0x10000u + i * 0x1000u, 1000, 20}, data[i].data()).buffer);
    REQUIRE(c.LiveBytes() == 8 * 1024);
    // the next 8 fit (16 KB); the 17th does not, and nothing has retired: copied as before
    for (int i = 0; i < 8; i++)
        REQUIRE(c.Get({0x20000u + i * 0x1000u, 1000, 20}, data[i].data()).written);
    REQUIRE(c.Get({0x30000, 1000, 20}, data[0].data()).buffer == nullptr);
    REQUIRE(c.stats.bypass_full == 1);
    REQUIRE(mem.live_bytes <= budget);
    // once retired, the least recently used goes
    gpu.Submit();
    gpu.RetireAll();
    REQUIRE(c.Get({0x30000, 1000, 20}, data[0].data()).written);
    REQUIRE(c.stats.evictions >= 1);
    REQUIRE(mem.live_bytes <= budget);
    REQUIRE_FALSE(mem.early_free);
}

TEST_CASE("vcache: arrays over a quarter of the budget and failed allocations copy as before", "[vcache]") {
    FakeGpu gpu;
    FakeMem mem(gpu);
    TestCache c(mem, gpu, 64 * 1024);
    auto big = Bytes(17 * 1024, 1);
    REQUIRE(c.Get({0x5000, 17 * 1024, 16}, big.data()).buffer == nullptr);
    mem.fail = true;
    auto small = Bytes(64, 1);
    REQUIRE(c.Get({0x6000, 64, 16}, small.data()).buffer == nullptr);
    mem.fail = false;
    REQUIRE(c.Get({0x6000, 64, 16}, small.data()).written);
    REQUIRE(c.stats.bypass_full == 2);
}

TEST_CASE("vcache: vcachemb clamps", "[vcache]") {
    REQUIRE(BudgetBytes(24) == 24u << 20);
    REQUIRE(BudgetBytes(4) == 4u << 20);
    REQUIRE(BudgetBytes(64) == 64u << 20);
    REQUIRE(BudgetBytes(3) == kDefaultMiB << 20);
    REQUIRE(BudgetBytes(65) == kDefaultMiB << 20);
    REQUIRE(BudgetBytes(-1) == kDefaultMiB << 20);
}

TEST_CASE("vcache: random model (contents, budget, no early frees)", "[vcache]") {
    std::mt19937 rng(7);
    for (int round = 0; round < 20; round++) {
        FakeGpu gpu;
        FakeMem mem(gpu);
        const std::uint32_t budget = (32 + (rng() % 96)) * 1024;
        TestCache c(mem, gpu, budget);
        struct Array {
            Key key;
            std::vector<std::uint8_t> bytes;
        };
        std::vector<Array> arrays;
        for (int i = 0; i < 40; i++) {
            const std::uint32_t size = 4 + rng() % 6000;
            arrays.push_back({{0x20000000u + static_cast<std::uint32_t>(i) * 0x2000u, size, 4u + rng() % 60},
                              Bytes(size, static_cast<std::uint8_t>(rng()))});
        }
        for (int step = 0; step < 4000; step++) {
            Array& a = arrays[rng() % arrays.size()];
            if (rng() % 10 == 0) // the CPU rewrites it
                a.bytes[rng() % a.bytes.size()] ^= static_cast<std::uint8_t>(1 + rng() % 255);
            Use u = c.Get(a.key, a.bytes.data());
            if (u.buffer) {
                REQUIRE(std::memcmp(u.buffer, a.bytes.data(), a.key.size) == 0);
                mem.Bind(u.buffer);
            }
            REQUIRE(mem.live_bytes <= budget);
            REQUIRE(c.LiveBytes() + c.PendingBytes() == mem.live_bytes);
            if (rng() % 8 == 0)
                gpu.Submit();
            if (rng() % 16 == 0 && gpu.retired < gpu.submitted)
                gpu.retired += 1 + rng() % (gpu.submitted - gpu.retired);
        }
        REQUIRE_FALSE(mem.early_free);
        REQUIRE(c.stats.hits > 0);
    }
}

// ---- vcacheidx: index buffers (GetMade) ----

namespace {
// What draw.cpp makes of guest indices for a layout (InPlace::HostIndices / RebasedIndices)
std::vector<std::uint8_t> MakeIndices(const std::vector<std::uint8_t>& src, bool u16, std::uint32_t layout,
                                      std::uint32_t base) {
    const std::uint32_t count = static_cast<std::uint32_t>(src.size()) / (u16 ? 2 : 1);
    const bool wide = layout == kIndexRebased32;
    std::vector<std::uint8_t> out(count * (wide ? 4 : 2));
    if (layout == kIndexHost)
        GX2::InPlace::HostIndices(reinterpret_cast<std::uint16_t*>(out.data()), src.data(), count, u16);
    else
        GX2::InPlace::RebasedIndices(out.data(), src.data(), count, u16, base, wide, nullptr);
    return out;
}

std::uint32_t MinIndex(const std::vector<std::uint8_t>& src, bool u16) {
    std::uint32_t m = ~0u;
    for (std::size_t k = 0; k < src.size() / (u16 ? 2 : 1); k++)
        m = std::min<std::uint32_t>(m, u16 ? (src[2 * k] | (src[2 * k + 1] << 8)) : src[k]);
    return m;
}
} // namespace

TEST_CASE("vcacheidx: index copies (host u16, rebased u16 / u32) match the old loop", "[vcache]") {
    // the old DrawIndexedRebased loop, inline
    const std::vector<std::uint8_t> src{0x10, 0x01, 0x12, 0x01, 0x11, 0x01, 0xFF, 0xFF};
    std::vector<std::uint8_t> host(8), r16(8), r32(16);
    GX2::InPlace::HostIndices(reinterpret_cast<std::uint16_t*>(host.data()), src.data(), 4, true);
    GX2::InPlace::RebasedIndices(r16.data(), src.data(), 4, true, 0x110, false, nullptr);
    GX2::InPlace::RebasedIndices(r32.data(), src.data(), 4, true, 0x110, true, nullptr);
    for (std::uint32_t k = 0; k < 4; k++) {
        const std::uint32_t index = static_cast<std::uint32_t>(src[2 * k] | (src[2 * k + 1] << 8));
        REQUIRE(reinterpret_cast<std::uint16_t*>(host.data())[k] == index);
        REQUIRE(reinterpret_cast<std::uint16_t*>(r16.data())[k] == static_cast<std::uint16_t>(index - 0x110));
        REQUIRE(reinterpret_cast<std::uint32_t*>(r32.data())[k] == index - 0x110);
    }
    const std::uint32_t compact[3] = {2, 0, 1};
    std::vector<std::uint8_t> g(6);
    GX2::InPlace::RebasedIndices(g.data(), src.data(), 3, true, 0x110, false, compact);
    REQUIRE(reinterpret_cast<std::uint16_t*>(g.data())[0] == 2);
    REQUIRE(reinterpret_cast<std::uint16_t*>(g.data())[2] == 1);
    const std::vector<std::uint8_t> s8{5, 9, 7};
    std::vector<std::uint8_t> h8(6);
    GX2::InPlace::RebasedIndices(h8.data(), s8.data(), 3, false, 5, false, nullptr);
    REQUIRE(reinterpret_cast<std::uint16_t*>(h8.data())[1] == 4);
}

TEST_CASE("vcacheidx: a made buffer holds the output, a hit compares the guest bytes", "[vcache]") {
    FakeGpu gpu;
    FakeMem mem(gpu);
    TestCache c(mem, gpu, 1 << 20);
    std::vector<std::uint8_t> src{3, 0, 4, 0, 5, 0, 4, 0, 3, 0, 6, 0};
    const Key k{0x30001000, 12, 2, kIndexRebased16, 3};
    auto fill = [&](std::uint8_t* out) { GX2::InPlace::RebasedIndices(out, src.data(), 6, true, 3, false, nullptr); };
    Use u1 = c.GetMade(k, src.data(), 12, fill);
    REQUIRE(u1.written);
    const auto want = MakeIndices(src, true, kIndexRebased16, 3);
    REQUIRE(std::memcmp(u1.buffer, want.data(), 12) == 0);
    for (std::uint32_t i = 12; i < 12 + kTail; i++)
        REQUIRE(u1.buffer[i] == 0);
    gpu.Submit();
    Use u2 = c.GetMade(k, src.data(), 12, fill);
    REQUIRE(u2.buffer == u1.buffer);
    REQUIRE_FALSE(u2.written);
    REQUIRE(c.index_stats.hits == 1);
    REQUIRE(c.index_stats.writes_new == 1);
    REQUIRE(c.stats.hits == 0); // vertex stats untouched
    REQUIRE(c.stats.writes_new == 0);
    // the output equals the guest bytes for none of these; a guest change is seen, not the output
    src[0] = 7;
    Use u3 = c.GetMade(k, src.data(), 12, fill);
    REQUIRE(u3.written);
    REQUIRE(u3.buffer != u1.buffer);
    REQUIRE(std::memcmp(u1.buffer, want.data(), 12) == 0); // the old one is never rewritten
    REQUIRE(c.index_stats.writes_changed == 1);
    // layout and base are part of the key: same address and bytes, another output
    REQUIRE(c.GetMade({0x30001000, 12, 2, kIndexRebased16, 4}, src.data(), 12, fill).written);
    REQUIRE(c.GetMade({0x30001000, 12, 2, kIndexHost, 3}, src.data(), 12, fill).written);
    REQUIRE(c.GetMade({0x30001000, 12, 2, kIndexRebased32, 3}, src.data(), 24, fill).written);
    REQUIRE(c.Get({0x30001000, 12, 2}, src.data()).written);
    REQUIRE(c.Entries() == 5);
    REQUIRE_FALSE(mem.early_free);
}

TEST_CASE("vcacheidx: random model, index and vertex entries sharing one budget", "[vcache]") {
    std::mt19937 rng(11);
    for (int round = 0; round < 20; round++) {
        FakeGpu gpu;
        FakeMem mem(gpu);
        const std::uint32_t budget = (32 + (rng() % 96)) * 1024;
        TestCache c(mem, gpu, budget);
        struct Array {
            std::uint32_t addr;
            bool index, u16;
            std::uint32_t layout;
            std::vector<std::uint8_t> bytes;
        };
        std::vector<Array> arrays;
        for (int i = 0; i < 48; i++) {
            Array a{0x20000000u + static_cast<std::uint32_t>(i) * 0x4000u, i % 2 == 0, rng() % 3 != 0,
                    1 + static_cast<std::uint32_t>(rng() % 3), {}};
            const std::uint32_t n = 1 + rng() % 3000;
            a.bytes.resize(a.index ? n * (a.u16 ? 2 : 1) : n);
            for (auto& b : a.bytes)
                b = static_cast<std::uint8_t>(rng() % (a.index && a.u16 ? 4 : 256)); // small u16 indices, high bytes 0..3
            arrays.push_back(std::move(a));
        }
        for (int step = 0; step < 4000; step++) {
            Array& a = arrays[rng() % arrays.size()];
            if (rng() % 10 == 0) // the CPU rewrites it
                a.bytes[rng() % a.bytes.size()] ^= static_cast<std::uint8_t>(1 + rng() % 3);
            const std::uint32_t size = static_cast<std::uint32_t>(a.bytes.size());
            Use u;
            std::vector<std::uint8_t> want;
            if (a.index) {
                // the draw's min comes from the indices (rebased) and is part of the key
                const std::uint32_t base = a.layout == kIndexHost ? 0 : MinIndex(a.bytes, a.u16);
                want = MakeIndices(a.bytes, a.u16, a.layout, base);
                const Key k{a.addr, size, a.u16 ? 2u : 1u, a.layout, base};
                u = c.GetMade(k, a.bytes.data(), static_cast<std::uint32_t>(want.size()),
                              [&](std::uint8_t* out) { std::memcpy(out, MakeIndices(a.bytes, a.u16, a.layout, base).data(), want.size()); });
            } else {
                want = a.bytes;
                u = c.Get({a.addr, size, 12}, a.bytes.data());
            }
            if (u.buffer) {
                REQUIRE(std::memcmp(u.buffer, want.data(), want.size()) == 0);
                for (std::uint32_t t = 0; t < kTail; t++)
                    REQUIRE(u.buffer[want.size() + t] == 0);
                mem.Bind(u.buffer);
            }
            REQUIRE(mem.live_bytes <= budget);
            REQUIRE(c.LiveBytes() + c.PendingBytes() == mem.live_bytes);
            if (rng() % 8 == 0)
                gpu.Submit();
            if (rng() % 16 == 0 && gpu.retired < gpu.submitted)
                gpu.retired += 1 + rng() % (gpu.submitted - gpu.retired);
        }
        REQUIRE_FALSE(mem.early_free);
        REQUIRE(c.stats.hits > 0);
        REQUIRE(c.index_stats.hits > 0);
    }
}
