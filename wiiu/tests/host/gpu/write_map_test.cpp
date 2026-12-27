// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// core/wiiu/pagemarks/write_map.h: the pages the GPU may write. FCRAM as before; vrammap (exp5) adds
// VRAM pages, all marked at start, cleared only after a CPU read waited for the GPU thread, and the
// current render targets marked again for every queued list.
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "core/wiiu/pagemarks/write_map.h"

using namespace VideoCore::GpuWriteMap;

namespace {
constexpr PAddr kFcram = FcramBase, kVram = VramBase;
constexpr u32 kPage = 1u << PageBits;

void Reset() {
    for (auto& w : bits)
        w.store(0);
    for (auto& w : vram_bits)
        w.store(0);
    for (auto& t : target)
        t.store(0);
    for (auto& s : spans)
        s.store(0);
    vram_map = false;
    exact = false;
    inv_exact = false;
    enabled = true;
    disabled.store(false);
}

// A PICA command list (little-endian words): one register write per pair
std::vector<u32> List(std::initializer_list<std::pair<u32, u32>> writes) {
    std::vector<u32> w;
    for (const auto& [id, value] : writes) {
        w.push_back(value);
        w.push_back(id | (0xFu << 16)); // mask 0xF, no extra, not consecutive
    }
    if constexpr (std::endian::native == std::endian::big)
        for (u32& v : w)
            v = ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | (v >> 24);
    return w;
}
} // namespace

TEST_CASE("write map: FCRAM pages are marked and cleared whole", "[gpu][writemap]") {
    Reset();
    CHECK_FALSE(MayBeWritten(kFcram + 0x5000, 4));
    Mark(kFcram + 0x5010, 0x20);
    CHECK(MayBeWritten(kFcram + 0x5ff0, 4));
    CHECK_FALSE(MayBeWritten(kFcram + 0x6000, 4));
    Clear(kFcram + 0x5800, kPage); // no whole page inside
    CHECK(MayBeWritten(kFcram + 0x5000, 4));
    Clear(kFcram + 0x5000, kPage);
    CHECK_FALSE(MayBeWritten(kFcram + 0x5000, 4));
}

TEST_CASE("write map: without vrammap VRAM always counts as written", "[gpu][writemap]") {
    Reset();
    CHECK(MayBeWritten(kVram + 0x1000, 4));
    Clear(kVram, VramSize);
    CHECK(MayBeWritten(kVram + 0x1000, 4));
    CheckDirty(kVram + 0x1000, 4); // no backstop for VRAM
    CHECK_FALSE(disabled.load());
}

TEST_CASE("write map: vrammap starts marked, a sync clears whole pages", "[gpu][writemap][vrammap]") {
    Reset();
    EnableVramMap();
    for (u32 p = 0; p < VramPages; p += 97)
        CHECK(MayBeWritten(kVram + p * kPage, 4));
    CHECK(MayBeWritten(kVram + VramSize - 4, 4));
    Clear(kVram + 0x2000, 4); // a 4-byte read: no whole page
    CHECK(MayBeWritten(kVram + 0x2000, 4));
    Clear(kVram + 0x2000, kPage);
    CHECK_FALSE(MayBeWritten(kVram + 0x2000, 4));
    CHECK_FALSE(MayBeWritten(kVram + 0x2ffc, 4));
    CHECK(MayBeWritten(kVram + 0x1ffc, 4));
    CHECK(MayBeWritten(kVram + 0x3000, 4));
    CHECK(MayBeWritten(kVram + 0x2ffc, 8)); // runs into a marked page
    Mark(kVram + 0x2100, 4);
    CHECK(MayBeWritten(kVram + 0x2000, 4));
    CHECK_FALSE(MayBeWritten(kFcram, 4)); // FCRAM untouched
}

TEST_CASE("write map: vrammap render targets stay marked for later lists", "[gpu][writemap][vrammap]") {
    Reset();
    EnableVramMap();
    Clear(kVram, VramSize);
    CHECK_FALSE(MayBeWritten(kVram + 0x100000, 4));
    const auto list = List({{0x11D, (kVram + 0x100000) >> 3}, {0x11C, (kVram + 0x300000) >> 3}});
    ScanCommandList(0, static_cast<u32>(list.size() * 4), [&](PAddr, u32) { return list.data(); });
    CHECK(MayBeWritten(kVram + 0x100000, 4));
    CHECK(MayBeWritten(kVram + 0x300000, 4));
    CHECK(target[1].load() == kVram + 0x100000);
    CHECK(target[0].load() == kVram + 0x300000);
    Clear(kVram, VramSize); // CPU read synced every page
    CHECK_FALSE(MayBeWritten(kVram + 0x100000, 4));
    MarkTargets(); // a later list that draws without setting the targets
    CHECK(MayBeWritten(kVram + 0x100000, 4));
    CHECK(MayBeWritten(kVram + 0x300000, 4));
    CHECK_FALSE(MayBeWritten(kVram + 0x80000, 4)); // below both targets
}

