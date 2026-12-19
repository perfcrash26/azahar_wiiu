// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of diag/displaylist.h (I8 gx2_displaylists, the gxlab kdl record path) on a fake GX2
// command sink. A random draw stream (keys from a small set, so some repeat and some change; GX2
// syncs, PICA list ends) runs through the Recorder; the fake sink keeps the main command buffer and
// the display lists as word streams, and a fake GPU that executes called lists only after a lag.
// Checks:
//  1. segments: every draw's words reach the GPU exactly once, in the immediate order (main buffer
//     with each called list expanded in place == the immediate stream, packets and NOPs removed);
//     no list holds more than max_draws draws; a sync / list end leaves nothing open
//  2. sqcfg: the SQ packet (kSqIdleWords, idle form) sits before draw i of a list iff i is not the
//     list's first and its key (textures / VS / PS) differs from draw i-1's (Changes); before every
//     non-first draw (Every); never (Off); never outside a list
//  3. flush: every Begin is preceded by a Flush of the block from its start, covering every byte the
//     CPU wrote there since the last flush (pad words)
//  4. pad: every called list and the packet are 32-byte multiples at 32-byte aligned addresses, the
//     pad words are type-2 NOPs
//  5. fences: a block is never re-recorded while the fake GPU has not executed its last call; no
//     wait for a fence that was never submitted
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).
// Result line: result displaylist draws=N lists=L sq=S bad=B

#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <deque>
#include <random>
#include <vector>
#include "video_core/renderer_gx2/diag/displaylist.h"

namespace {

constexpr uint32_t kDrawTag = 0xD0000000u; // fake draw words: tag | draw index
constexpr uint32_t kStateTag = 0x50000000u;
int bad = 0;
#define CHECK(c, ...)                                                                              \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            if (bad < 20)                                                                          \
                std::printf("FAIL line %d: %s\n", __LINE__, #c);                                   \
            bad++;                                                                                 \
        }                                                                                          \
    } while (0)

struct FakeGpu {
    uint64_t submitted = 0, retired = 0;
};

struct FakeSink {
    uint8_t* arena = nullptr;
    uint32_t arena_bytes = 0, block = 0;
    std::vector<uint32_t> main;          // main command buffer; a call = 0xCA110000 | slot index
    std::vector<std::vector<uint32_t>> calls; // the words of each called list (as the GPU reads them)
    std::vector<uint8_t> dirty;          // CPU-written, not yet flushed bytes of the arena
    uint32_t* rec = nullptr;             // the open list (nullptr: commands go to main)
    uint32_t rec_n = 0, rec_cap = 0;
    bool flushed_before_begin = true;
    FakeGpu gpu;
    std::deque<std::pair<uint64_t, uint32_t>> inflight; // (fence, block) not yet executed
    std::vector<uint64_t> block_fence;
    bool hang = false, reuse_early = false;
    std::mt19937 rng{7};

