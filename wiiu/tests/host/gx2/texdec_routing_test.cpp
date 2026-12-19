// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Upload routing of TextureRuntime::DecodeOnGpu (gx2_texdecode, gx2_texdec_linear, mask):
// GX2::TexDec::GpuDecode. The fix: a linear surface (ALBW's swkbd screen save area, RGB565)
// must not go to the tiled GPU decode.
#include <catch2/catch_test_macros.hpp>
#include "video_core/renderer_gx2/texture/texdec.h"

using GX2::TexDec::GpuDecode;
using GX2::TexDec::Routing;

namespace {
constexpr unsigned kRgb565 = 3, kEtc1 = 12;
constexpr unsigned kAll = 0xFFF;
} // namespace

TEST_CASE("texdec routing: linear surfaces decode on the CPU (gx2_texdec_linear)", "[gx2][texdec_linear]") {
    const Routing on{true, true, kAll};
    CHECK(GpuDecode(on, kRgb565, false) == nullptr);
    CHECK(GpuDecode(on, kRgb565, true) != nullptr);
    for (unsigned f = 0; f < 12; f++) {
        CHECK(GpuDecode(on, f, false) == nullptr);
        CHECK(GpuDecode(on, f, true) == GX2::TexDec::Find(f));
    }
}

TEST_CASE("texdec routing: gx2_texdec_linear=0 is the old rule", "[gx2][texdec_linear]") {
    const Routing old{true, false, kAll};
    CHECK(GpuDecode(old, kRgb565, false) != nullptr);
    CHECK(GpuDecode(old, kRgb565, true) != nullptr);
}

TEST_CASE("texdec routing: off, mask and formats without a GPU decode", "[gx2][texdec_linear]") {
    for (const bool tiled : {false, true}) {
        CHECK(GpuDecode({false, true, kAll}, kRgb565, tiled) == nullptr);
        CHECK(GpuDecode({false, false, kAll}, kRgb565, tiled) == nullptr);
    }
    const Routing no565{true, true, kAll & ~(1u << kRgb565)};
    CHECK(GpuDecode(no565, kRgb565, true) == nullptr);
    CHECK(GpuDecode(no565, 0, true) != nullptr);
    CHECK(GpuDecode({true, true, 0xFFFFFFFF}, kEtc1, true) == nullptr);
    CHECK(GpuDecode({true, true, 0xFFFFFFFF}, kEtc1 + 1, true) == nullptr);
    CHECK(GpuDecode({true, true, 0xFFFFFFFF}, 40, true) == nullptr);
}
