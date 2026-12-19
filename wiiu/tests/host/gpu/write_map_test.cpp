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
    vram_map = false;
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