    void Emit(uint32_t w) {
        if (rec) {
            if (rec_n * 4 + 4 > rec_cap) {
                std::printf("FAIL: list overflow\n");
                bad++;
                return;
            }
            rec[rec_n++] = w; // write-gathered: no dirty lines
        } else {
            main.push_back(w);
        }
    }
    uint32_t BlockOf(const void* p) const {
        return static_cast<uint32_t>((static_cast<const uint8_t*>(p) - arena) / block);
    }
    // the CPU writes pad words: mark dirty
    void Flush(void* p, uint32_t n) {
        const size_t o = static_cast<uint8_t*>(p) - arena;
        for (size_t i = o; i < o + n && i < arena_bytes; i++)
            dirty[i] = 0;
    }
    void Begin(void* p, uint32_t cap) {
        CHECK(!rec);
        const size_t o = static_cast<uint8_t*>(p) - arena;
        CHECK(o % 32 == 0);
        for (size_t i = o; i < o + cap; i++)
            if (dirty[i])
                flushed_before_begin = false;
        // a re-recorded block must have been executed by the GPU
        const uint32_t b = BlockOf(p);
        if (block_fence[b] && gpu.retired < block_fence[b])
            reuse_early = true;
        rec = static_cast<uint32_t*>(p);
        rec_n = 0;
        rec_cap = cap;
    }
    uint32_t End(void* p) {
        CHECK(rec == p);
        // GX2 may end on any word: leave 1-7 words short of a 32-byte multiple at random
        rec = nullptr;
        return rec_n * 4;
    }
    void Call(const void* p, uint32_t n) {
        CHECK(!rec);
        CHECK(n % 32 == 0);
        CHECK(reinterpret_cast<uintptr_t>(p) % 32 == 0);
        const uint32_t* w = static_cast<const uint32_t*>(p);
        // the pad words the CPU wrote must be flushed (else the GPU reads stale memory)
        const size_t o = static_cast<const uint8_t*>(p) - arena;
        for (size_t i = o; i < o + n; i++)
            CHECK(!dirty[i]);
        calls.emplace_back(w, w + n / 4);
        main.push_back(0xCA110000u | static_cast<uint32_t>(calls.size() - 1));
        inflight.emplace_back(gpu.submitted + 1, BlockOf(p));
        block_fence[BlockOf(p)] = gpu.submitted + 1;
    }
    void Copy(const void* p, uint32_t n) {
        CHECK(rec != nullptr); // the packet only inside a list
        CHECK(n % 32 == 0 && reinterpret_cast<uintptr_t>(p) % 32 == 0);
        const uint32_t* w = static_cast<const uint32_t*>(p);
        for (uint32_t i = 0; i < n / 4; i++)
            Emit(w[i]);
    }
    uint64_t Fence() {
        return gpu.submitted + 1;
    }
    bool Done(uint64_t f) {
        return gpu.retired >= f;
    }
    void Wait(uint64_t f) {
        if (f > gpu.submitted)
            Submit(); // the flush the console side does first
        if (f > gpu.submitted)
            hang = true;
        gpu.retired = std::max(gpu.retired, f);
    }
    void Submit() {
        gpu.submitted++;
    }
    // GX2Flush + GPU progress: submissions retire after a random lag
    void Tick() {
        Submit();
        if (rng() % 3 == 0 && gpu.retired < gpu.submitted)
            gpu.retired++;
    }
};

struct Pad32Sink : FakeSink {
    // End leaves the size unaligned: the recorder pads (CPU writes, then a flush)
    uint32_t End(void* p) {
        const uint32_t n = FakeSink::End(p);
        // mark the bytes the recorder will write as dirty when it writes them: emulate by
        // marking the tail [n, pad32(n)) dirty now; the recorder must flush them before Call
        const size_t o = static_cast<uint8_t*>(p) - arena;
        for (size_t i = o + n; i < o + GX2DL::Pad32(n); i++)
            dirty[i] = 1;
        return n;
    }
};

