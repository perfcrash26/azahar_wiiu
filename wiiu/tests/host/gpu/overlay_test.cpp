// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// video_core/wiiu/gpu_thread/overlay_rules.h: which GPU thread copy of guest vertex data a draw reads (ovlrange) and
// which threads read the copies (ovlhelpers). The ovlrange fix: two draws of one array, each with its
// own copy; the short copy of the first must not serve the longer range of the second (SM3DL stretched
// geometry).
#include <memory>
#include <catch2/catch_test_macros.hpp>
#include "video_core/wiiu/gpu_thread/overlay_rules.h"

using namespace VideoCore::Overlay;

namespace {
struct Node {
    PAddr origin, start, end;
    std::unique_ptr<u8[]> data;
    Node* next;
};
Node Make(PAddr origin, PAddr start, PAddr end, Node* next) {
    return {origin, start, end, std::make_unique<u8[]>(end - start), next};
}
} // namespace

TEST_CASE("ovlrange: a copy serves a range only if it holds all of it", "[gpu][ovlrange]") {
    CHECK(Holds(0x1000, 0x1100, 0x1000, 0x100));
    CHECK(Holds(0x1000, 0x1100, 0x10F0, 0x10));
    CHECK_FALSE(Holds(0x1000, 0x1100, 0x1000, 0x101));
    CHECK_FALSE(Holds(0x1000, 0x1100, 0x10F0, 0x11));
    CHECK_FALSE(Holds(0x1000, 0x1100, 0x0FFF, 1));
    CHECK_FALSE(Holds(0x1000, 0x1100, 0x1100, 1));
}

TEST_CASE("ovlrange: the draw reads its own copy, not a shorter one of the same array", "[gpu][ovlrange]") {
    // newest first: draw A copied 0x100 bytes of the array at 0x1000, draw B 0x400 bytes of it
    Node b = Make(0x1000, 0x1000, 0x1400, nullptr);
    Node a = Make(0x1000, 0x1000, 0x1100, &b);
    CHECK(Find(&a, 0x1000, 0x400, true) == b.data.get());
    CHECK(Find(&a, 0x1000, 0x100, true) == a.data.get());
    CHECK(Find(&a, 0x1200, 0x10, true) == b.data.get() + 0x200);
    CHECK(Find(&a, 0x1000, 0x401, true) == nullptr); // no copy holds it: guest memory
    CHECK(Find(&a, 0x2000, 4, true) == nullptr);
}

TEST_CASE("ovlrange=0: the old rule (origin first, any copy holding addr)", "[gpu][ovlrange]") {
    Node b = Make(0x1000, 0x1000, 0x1400, nullptr);
    Node a = Make(0x1000, 0x1000, 0x1100, &b);
    CHECK(Find(&a, 0x1000, 0x400, false) == a.data.get());
    Node c = Make(0x0F00, 0x1040, 0x1080, nullptr); // gathered: base below the copied range
    CHECK(Find(&c, 0x0F00, 0x400, false) == c.data.get() - 0x140);
    CHECK(Find(&c, 0x1050, 0x400, false) == c.data.get() + 0x10);
}

TEST_CASE("ovlhelpers: the vertex workers see the copies", "[gpu][ovlhelpers]") {
    CHECK(ThreadSeesCopies(true, false, false));
    CHECK(ThreadSeesCopies(true, true, false));
    CHECK(ThreadSeesCopies(false, true, true));
    CHECK_FALSE(ThreadSeesCopies(false, true, false)); // not a vertex worker
    CHECK_FALSE(ThreadSeesCopies(false, false, true)); // ovlhelpers=0
}
