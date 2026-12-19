// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// video_core/wiiu/irq/irq_rules.h: fcramwait (a list / copy that writes FCRAM pages the rasterizer does
// not cache yet), copysrcwait (a copy that reads FCRAM), predcopywait (delivery waits for the copy).
#include <set>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "video_core/wiiu/irq/irq_rules.h"

using namespace VideoCore;
using namespace VideoCore::IrqRules;

namespace {
constexpr PAddr kFcram = GpuWriteMap::FcramBase, kVram = GpuWriteMap::VramBase;
constexpr u32 kPage = 1u << GpuWriteMap::PageBits;

// The rasterizer's page set: caches_all(a, n) = every page of [a, a + n) cached
struct Pages {
    std::set<u32> cached;
    bool operator()(PAddr a, u32 n) const {
        for (u32 p = a >> GpuWriteMap::PageBits; p <= (a + n - 1) >> GpuWriteMap::PageBits; p++)
            if (!cached.count(p))
                return false;
        return true;
    }
    void Cache(PAddr a, u32 n) {
        for (u32 p = a >> GpuWriteMap::PageBits; p <= (a + n - 1) >> GpuWriteMap::PageBits; p++)
            cached.insert(p);
    }
};
} // namespace

TEST_CASE("fcramwait: a write to FCRAM pages not cached yet waits", "[gpu][fcramwait]") {
    Pages pages;
    CHECK(WritesOpenFcram(kFcram + 0x1000, 0x2000, pages));
    pages.Cache(kFcram + 0x1000, 0x2000);
    CHECK_FALSE(WritesOpenFcram(kFcram + 0x1000, 0x2000, pages));
    CHECK(WritesOpenFcram(kFcram + 0x1000, 0x2000 + kPage, pages)); // one more page, not cached
    CHECK(WritesOpenFcram(kFcram + 0x0FFF, 0x10, pages));           // straddles into an open page
}

TEST_CASE("fcramwait: VRAM, empty writes and the end of FCRAM", "[gpu][fcramwait]") {
    Pages none;
    CHECK_FALSE(WritesOpenFcram(kVram, 0x1000, none));
    CHECK_FALSE(WritesOpenFcram(kFcram, 0, none));
    CHECK_FALSE(WritesOpenFcram(kFcram - 4, 0x100, none)); // starts below FCRAM
    // a write running past the end is clipped to FCRAM: only its FCRAM pages count
    Pages last;
    const PAddr end = kFcram + GpuWriteMap::FcramSize;
    last.Cache(end - kPage, kPage);
    CHECK_FALSE(WritesOpenFcram(end - kPage, 4 * kPage, last));
    CHECK_FALSE(WritesOpenFcram(end, 0x100, none));
}

TEST_CASE("fcramwait: a draw waits for either buffer, only when written", "[gpu][fcramwait]") {
    Pages pages;
    pages.Cache(kFcram, 0x10000);
    const FbWrite open_color{true, kFcram + 0x20000, 0x1000}, cached_color{true, kFcram, 0x1000};
    const FbWrite open_depth{true, kFcram + 0x40000, 0x1000}, vram_depth{true, kVram, 0x1000};
    CHECK(DrawWritesOpenFcram(open_color, vram_depth, pages));
    CHECK(DrawWritesOpenFcram(cached_color, open_depth, pages));
    CHECK_FALSE(DrawWritesOpenFcram(cached_color, vram_depth, pages));
    CHECK_FALSE(DrawWritesOpenFcram({false, open_color.addr, open_color.bytes},
                                    {false, open_depth.addr, open_depth.bytes}, pages));
}

TEST_CASE("copysrcwait: a copy from FCRAM waits, from VRAM not", "[gpu][copysrcwait]") {
    CHECK(CopySourceWaits(kFcram));
    CHECK(CopySourceWaits(kFcram + GpuWriteMap::FcramSize - 1));
    CHECK_FALSE(CopySourceWaits(kFcram + GpuWriteMap::FcramSize));
    CHECK_FALSE(CopySourceWaits(kVram));
    CHECK_FALSE(CopySourceWaits(kFcram - 1));
}

TEST_CASE("predcopywait: delivery waits while an earlier list is still being copied", "[gpu][predcopywait]") {
    CHECK(PredDeliveryWaits(true, true, 5, 5));
    CHECK(PredDeliveryWaits(true, true, 5, 9));
    CHECK_FALSE(PredDeliveryWaits(true, true, 6, 5)); // pending lists all newer than the interrupts
    CHECK_FALSE(PredDeliveryWaits(true, true, 0, 9)); // nothing pending
    CHECK_FALSE(PredDeliveryWaits(true, false, 5, 9)); // predcopywait=0
    CHECK_FALSE(PredDeliveryWaits(false, true, 5, 9)); // not lean: PredDrain covers it
}

TEST_CASE("predcopywait: the slot waited for is the newest one up to the interrupt", "[gpu][predcopywait]") {
    const std::vector<u64> pending{3, 7, 8, 12};
    const auto seq = [](u64 s) { return s; };
    CHECK(NewestSlotUpTo(pending, 2, seq) == 0);
    CHECK(NewestSlotUpTo(pending, 3, seq) == 3);
    CHECK(NewestSlotUpTo(pending, 9, seq) == 8);
    CHECK(NewestSlotUpTo(pending, 100, seq) == 12);
    CHECK(NewestSlotUpTo(std::vector<u64>{}, 100, seq) == 0);
}
