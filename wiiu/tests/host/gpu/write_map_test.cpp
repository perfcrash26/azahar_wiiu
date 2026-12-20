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