TEST_CASE("write map: MarkTargets does nothing without vrammap", "[gpu][writemap][vrammap]") {
    Reset();
    MarkTarget(0x11D, kFcram + 0x10000);
    Clear(kFcram, 0x01000000);
    MarkTargets();
    CHECK_FALSE(MayBeWritten(kFcram + 0x10000, 4)); // only marked when the list set it
}

TEST_CASE("write map: vrammap backstop turns the map off for an unmarked dirty VRAM page",
          "[gpu][writemap][vrammap]") {
    Reset();
    EnableVramMap();
    Clear(kVram + 0x4000, kPage);
    CheckDirty(kVram + 0x3000, 4); // marked: fine
    CHECK_FALSE(disabled.load());
    CheckDirty(kVram + 0x4000, 4);
    CHECK(disabled.load());
    CHECK(MayBeWritten(kVram + 0x4000, 4)); // off: everything counts as written
    Reset();
}

TEST_CASE("write map: markexact keeps the marked bytes of a page", "[gpu][writemap][markexact]") {
    Reset();
    exact = true;
    // a 400x240 RGB565 screen buffer ending 0x460 bytes into a page (SM3DL)
    const PAddr buf = kFcram + 0x95e660, end = buf + 400 * 240 * 2;
    REQUIRE((end & (kPage - 1)) == 0x460);
    Mark(buf, 400 * 240 * 2);
    const PAddr page = end & ~(kPage - 1);
    CHECK(MayBeWritten(page, 4));
    CHECK(MayBeWritten(page + 0x45c, 4));
    CHECK(MayBeWritten(page + 0x45e, 4)); // straddles the end
    CHECK_FALSE(MayBeWritten(page + 0x460, 4));
    CHECK_FALSE(MayBeWritten(page + 0x800, 0x100));
    CHECK(MayBeWritten(buf, 4));
    CHECK(MayBeWritten(buf + 0x10000, 4)); // a middle page: whole
    // the first page: from 0x660 on
    const PAddr first = buf & ~(kPage - 1);
    CHECK_FALSE(MayBeWritten(first + 0x100, 4));
    CHECK(MayBeWritten(first + 0x660, 4));
    // a mark inside the page grows the cheaper piece (here the head: 0x5b0 bytes against 0x600)
    Mark(page + 0xa00, 0x10);
    CHECK(MayBeWritten(page + 0x800, 4));
    CHECK_FALSE(MayBeWritten(page + 0xa10, 4));
    // clear resets the span; a new mark starts fresh
    Clear(page, kPage);
    CHECK_FALSE(MayBeWritten(page, 4));
    Mark(page + 0xf00, 0x100);
    CHECK_FALSE(MayBeWritten(page, 4));
    CHECK(MayBeWritten(page + 0xf00, 4));
    Reset();
}

TEST_CASE("write map: markexact keeps the data between two buffers on a page", "[gpu][writemap][markexact]") {
    Reset();
    exact = true;
    // SM3DL: a display transfer ends 0x9a0 into the page, the next buffer starts at 0xc00, and the
    // game reads its own data at 0x9b0-0xa1c
    const PAddr page = kFcram + 0x900000;
    Mark(page - 0x25800 + 0x9a0, 0x25800);
    Mark(page + 0xc00, 0x10000);
    CHECK(MayBeWritten(page + 0x99c, 4));
    CHECK_FALSE(MayBeWritten(page + 0x9b0, 4));
    CHECK_FALSE(MayBeWritten(page + 0x9b0, 0x6c));
    CHECK_FALSE(MayBeWritten(page + 0xbfc, 4));
    CHECK(MayBeWritten(page + 0xbfe, 4)); // straddles the start of the second
    CHECK(MayBeWritten(page + 0x900, 0x400)); // spans the gap
    // in the other order the record is the same
    Clear(page, kPage);
    Mark(page + 0xc00, 0x10000);
    Mark(page - 0x25800 + 0x9a0, 0x25800);
    CHECK_FALSE(MayBeWritten(page + 0x9b0, 4));
    // a mark inside the gap grows the cheaper piece: the tail here (0xc00 - 0xb80 < 0xb90 - 0x9a0)
    Mark(page + 0xb80, 0x10);
    CHECK_FALSE(MayBeWritten(page + 0x9b0, 4));
    CHECK(MayBeWritten(page + 0xb80, 4));
    CHECK(MayBeWritten(page + 0xba0, 4)); // conservative: the tail now starts at 0xb80
    // a whole-page mark covers everything
    Mark(page, kPage);
    CHECK(MayBeWritten(page + 0x9b0, 4));
    Reset();
}

