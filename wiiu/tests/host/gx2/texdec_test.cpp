// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of texture/texdec.h (I2 gx2_texdecode): the C++ model of TEXDEC_PIXEL_SHADER (same
// integer steps, fed by the same uniform block) against Azahar's CPU upload codec,
// MortonCopy<true, format, converted = true> (texture_codec.h, what DecodeTexture runs), for the 12
// non-ETC formats x 12 sizes x 3 byte patterns. Linear row r of the CPU output = memory row
// height - 1 - r: the GPU pass maps viewport row r the same way (as the ETC1 pass, etcgpu).
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).
// Result line: result texdec configs=N texels=T bad=B (pass: B = 0).

#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <random>
#include <vector>
#include "video_core/rasterizer_cache/texture_codec.h"
#include "video_core/renderer_gx2/texture/texdec.h"

namespace {
using VideoCore::PixelFormat;

template <PixelFormat F>
void Cpu(u32 w, u32 h, std::vector<u8>& tiled, std::vector<u8>& linear) {
    VideoCore::MortonCopy<true, F, true>(w, h, 0, static_cast<u32>(tiled.size()) - 4, linear,
                                         std::span<u8>{tiled.data(), tiled.size() - 4});
}

void CpuDecode(unsigned f, u32 w, u32 h, std::vector<u8>& tiled, std::vector<u8>& linear) {
    switch (f) {
    case 0: return Cpu<PixelFormat::RGBA8>(w, h, tiled, linear);
    case 1: return Cpu<PixelFormat::RGB8>(w, h, tiled, linear);
    case 2: return Cpu<PixelFormat::RGB5A1>(w, h, tiled, linear);
    case 3: return Cpu<PixelFormat::RGB565>(w, h, tiled, linear);
    case 4: return Cpu<PixelFormat::RGBA4>(w, h, tiled, linear);
    case 5: return Cpu<PixelFormat::IA8>(w, h, tiled, linear);
    case 6: return Cpu<PixelFormat::RG8>(w, h, tiled, linear);
    case 7: return Cpu<PixelFormat::I8>(w, h, tiled, linear);
    case 8: return Cpu<PixelFormat::A8>(w, h, tiled, linear);
    case 9: return Cpu<PixelFormat::IA4>(w, h, tiled, linear);
    case 10: return Cpu<PixelFormat::I4>(w, h, tiled, linear);
    case 11: return Cpu<PixelFormat::A4>(w, h, tiled, linear);
    }
}
} // namespace

static int Run() {
    const u32 sizes[][2] = {{8, 8},    {16, 8},   {8, 16},   {24, 40},   {32, 32},  {64, 64},
                            {128, 128}, {256, 512}, {1024, 8}, {8, 1024}, {512, 256}, {136, 200}};
    std::mt19937 rng(7);
    u64 configs = 0, texels = 0, bad = 0;
    for (unsigned f = 0; f < 14; f++) {
        const GX2::TexDec::Params* p = GX2::TexDec::Find(f);
        if ((f < 12) != (p != nullptr)) {
            std::printf("format %u: table entry wrong\n", f);
            bad++;
        }
        if (!p)
            continue;
        for (const auto& sz : sizes) {
            const u32 w = sz[0], h = sz[1];
            const u32 bytes = w * h * p->bpp / 8;
            for (int pat = 0; pat < 3; pat++) {
                std::vector<u8> tiled(bytes + 4), linear(w * h * 4, 0xCD);
                for (u32 i = 0; i < bytes; i++)
                    tiled[i] = pat == 0 ? u8(rng()) : pat == 1 ? u8(i * 37 + (i >> 8)) : u8(i & 1 ? 0xFF : 0);
                CpuDecode(f, w, h, tiled, linear);
                float u[GX2::TexDec::kUniformFloats];
                GX2::TexDec::Uniforms(*p, w, h, u);
                u64 b = 0;
                for (u32 r = 0; r < h; r++)
                    for (u32 x = 0; x < w; x++) {
                        const auto c = GX2::TexDec::Texel(tiled.data(), u, int(x), int(h - 1 - r));
                        const u8* e = &linear[(r * w + x) * 4];
                        if (c[0] != e[0] || c[1] != e[1] || c[2] != e[2] || c[3] != e[3]) {
                            if (b++ == 0)
                                std::printf("format %u %ux%u pat %d: x %u row %u model %02x%02x%02x%02x "
                                            "cpu %02x%02x%02x%02x\n",
                                            f, w, h, pat, x, r, c[0], c[1], c[2], c[3], e[0], e[1],
                                            e[2], e[3]);
                        }
                    }
                configs++;
                texels += w * h;
                bad += b;
            }
        }
    }
    std::printf("result texdec configs=%llu texels=%llu bad=%llu\n", (unsigned long long)configs,
                (unsigned long long)texels, (unsigned long long)bad);
    return bad ? 1 : 0;
}

TEST_CASE("gx2 texdec: GPU decode model equals the CPU codec", "[gx2][texdec]") {
    REQUIRE(Run() == 0);
}