int RunCase(GX2DL::SqMode mode, uint32_t max_draws, uint32_t seed, uint64_t& draws_total,
            uint64_t& lists_total, uint64_t& sq_total) {
    Pad32Sink s;
    constexpr uint32_t kBlock = 16384;
    std::vector<uint8_t> storage(GX2DL::Recorder<Pad32Sink>::kBlocks * kBlock + 32);
    uint8_t* arena = storage.data() + (32 - reinterpret_cast<uintptr_t>(storage.data()) % 32) % 32;
    s.arena = arena;
    s.block = kBlock;
    s.arena_bytes = GX2DL::Recorder<Pad32Sink>::kBlocks * kBlock;
    s.dirty.assign(s.arena_bytes, 1); // fresh heap memory: dirty until flushed
    s.block_fence.assign(GX2DL::Recorder<Pad32Sink>::kBlocks, 0);
    s.rng.seed(seed);
    alignas(32) uint32_t pkt[GX2DL::kSqPacketWords];
    GX2DL::BuildSqPacket(pkt);
    GX2DL::Recorder<Pad32Sink> r(s, arena, kBlock, pkt);
    r.sq_mode = mode;
    r.max_draws = max_draws;

    std::mt19937 rng(seed);
    std::vector<uint32_t> immediate; // the stream the immediate path would send
    std::vector<GX2DL::DrawKey> keys;
    const uint32_t n = 3000;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t ev = rng() % 100;
        if (ev < 6) { // a GX2 sync / context switch / clear: cut, then its own words in main
            r.Close(GX2DL::CutSync);
            CHECK(!r.IsOpen());
            s.Emit(0x5C000000u | i);
            immediate.push_back(0x5C000000u | i);
            s.Tick();
            continue;
        }
        if (ev < 9) { // PICA list end
            r.Close(GX2DL::CutListEnd);
            CHECK(!r.IsOpen());
            continue;
        }
        GX2DL::DrawKey k;
        const uint32_t pick = rng() % 4; // few distinct keys: repeats and changes both common
        k.w[0] = 0x1000 + pick;
        k.w[6] = 0x2000 + (pick & 1);
        k.w[7] = 0x3000 + (rng() % 8 == 0);
        keys.push_back(k);
        const uint32_t d = static_cast<uint32_t>(keys.size() - 1);
        r.BeforeDraw(k);
        CHECK(r.IsOpen());
        // the draw's state words + the draw (1-40 words: lists end on any word)
        const uint32_t words = 1 + rng() % 40;
        for (uint32_t w = 0; w < words; w++) {
            s.Emit(kStateTag | (d << 6) | w);
            immediate.push_back(kStateTag | (d << 6) | w);
        }
        s.Emit(kDrawTag | d);
        immediate.push_back(kDrawTag | d);
    }
    r.Close(GX2DL::CutListEnd);

    // 1 + 2: expand calls in place; check packet placement per list
    std::vector<uint32_t> seen;
    uint32_t packets = 0;
    for (const uint32_t w : s.main) {
        if ((w & 0xFFFF0000u) != 0xCA110000u) {
            seen.push_back(w);
            continue;
        }
        const auto& l = s.calls[w & 0xFFFF];
        int32_t prev = -1; // last draw in this list
        uint32_t list_draws = 0;
        bool pending_pkt = false;
        for (size_t i = 0; i < l.size(); i++) {
            const uint32_t x = l[i];
            if (x == GX2DL::kSqIdleWords[0] && i + 16 <= l.size()) {
                bool is_pkt = true;
                for (uint32_t j = 0; j < GX2DL::kSqPacketWords; j++)
                    is_pkt &= l[i + j] == (j < 12 ? GX2DL::kSqIdleWords[j] : GX2DL::kNop);
                CHECK(is_pkt);
                CHECK(prev >= 0); // never before a list's first draw
                pending_pkt = true;
                packets++;
                i += GX2DL::kSqPacketWords - 1;
                continue;
            }
            if (x == GX2DL::kNop) {
                // only as the tail pad
                for (size_t j = i; j < l.size(); j++)
                    CHECK(l[j] == GX2DL::kNop);
                CHECK(l.size() * 4 - i * 4 < 32);
                break;
            }
            if ((x & 0xF0000000u) == kStateTag && (x & 63) == 0) {
                // first state word of draw d: the packet decision
                const uint32_t d = (x >> 6) & 0x3FFFFF;
                const bool want = prev >= 0 && (mode == GX2DL::SqMode::Every ||
                                                (mode == GX2DL::SqMode::Changes &&
                                                 !(keys[d] == keys[prev])));
                CHECK(want == pending_pkt);
                pending_pkt = false;
            }
            if ((x & 0xF0000000u) == kDrawTag) {
                prev = static_cast<int32_t>(x & 0x0FFFFFFF);
                list_draws++;
            }
            seen.push_back(x);
        }
        CHECK(list_draws <= max_draws);
    }
    CHECK(seen == immediate);
    CHECK(s.flushed_before_begin);
    CHECK(!s.reuse_early);
    CHECK(!s.hang);
    CHECK(r.failed == 0);
    CHECK(packets == r.stats.sq);
    draws_total += r.stats.draws;
    lists_total += r.stats.lists;
    sq_total += r.stats.sq;
    return bad;
}

} // namespace

static int Run() {
    uint64_t draws = 0, lists = 0, sq = 0;
    // the packet itself: 12 words + 4 NOPs, 64 bytes
    uint32_t pkt[GX2DL::kSqPacketWords];
    GX2DL::BuildSqPacket(pkt);
    CHECK(GX2DL::kSqPacketWords == 16);
    for (uint32_t i = 12; i < 16; i++)
        CHECK(pkt[i] == GX2DL::kNop);
    CHECK(pkt[0] == 0xc0004600 && pkt[3] == 0x00008000 && pkt[4] == 0xc0066800);
    for (uint32_t seed = 1; seed <= 40; seed++)
        for (const auto mode : {GX2DL::SqMode::Changes, GX2DL::SqMode::Every, GX2DL::SqMode::Off})
            for (const uint32_t md : {1u, 4u, 32u})
                RunCase(mode, md, seed, draws, lists, sq);
    std::printf("result displaylist draws=%llu lists=%llu sq=%llu bad=%d\n",
                static_cast<unsigned long long>(draws), static_cast<unsigned long long>(lists),
                static_cast<unsigned long long>(sq), bad);
    return bad ? 1 : 0;
}

TEST_CASE("gx2 display list: recorded runs equal the direct draws", "[gx2][displaylist]") {
    REQUIRE(Run() == 0);
}
