// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// I2 gx2_texdecode: every non-ETC PICA texture format decoded from its guest (Morton-tiled) bytes by
// one GX2 draw (TextureRuntime::DecodeOnGpu, TEXDEC_PIXEL_SHADER), in place of the CPU codec
// (texture_codec.h DecodePixel / DecodePixel4 + MortonCopy) and the row upload. Port of gxlab
// citra-int k1a "bits" route (glsl/bitpix.glsl + pixfmt.glsl + morton.glsl, texfmt3ds.h): the pixel
// is a little-endian 4 / 8 / 16 / 24 / 32-bit value, fields sh / n expanded by bit replication
// (= Common::Color::ConvertNTo8), output channel c = field sel[c] (4 = 0, 5 = 255).
// No GX2 types: the x86 test (wiiu/tests/host/gx2/texdec_test.cpp) checks TexDecTexel, the C++ model of the
// shader's integer math, against Azahar's own MortonCopy<true, format, true> for every format.
#pragma once

#include <array>
#include <cstdint>
#include <cstring>

namespace GX2::TexDec {

struct Params {
    int bpp;       // bits a pixel
    int sh[4];     // field shifts
    int n[4];      // field widths (0 = unused)
    int sel[4];    // R G B A from field 0-3, 4 = 0, 5 = 255
};

// Indexed by VideoCore::PixelFormat (0 RGBA8 .. 11 A4); bpp 0 = not on this route (ETC1 12, ETC1A4 13)
constexpr Params kParams[14] = {
    {32, {24, 16, 8, 0}, {8, 8, 8, 8}, {0, 1, 2, 3}}, // RGBA8: bytes A B G R
    {24, {16, 8, 0, 0}, {8, 8, 8, 0}, {0, 1, 2, 5}},  // RGB8: bytes B G R
    {16, {11, 6, 1, 0}, {5, 5, 5, 1}, {0, 1, 2, 3}},  // RGB5A1
    {16, {11, 5, 0, 0}, {5, 6, 5, 0}, {0, 1, 2, 5}},  // RGB565
    {16, {12, 8, 4, 0}, {4, 4, 4, 4}, {0, 1, 2, 3}},  // RGBA4
    {16, {8, 0, 0, 0}, {8, 8, 0, 0}, {0, 0, 0, 1}},   // IA8: bytes A I
    {16, {8, 0, 0, 0}, {8, 8, 0, 0}, {0, 1, 4, 5}},   // RG8 (HILO8): R = byte 1
    {8, {0, 0, 0, 0}, {8, 0, 0, 0}, {0, 0, 0, 5}},    // I8
    {8, {0, 0, 0, 0}, {8, 0, 0, 0}, {4, 4, 4, 0}},    // A8
    {8, {4, 0, 0, 0}, {4, 4, 0, 0}, {0, 0, 0, 1}},    // IA4: I high nibble
    {4, {0, 0, 0, 0}, {4, 0, 0, 0}, {0, 0, 0, 5}},    // I4: even pixel = low nibble
    {4, {0, 0, 0, 0}, {4, 0, 0, 0}, {4, 4, 4, 0}},    // A4
    {0, {}, {}, {}},                                  // ETC1 (etcgpu)
    {0, {}, {}, {}},                                  // ETC1A4 (etcgpu)
};

inline const Params* Find(unsigned pixel_format) {
    return pixel_format < 14 && kParams[pixel_format].bpp ? &kParams[pixel_format] : nullptr;
}

/// Upload routing (gx2_texdecode, gx2_texdec_linear, gx2_texdecode_mask): the GPU decode reads 8x8
/// tiles, so a linear surface (e.g. a GSP screen capture) decodes on the CPU unless linear_cpu is off.
struct Routing {
    bool gpu_decode;   // gx2_texdecode
    bool linear_cpu;   // gx2_texdec_linear
    unsigned mask;     // gx2_texdecode_mask: bit per pixel format
};
/// The format's table entry when this level decodes on the GPU, else nullptr (CPU decode).
inline const Params* GpuDecode(const Routing& r, unsigned pixel_format, bool tiled) {
    if (!r.gpu_decode || (r.linear_cpu && !tiled))
        return nullptr;
    const Params* p = Find(pixel_format);
    return p && (r.mask >> pixel_format & 1) ? p : nullptr;
}

// Uniform block (std140, 8 vec4): size (width, height, bpp, 0), field shifts, field widths, then one
// one-hot field selector row per output channel R G B A, then a constant per channel (sel 4 = 0,
// 5 = 255): channel c = dot(row c, fields) + const c. Small integers as floats (exact).
constexpr unsigned kUniformFloats = 32;
inline void Uniforms(const Params& p, unsigned width, unsigned height, float out[kUniformFloats]) {
    for (unsigned i = 0; i < kUniformFloats; i++)
        out[i] = 0.0f;
    out[0] = float(width), out[1] = float(height), out[2] = float(p.bpp);
    for (int i = 0; i < 4; i++) {
        out[4 + i] = float(p.sh[i]);
        out[8 + i] = float(p.n[i]);
        if (p.sel[i] < 4)
            out[12 + 4 * i + p.sel[i]] = 1.0f;
        else
            out[28 + i] = p.sel[i] == 5 ? 255.0f : 0.0f;
    }
}

// --- C++ model of TEXDEC_PIXEL_SHADER (same integer steps, 32-bit two's complement) ---------
inline int Morton8(int x, int y) {
    return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) |
           ((y & 4) << 3);
}
inline int Word(const std::uint8_t* data, int w) {
    const std::uint8_t* b = data + 4 * w;
    return int(std::uint32_t(b[0]) | std::uint32_t(b[1]) << 8 | std::uint32_t(b[2]) << 16 |
               std::uint32_t(b[3]) << 24);
}
inline int Expand(int v, int n) {
    // n == 0 unused field: 255; n == 1: 0 / 255; else bit replication (n 4..8)
    return n == 0 ? 255 : n == 1 ? v * 255 : (v << (8 - n)) | (v >> (2 * n - 8));
}
// Texel (x, y) of a texture, y = memory row (tile row y >> 3), from the level's bytes (one spare
// word readable past the end) and the uniform block u (Uniforms), step by step as the shader
inline std::array<std::uint8_t, 4> Texel(const std::uint8_t* data, const float u[kUniformFloats],
                                         int x, int y) {
    const int width = int(u[0]), bpp = int(u[2]);
    const int pix = ((((y >> 3) * (width >> 3)) + (x >> 3)) << 6) | Morton8(x & 7, y & 7);
    const int bit = pix * bpp;
    const int byte = bit >> 3;
    const int s = ((byte & 3) << 3) + (bit & 7);
    const int w0 = Word(data, byte >> 2);
    const int w1 = Word(data, (byte >> 2) + 1);
    // s = 0: w0; else the 32 bits from bit s of w0:w1 (>> is arithmetic: mask)
    const int v32 = s == 0 ? w0 : ((w0 >> (s & 31)) & int((1u << ((32 - s) & 31)) - 1u)) |
                                      int(std::uint32_t(w1) << ((32 - s) & 31));
    const int v = bpp == 32 ? v32 : v32 & ((1 << (bpp & 31)) - 1);
    float f[4];
    for (int i = 0; i < 4; i++) {
        const int n = int(u[8 + i]);
        f[i] = float(Expand((v >> int(u[4 + i])) & ((1 << n) - 1), n));
    }
    std::array<std::uint8_t, 4> c{};
    for (int i = 0; i < 4; i++) {
        const float* row = u + 12 + 4 * i;
        c[i] = std::uint8_t(row[0] * f[0] + row[1] * f[1] + row[2] * f[2] + row[3] * f[3] + u[28 + i]);
    }
    return c;
}

} // namespace GX2::TexDec