TEST_CASE("write map: without markexact a marked page is written throughout", "[gpu][writemap][markexact]") {
    Reset();
    Mark(kFcram + 0x95e660, 400 * 240 * 2);
    CHECK(MayBeWritten(kFcram + 0x98d800, 4));
    CHECK(TransferBytesPerPixel(2u << 12) == 4);
}

TEST_CASE("write map: markexact display transfer bytes per pixel", "[gpu][writemap][markexact]") {
    Reset();
    exact = true;
    CHECK(TransferBytesPerPixel(0u << 12) == 4);
    CHECK(TransferBytesPerPixel(1u << 12) == 3);
    CHECK(TransferBytesPerPixel(2u << 12) == 2);
    CHECK(TransferBytesPerPixel(3u << 12) == 2);
    CHECK(TransferBytesPerPixel(4u << 12) == 2);
    CHECK(TransferBytesPerPixel(7u << 12) == 4);
    CHECK(TransferBytesPerPixel((2u << 12) | 8) == 4); // texture-copy mode: generous
    Reset();
}

// markwords (exp5): Mark sets the map a 32-page word at a time and skips words / spans already set.
// The map it leaves must equal the per-page path's for any sequence of marks.
namespace {
struct Snapshot {
    std::vector<u32> fcram, vram, span;
    bool operator==(const Snapshot&) const = default;
};
Snapshot Take() {
    Snapshot s;
    for (auto& w : bits)
        s.fcram.push_back(w.load());
    for (auto& w : vram_bits)
        s.vram.push_back(w.load());
    for (auto& w : spans)
        s.span.push_back(w.load());
    return s;
}
struct MarkOp {
    PAddr addr;
    u32 size;
};
// Random marks: render-target sized, page-straddling, sub-page, word-edge and region-edge ranges
std::vector<MarkOp> RandomMarks(u32 seed, u32 count) {
    u32 x = seed * 2654435761u + 1;
    const auto next = [&] {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return x;
    };
    std::vector<MarkOp> ops;
    for (u32 i = 0; i < count; i++) {
        const u32 kind = next() % 8;
        const bool vram = next() % 3 == 0;
        const PAddr base = vram ? kVram : kFcram;
        const u32 span = vram ? VramSize : 0x01000000; // FCRAM: the first 16 MB is enough
        PAddr addr = base + next() % span;
        u32 size;
        switch (kind) {
        case 0: size = 4u << 20; break;                                  // a render target
        case 1: size = 400 * 240 * 2; break;                             // a screen buffer
        case 2: size = 1 + next() % kPage; break;                        // inside a page or two
        case 3: addr = base + (next() % (span / kPage / 32)) * 32 * kPage; // word start
                size = (1 + next() % 64) * kPage; break;
        case 4: addr = base + ((next() % (span / kPage / 32)) * 32 + 31) * kPage + next() % kPage;
                size = 1 + next() % (3 * kPage); break;                  // across a word edge
        case 5: addr = base + span - 1 - next() % (2 * kPage); size = 1 + next() % (8 * kPage); break; // region end
        case 6: size = 0; break;
        default: size = 1 + next() % (40 * kPage); break;
        }
        ops.push_back({addr, size});
    }
    return ops;
}
Snapshot RunMarks(const std::vector<MarkOp>& ops, bool words, bool exact_on, bool vram_on) {
    Reset();
    exact = exact_on;
    vram_map = vram_on;
    mark_words = words;
    for (const auto& op : ops)
        Mark(op.addr, op.size);
    Snapshot s = Take();
    mark_words = false;
    Reset();
    return s;
}
} // namespace

TEST_CASE("write map: markwords leaves the same map as page-at-a-time marks", "[gpu][writemap][markwords]") {
    u32 runs = 0;
    for (u32 seed = 1; seed <= 24; seed++) {
        const auto ops = RandomMarks(seed, 60);
        for (u32 mode = 0; mode < 4; mode++) {
            const bool ex = mode & 1, vr = mode & 2;
            INFO("seed " << seed << " exact " << ex << " vrammap " << vr);
            const Snapshot ref = RunMarks(ops, false, ex, vr);
            const Snapshot got = RunMarks(ops, true, ex, vr);
            CHECK(got.fcram == ref.fcram);
            CHECK(got.vram == ref.vram);
            CHECK(got.span == ref.span);
            runs++;
        }
    }
    CHECK(runs == 96);
}

TEST_CASE("write map: markwords directed word edges", "[gpu][writemap][markwords]") {
    // one page, a whole word, a word and one page each side, the last page of FCRAM
    const std::vector<MarkOp> ops{{kFcram + 31 * kPage, kPage},       {kFcram + 32 * kPage, 32 * kPage},
                                  {kFcram + 95 * kPage, 34 * kPage},  {kFcram + FcramSize - kPage, kPage},
                                  {kFcram + 0x10, 0x20},              {kFcram + 0x800, 3 * kPage},
                                  {kFcram + 0x800, 3 * kPage}};       // again: already set
    for (u32 mode = 0; mode < 4; mode++) {
        const Snapshot ref = RunMarks(ops, false, mode & 1, mode & 2);
        const Snapshot got = RunMarks(ops, true, mode & 1, mode & 2);
        CHECK(got == ref);
    }
    // and it marks what it should: page 31 through 128, not 30 or 129
    Reset();
    mark_words = true;
    Mark(kFcram + 31 * kPage, kPage);
    Mark(kFcram + 32 * kPage, 32 * kPage);
    Mark(kFcram + 95 * kPage, 34 * kPage);
    CHECK(MayBeWritten(kFcram + 31 * kPage, 4));
    CHECK(MayBeWritten(kFcram + 128 * kPage + kPage - 4, 4));
    CHECK_FALSE(MayBeWritten(kFcram + 30 * kPage, 4));
    CHECK_FALSE(MayBeWritten(kFcram + 129 * kPage, 4));
    mark_words = false;
    Reset();
}

// Exp7 borderfix (Pokemon Ultra Moon, console Exp6: black / shaking edge columns on the screens). The two
// bottom-screen buffers (240x320 RGB8, 0x38400 bytes) sit 0x100 apart: A ends 0x880 into a page, B
// starts 0x980 into it, and the game's CPU writes land between them. MayBeWritten (markexact) says the
// GPU doesn't write there, so asyncinv queued an invalidation of the whole page: the rasterizer cache
// dropped the GPU's unflushed last rows of A and first rows of B and reloaded them from memory (black).
TEST_CASE("write map: asyncinv range keeps the screen buffers around a CPU write", "[gpu][writemap][invexact]") {
    Reset();
    exact = true;
    constexpr u32 kBuf = 240 * 320 * 3;
    const PAddr a = kFcram + 0x3438480, b = kFcram + 0x3470980; // as in the console run bc8 / bc7
    REQUIRE(a + kBuf + 0x100 == b);
    Mark(a, kBuf, "display transfer");
    Mark(b, kBuf, "display transfer");
    const PAddr page = b & ~(kPage - 1);
    const PAddr cpu = page + 0x900; // the gap: 0x880-0x980
    REQUIRE_FALSE(MayBeWritten(cpu, 4)); // the async path

    SECTION("whole page without invexact (the bug: the range covers bytes of both buffers)") {
        const InvRange r = AsyncInvRange(cpu, 4);
        CHECK(r.lo == page);
        CHECK(r.hi == page + kPage);
        CHECK(MayBeWritten(r.lo, r.hi - r.lo));
    }
    SECTION("invexact: only the gap") {
        inv_exact = true;
        const InvRange r = AsyncInvRange(cpu, 4);
        CHECK(r.lo == page + 0x880);
        CHECK(r.hi == page + 0x980);
        CHECK(r.lo <= cpu);
        CHECK(r.hi >= cpu + 4);
        CHECK_FALSE(MayBeWritten(r.lo, r.hi - r.lo));
        // the whole gap at once
        const InvRange g = AsyncInvRange(page + 0x880, 0x100);
        CHECK(g.lo == page + 0x880);
        CHECK(g.hi == page + 0x980);
    }
    SECTION("invexact: unmarked pages stay whole, also across pages") {
        inv_exact = true;
        const PAddr free = kFcram + 0x5000000;
        InvRange r = AsyncInvRange(free + 0x10, 4);
        CHECK(r.lo == free);
        CHECK(r.hi == free + kPage);
        r = AsyncInvRange(free + 0xff0, 0x20); // two pages
        CHECK(r.lo == free);
        CHECK(r.hi == free + 2 * kPage);
    }
    SECTION("invexact: a write from the gap onto an unmarked next page") {
        inv_exact = true;
        // only A on its last page; the page after it is free
        Reset();
        exact = true;
        inv_exact = true;
        Mark(a, kBuf);
        const PAddr end = a + kBuf; // 0x880 into the page
        const PAddr pg = end & ~(kPage - 1);
        REQUIRE_FALSE(MayBeWritten(pg + 0xff0, 0x20));
        const InvRange r = AsyncInvRange(pg + 0xff0, 0x20);
        CHECK(r.lo == pg + 0x880);
        CHECK(r.hi == pg + 2 * kPage);
        CHECK_FALSE(MayBeWritten(r.lo, r.hi - r.lo));
    }
    SECTION("invexact without markexact: whole pages") {
        inv_exact = true;
        exact = false;
        const InvRange r = AsyncInvRange(cpu, 4);
        CHECK(r.lo == page);
        CHECK(r.hi == page + kPage);
    }
    Reset();
}
