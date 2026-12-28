// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// y2rfast (Exp7; default on, y2rfast=0 turns it off): a faster, bit-exact Y2R conversion for the common case.
// Same output bytes as the reference (y2r_ref.h) for every configuration it accepts; Plan() sends the rest to the
// reference. Tests: wiiu/tests/host/core/y2r_fast_test.cpp.
//
// The arithmetic: the reference computes, per channel, clamp(((c0*Y + cV*V + cU*U) >> 3) + c5 + 0x18) >> 5).
// Nested floors by powers of two fold: floor((floor(a / 8) + k) / 32) = floor((a + 8k) / 256) for integer k. So each
// channel is (term(Y) + term(U, V)) >> 8, the terms come from 256-entry tables built once per coefficient set, the
// U / V terms once per pixel pair, and the clamp plus the packing into the output format is one more table per channel
// (indexed by the shifted sum, offset so the index is never negative). No multiplies per pixel, no intermediate tiles.
//
// Accepted: rotation none; input lines a multiple of 8; width a multiple of 8 up to 1024; every input format, output
// format and block alignment; source DMA units that divide each strip's data; output DMA units a multiple of the
// pixel size that divide each strip's output; coefficient sets whose sums stay within kMaxSpan table entries
// (the four standard sets need ~600). Everything else (rotations, partial last strips, odd DMA units: the reference
// then reads stale buffer bytes or runs past the unit) goes to the reference.

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>
#include "common/common_types.h"
#include "core/hle/service/cam/y2r_types.h"

namespace HW::Y2R::Fast {

using namespace Service::Y2R;

/// Why a conversion takes the reference (0 = the fast path)
enum class Path : u8 {
    Fast = 0,
    Rotation,  // rotation != none
    Lines,     // input lines not a multiple of 8 (or 0)
    Width,     // width not a multiple of 8, 0 or > 1024
    Format,    // unknown input / output format or block alignment
    SrcUnit,   // a source transfer unit does not divide the strip's data
    DstUnit,   // the output transfer unit is not a multiple of the pixel size or does not divide the strip
    Range,     // coefficients whose sums need more than kMaxSpan clamp entries
};

constexpr int kMaxSpan = 4096;

inline const char* PathName(Path p) {
    static const char* const names[] = {"fast", "rotation", "lines", "width", "format", "srcunit", "dstunit", "range"};
    return names[static_cast<int>(p)];
}

inline unsigned BytesPerPixel(OutputFormat f) {
    switch (f) {
    case OutputFormat::RGBA8:
        return 4;
    case OutputFormat::RGB8:
        return 3;
    default:
        return 2;
    }
}

/// Per coefficient set: the Y and U / V terms (bias folded in so the index is >= 0) and the clamp spans
struct Terms {
    std::array<s32, 256> y, rv, gu, gv, bu; // r = y + rv[V]; g = y + gu[U] + gv[V]; b = y + bu[U]
    int lo[3], span[3];                      // per channel (r, g, b): lowest (sum >> 8) and number of entries
};

/// The channel sums for one coefficient set; false if a span exceeds kMaxSpan
inline bool MakeTerms(const CoefficientSet& c, Terms& t) {
    // r = c0 Y + c1 V + 8 (c5 + 0x18); g = c0 Y - c2 V - c3 U + 8 (c6 + 0x18); b = c0 Y + c4 U + 8 (c7 + 0x18)
    std::array<s32, 256> ry, rv, gu, gv, bu;
    for (s32 i = 0; i < 256; ++i) {
        ry[i] = c[0] * i;
        rv[i] = c[1] * i + 8 * (c[5] + 0x18);
        gv[i] = -(c[2] * i);
        gu[i] = -(c[3] * i) + 8 * (c[6] + 0x18);
        bu[i] = c[4] * i + 8 * (c[7] + 0x18);
    }
    auto mn = [](const std::array<s32, 256>& a) {
        s32 m = a[0];
        for (s32 v : a)
            m = v < m ? v : m;
        return m;
    };
    auto mx = [](const std::array<s32, 256>& a) {
        s32 m = a[0];
        for (s32 v : a)
            m = v > m ? v : m;
        return m;
    };
    const s32 lo_sum[3] = {mn(ry) + mn(rv), mn(ry) + mn(gu) + mn(gv), mn(ry) + mn(bu)};
    const s32 hi_sum[3] = {mx(ry) + mx(rv), mx(ry) + mx(gu) + mx(gv), mx(ry) + mx(bu)};
    for (int ch = 0; ch < 3; ++ch) {
        t.lo[ch] = lo_sum[ch] >> 8; // arithmetic shift = floor
        t.span[ch] = (hi_sum[ch] >> 8) - t.lo[ch] + 1;
        if (t.span[ch] > kMaxSpan)
            return false;
    }
    // bias: adding -lo * 256 (a multiple of 256) shifts (sum >> 8) by exactly -lo, so the index starts at 0
    for (s32 i = 0; i < 256; ++i) {
        t.y[i] = ry[i];
        t.rv[i] = rv[i] - t.lo[0] * 256;
        t.gu[i] = gu[i] - t.lo[1] * 256;
        t.gv[i] = gv[i];
        t.bu[i] = bu[i] - t.lo[2] * 256;
    }
    return true;
}

inline u32 Clamp8(int v) {
    return static_cast<u32>(v < 0 ? 0 : v > 255 ? 255 : v);
}

/// Output tables: per channel, the clamped value already packed into the output format, in host order so a native
/// store writes the guest's little-endian bytes (byte swapping is a bit permutation, so it distributes over the OR).
struct Packed {
    std::vector<u32> r, g, b; // RGBA8 (u32), RGB565 / RGB5A1 (low 16 bits), RGB8 (the clamped byte)
    u32 alpha_bits = 0;
};

inline u16 HostLE16(u32 v) {
    const u16 x = static_cast<u16>(v);
    if constexpr (std::endian::native == std::endian::big)
        return static_cast<u16>((x >> 8) | (x << 8));
    return x;
}

inline u32 HostLE32(u32 v) {
    if constexpr (std::endian::native == std::endian::big)
        return (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24);
    return v;
}

inline void MakePacked(const Terms& t, OutputFormat f, u8 alpha, Packed& p) {
    std::vector<u32>* tab[3] = {&p.r, &p.g, &p.b};
    for (int ch = 0; ch < 3; ++ch) {
        tab[ch]->resize(t.span[ch]);
        for (int i = 0; i < t.span[ch]; ++i) {
            const u32 c = Clamp8(i + t.lo[ch]);
            u32 v = 0;
            switch (f) {
            case OutputFormat::RGBA8: // EncodeRGBA8: bytes a, b, g, r
                v = HostLE32(c << (24 - 8 * ch));
                break;
            case OutputFormat::RGB8: // EncodeRGB8: bytes b, g, r (stored one by one)
                v = c;
                break;
            case OutputFormat::RGB5A1: // r5 << 11 | g5 << 6 | b5 << 1 | a1
                v = HostLE16((c >> 3) << (11 - 5 * ch));
                break;
            case OutputFormat::RGB565: // r5 << 11 | g6 << 5 | b5
                v = HostLE16(ch == 0 ? (c >> 3) << 11 : ch == 1 ? (c >> 2) << 5 : c >> 3);
                break;
            }
            (*tab[ch])[i] = v;
        }
    }
    p.alpha_bits = f == OutputFormat::RGBA8    ? HostLE32(alpha)
                   : f == OutputFormat::RGB5A1 ? HostLE16(alpha >> 7)
                                               : 0;
}

/// The coefficient tables of the last conversion (emulator thread only), rebuilt when the set, format or alpha change
struct Cache {
    bool valid = false, ok = false;
    CoefficientSet coef{};
    OutputFormat format{};
    u8 alpha = 0;
    Terms terms;
    Packed packed;

    bool Get(const CoefficientSet& c, OutputFormat f, u8 a) {
        if (!valid || c != coef || f != format || a != alpha) {
            valid = true;
            coef = c;
            format = f;
            alpha = a;
            ok = MakeTerms(c, terms);
            if (ok)
                MakePacked(terms, f, a, packed);
        }
        return ok;
    }
};

/// Source buffer N (bytes per sample) and the bytes one 8-line strip reads from it, per input format
struct SrcUse {
    const ConversionBuffer* buf;
    unsigned n;
    std::size_t amount;
};

inline unsigned SrcUses(const ConversionConfiguration& cvt, SrcUse out[3]) {
    const std::size_t px = 8u * cvt.input_line_width;
    switch (cvt.input_format) {
    case InputFormat::YUV422_Indiv8:
    case InputFormat::YUV422_Indiv16:
    case InputFormat::YUV420_Indiv8:
    case InputFormat::YUV420_Indiv16: {
        const unsigned n = (cvt.input_format == InputFormat::YUV422_Indiv16 ||
                            cvt.input_format == InputFormat::YUV420_Indiv16)
                               ? 2
                               : 1;
        const bool is420 = cvt.input_format == InputFormat::YUV420_Indiv8 ||
                           cvt.input_format == InputFormat::YUV420_Indiv16;
        out[0] = {&cvt.src_Y, n, px};
        out[1] = {&cvt.src_U, n, is420 ? px / 4 : px / 2};
        out[2] = {&cvt.src_V, n, is420 ? px / 4 : px / 2};
        return 3;
    }
    case InputFormat::YUYV422_Interleaved:
        out[0] = {&cvt.src_YUYV, 1, px * 2};
        return 1;
    default:
        return 0;
    }
}

/// The fast path or the reason for the reference (no memory access, no table build)
inline Path Plan(const ConversionConfiguration& cvt) {
    if (cvt.rotation != Rotation::None)
        return Path::Rotation;
    if (cvt.input_lines == 0 || cvt.input_lines % 8 != 0)
        return Path::Lines;
    if (cvt.input_line_width == 0 || cvt.input_line_width % 8 != 0 || cvt.input_line_width > 1024)
        return Path::Width;
    if (static_cast<u8>(cvt.input_format) > 4 || static_cast<u8>(cvt.output_format) > 3 ||
        static_cast<u8>(cvt.block_alignment) > 1)
        return Path::Format;
    SrcUse src[3];
    const unsigned ns = SrcUses(cvt, src);
    for (unsigned i = 0; i < ns; ++i) {
        const std::size_t unit = src[i].buf->transfer_unit / src[i].n;
        if (unit == 0 || src[i].amount % unit != 0)
            return Path::SrcUnit;
    }
    const std::size_t bpp = BytesPerPixel(cvt.output_format);
    const std::size_t strip_bytes = 8u * cvt.input_line_width * bpp;
    if (cvt.dst.transfer_unit == 0 || cvt.dst.transfer_unit % bpp != 0 || strip_bytes % cvt.dst.transfer_unit != 0)
        return Path::DstUnit;
    return Path::Fast;
}

/// Reads one strip's data from a source buffer as the reference's ReceiveData does (same address / size
/// bookkeeping). N == 1 without a gap: the guest memory itself (no copy); otherwise gathered into `staging`.
template <class Mem>
inline const u8* Receive(Mem& memory, ConversionBuffer& buf, unsigned n, std::size_t amount, u8* staging,
                         const u8*& guest_lo, const u8*& guest_hi) {
    const u8* input = memory.GetPointer(buf.address);
    const std::size_t out_unit = buf.transfer_unit / n;
    if (n == 1 && buf.gap == 0) {
        buf.address += static_cast<VAddr>(amount);
        buf.image_size -= static_cast<u32>(amount);
        guest_lo = input;
        guest_hi = input + amount;
        return input;
    }
    u8* out = staging;
    for (std::size_t left = amount; left > 0; left -= out_unit) {
        if (n == 1) // e.g. MH Gen's chroma planes: 256-byte units, 256-byte gaps
            std::memcpy(out, input, out_unit);
        else
            for (std::size_t i = 0; i < out_unit; ++i)
                out[i] = input[i * n];
        out += out_unit;
        input += buf.transfer_unit + buf.gap;
        buf.address += buf.transfer_unit + buf.gap;
        buf.image_size -= buf.transfer_unit;
    }
    guest_lo = guest_hi = nullptr; // staged: nothing read from the guest later
    return staging;
}

/// The output tables of one strip. The kernel copies them into locals: a store through u8* may alias anything, so
/// fields read through a reference would be reloaded after every pixel store.
template <OutputFormat F>
struct Writer {
    const u32* r;
    const u32* g;
    const u32* b;
    u32 a;
    u8* dst;
};

/// Two horizontally adjacent pixels sharing the chroma terms (rc, gc, bc): strip pixels p and p + 1
template <OutputFormat F>
inline void Put2(u8* dst, std::size_t p, const u32* r, const u32* g, const u32* b, u32 a, s32 y0, s32 y1, s32 rc,
                 s32 gc, s32 bc) {
    const u32 r0 = r[static_cast<u32>(y0 + rc) >> 8], g0 = g[static_cast<u32>(y0 + gc) >> 8],
              b0 = b[static_cast<u32>(y0 + bc) >> 8];
    const u32 r1 = r[static_cast<u32>(y1 + rc) >> 8], g1 = g[static_cast<u32>(y1 + gc) >> 8],
              b1 = b[static_cast<u32>(y1 + bc) >> 8];
    if constexpr (F == OutputFormat::RGB8) {
        u8* o = dst + p * 3;
        o[0] = static_cast<u8>(b0);
        o[1] = static_cast<u8>(g0);
        o[2] = static_cast<u8>(r0);
        o[3] = static_cast<u8>(b1);
        o[4] = static_cast<u8>(g1);
        o[5] = static_cast<u8>(r1);
    } else if constexpr (F == OutputFormat::RGBA8) {
        const u32 p0 = r0 | g0 | b0 | a, p1 = r1 | g1 | b1 | a;
        std::memcpy(dst + p * 4, &p0, 4);
        std::memcpy(dst + p * 4 + 4, &p1, 4);
    } else { // 16-bit pixels: one 32-bit store for the pair, the lower address first
        const u32 p0 = r0 | g0 | b0 | a, p1 = r1 | g1 | b1 | a;
        const u32 both = std::endian::native == std::endian::big ? (p0 << 16) | p1 : p0 | (p1 << 16);
        std::memcpy(dst + p * 2, &both, 4);
    }
}

/// 8x8 order, RGB8 (MH Gen's output): a 2x2 quad is 4 consecutive pixels = 12 bytes (b g r per pixel), written as
/// three 32-bit stores instead of twelve byte stores (the load / store unit is the 750's bottleneck here)
inline void Put4Rgb8(u8* o, const u32* r, const u32* g, const u32* b, s32 ya0, s32 ya1, s32 yb0, s32 yb1, s32 rc0,
                     s32 gc0, s32 bc0, s32 rc1, s32 gc1, s32 bc1) {
    const auto c = [](const u32* t, s32 v) { return t[static_cast<u32>(v) >> 8]; };
    const u32 B0 = c(b, ya0 + bc0), G0 = c(g, ya0 + gc0), R0 = c(r, ya0 + rc0);
    const u32 B1 = c(b, ya1 + bc0), G1 = c(g, ya1 + gc0), R1 = c(r, ya1 + rc0);
    const u32 B2 = c(b, yb0 + bc1), G2 = c(g, yb0 + gc1), R2 = c(r, yb0 + rc1);
    const u32 B3 = c(b, yb1 + bc1), G3 = c(g, yb1 + gc1), R3 = c(r, yb1 + rc1);
    u32 w0, w1, w2;
    if constexpr (std::endian::native == std::endian::big) {
        w0 = (B0 << 24) | (G0 << 16) | (R0 << 8) | B1;
        w1 = (G1 << 24) | (R1 << 16) | (B2 << 8) | G2;
        w2 = (R2 << 24) | (B3 << 16) | (G3 << 8) | R3;
    } else {
        w0 = B0 | (G0 << 8) | (R0 << 16) | (B1 << 24);
        w1 = G1 | (R1 << 8) | (B2 << 16) | (G2 << 24);
        w2 = R2 | (B3 << 8) | (G3 << 16) | (R3 << 24);
    }
    std::memcpy(o, &w0, 4);
    std::memcpy(o + 4, &w1, 4);
    std::memcpy(o + 8, &w2, 4);
}

/// Two bytes in memory order
inline void Load2(const u8* q, u32& first, u32& second) {
    u16 v;
    std::memcpy(&v, q, 2);
    if constexpr (std::endian::native == std::endian::big) {
        first = v >> 8;
        second = v & 0xff;
    } else {
        first = v & 0xff;
        second = v >> 8;
    }
}

/// Four bytes in memory order (YUYV: Y0 U Y1 V)
inline void Load4(const u8* q, u32& b0, u32& b1, u32& b2, u32& b3) {
    u32 v;
    std::memcpy(&v, q, 4);
    if constexpr (std::endian::native == std::endian::big) {
        b0 = v >> 24;
        b1 = (v >> 16) & 0xff;
        b2 = (v >> 8) & 0xff;
        b3 = v & 0xff;
    } else {
        b0 = v & 0xff;
        b1 = (v >> 8) & 0xff;
        b2 = (v >> 16) & 0xff;
        b3 = v >> 24;
    }
}

// 8x8 tile order (the reference's morton_lut): row y starts at kRowBase[y]; pixel pairs at x = 0, 2, 4, 6 add
// kBlockPair. Row y + 1 (y even) is row y + 2, so a 2x2 quad is 4 consecutive tile pixels.
constexpr u8 kRowBase[8] = {0, 2, 8, 10, 32, 34, 40, 42};
constexpr u8 kBlockPair[4] = {0, 4, 16, 20};

/// One 8-line strip, YUV -> output format, in linear or 8x8 tile order. Two lines at a time: 4:2:0 shares the chroma
/// terms of a 2x2 quad.
template <InputFormat I, OutputFormat F, bool Block>
inline void ConvertStrip(const Terms& t, const Writer<F> w, const u8* in_y, const u8* in_u, const u8* in_v,
                         unsigned width) {
    constexpr bool k420 = I == InputFormat::YUV420_Indiv8;
    constexpr bool kYuyv = I == InputFormat::YUYV422_Interleaved;
    const s32* const ty = t.y.data();
    const s32* const trv = t.rv.data();
    const s32* const tgu = t.gu.data();
    const s32* const tgv = t.gv.data();
    const s32* const tbu = t.bu.data();
    const u32* const r = w.r;
    const u32* const g = w.g;
    const u32* const b = w.b;
    const u32 a = w.a;
    u8* const dst = w.dst;
    const unsigned cw = width / 2;
    for (unsigned y = 0; y < 8; y += 2) {
        const u8* y0r;
        const u8* y1r;
        const u8* u0r = nullptr;
        const u8* v0r = nullptr;
        const u8* u1r = nullptr;
        const u8* v1r = nullptr;
        if constexpr (kYuyv) {
            y0r = in_y + y * width * 2;
            y1r = y0r + width * 2;
        } else {
            y0r = in_y + y * width;
            y1r = y0r + width;
            u0r = in_u + (k420 ? y / 2 : y) * cw;
            v0r = in_v + (k420 ? y / 2 : y) * cw;
            u1r = k420 ? u0r : u0r + cw;
            v1r = k420 ? v0r : v0r + cw;
        }
        for (unsigned x = 0; x < width; x += 8) {
            const std::size_t b0 = Block ? (x / 8) * 64 + kRowBase[y] : static_cast<std::size_t>(y) * width + x;
            const std::size_t b1 = Block ? b0 + 2 : b0 + width;
#pragma GCC unroll 4
            for (unsigned k = 0; k < 4; ++k) {
                const unsigned xx = x + 2 * k;
                const std::size_t off = Block ? kBlockPair[k] : 2 * k;
                u32 ya0, ya1, yb0, yb1, u0, v0, u1, v1;
                if constexpr (kYuyv) {
                    Load4(y0r + xx * 2, ya0, u0, ya1, v0);
                    Load4(y1r + xx * 2, yb0, u1, yb1, v1);
                } else {
                    Load2(y0r + xx, ya0, ya1);
                    Load2(y1r + xx, yb0, yb1);
                    u0 = u0r[xx / 2];
                    v0 = v0r[xx / 2];
                    if constexpr (!k420) {
                        u1 = u1r[xx / 2];
                        v1 = v1r[xx / 2];
                    }
                }
                const s32 rc0 = trv[v0], gc0 = tgu[u0] + tgv[v0], bc0 = tbu[u0];
                s32 rc1 = rc0, gc1 = gc0, bc1 = bc0; // 4:2:0: the quad shares one chroma sample
                if constexpr (!k420) {
                    rc1 = trv[v1];
                    gc1 = tgu[u1] + tgv[v1];
                    bc1 = tbu[u1];
                }
                if constexpr (Block && F == OutputFormat::RGB8) {
                    Put4Rgb8(dst + (b0 + off) * 3, r, g, b, ty[ya0], ty[ya1], ty[yb0], ty[yb1], rc0, gc0, bc0, rc1,
                             gc1, bc1);
                } else {
                    Put2<F>(dst, b0 + off, r, g, b, a, ty[ya0], ty[ya1], rc0, gc0, bc0);
                    Put2<F>(dst, b1 + off, r, g, b, a, ty[yb0], ty[yb1], rc1, gc1, bc1);
                }
            }
        }
    }
}

template <InputFormat I, OutputFormat F>
inline void ConvertStripAny(bool block, const Terms& t, const Writer<F> w, const u8* a, const u8* b, const u8* c,
                            unsigned width) {
    if (block)
        ConvertStrip<I, F, true>(t, w, a, b, c, width);
    else
        ConvertStrip<I, F, false>(t, w, a, b, c, width);
}

template <OutputFormat F>
inline void ConvertStripIn(InputFormat in, bool block, const Terms& t, const Writer<F> w, const u8* a, const u8* b,
                           const u8* c, unsigned width) {
    switch (in) {
    case InputFormat::YUV422_Indiv8:
    case InputFormat::YUV422_Indiv16: // 16-bit samples are already gathered to bytes
        ConvertStripAny<InputFormat::YUV422_Indiv8, F>(block, t, w, a, b, c, width);
        break;
    case InputFormat::YUV420_Indiv8:
    case InputFormat::YUV420_Indiv16:
        ConvertStripAny<InputFormat::YUV420_Indiv8, F>(block, t, w, a, b, c, width);
        break;
    default:
        ConvertStripAny<InputFormat::YUYV422_Interleaved, F>(block, t, w, a, b, c, width);
        break;
    }
}


/// fbprof (diag, Wii U glue core/hw/y2r.cpp; host tests): the fast path's phases, reported through these hooks when
/// Scratch::hooks is set (null, the default: no calls, the same code path). Phases open and close in order, never
/// nested; Hot is the kernel run a second time on a sampled strip into Scratch::hot (warm caches: inputs just read,
/// output to a buffer already in the cache), after that strip's KernelS, so KernelS / Hot = the strip's cost cold /
/// warm. The second run writes only Scratch::hot: the guest sees the same bytes.
enum class Phase : unsigned {
    Plan,    // Plan + coefficient tables (once per call)
    Gather,  // the strip's sources: Receive (read in place, or memcpy / byte gather into staging); bytes = source bytes
    Kernel,  // the conversion of a strip (bytes = output bytes)
    KernelS, // the same, on a sampled strip (first run)
    Hot,     // the sampled strip converted again into Scratch::hot
    Send,    // staged output copied to the guest in transfer units with gaps (bytes)
    Direct,  // note: a strip written straight to the guest (bytes)
    Staged,  // note: a strip written to the strip buffer first (bytes)
    Count
};
struct Hooks {
    void (*enter)(Phase phase);
    void (*exit)(std::uint64_t bytes);
    void (*note)(Phase phase, std::uint64_t bytes);
    unsigned sample_every = 8; // every Nth strip (from strip sample_every / 2) also runs Hot; 0 = never
};

/// Scratch kept between calls (emulator thread only): staging for gathered sources and for output that cannot be
/// written straight to the guest
struct Scratch {
    std::vector<u8> src, out;
    Cache cache;
    const Hooks* hooks = nullptr; // fbprof
    std::vector<u8> hot;          // fbprof: Hot's output
};

inline bool Overlaps(const u8* a_lo, const u8* a_hi, const u8* b_lo, const u8* b_hi) {
    const auto u = [](const u8* p) { return reinterpret_cast<std::uintptr_t>(p); };
    return a_lo && b_lo && u(a_lo) < u(b_hi) && u(b_lo) < u(a_hi);
}

/// The fast conversion. Returns false (nothing done, nothing written) when the reference must run.
template <class Mem>
inline bool Convert(Mem& memory, ConversionConfiguration cvt, Scratch& s, Path* why = nullptr) {
    const Hooks* const h = s.hooks;
    if (h)
        h->enter(Phase::Plan);
    Path path = Plan(cvt);
    if (path == Path::Fast && !s.cache.Get(cvt.coefficients, cvt.output_format, static_cast<u8>(cvt.alpha)))
        path = Path::Range;
    if (h)
        h->exit(0);
    if (why)
        *why = path;
    if (path != Path::Fast)
        return false;

    const unsigned width = cvt.input_line_width;
    const std::size_t bpp = BytesPerPixel(cvt.output_format);
    const std::size_t strip_bytes = 8u * width * bpp;
    s.src.resize(8u * width * 4);
    s.out.resize(strip_bytes);
    const bool block = cvt.block_alignment == BlockAlignment::Block8x8;
    const Terms& t = s.cache.terms;
    const Packed& pk = s.cache.packed;

    SrcUse uses[3];
    const unsigned ns = SrcUses(cvt, uses);
    ConversionBuffer* bufs[3];
    for (unsigned i = 0; i < ns; ++i)
        bufs[i] = const_cast<ConversionBuffer*>(uses[i].buf); // points into the local copy cvt

    // one strip's conversion into `out` from the sources `in`
    const auto convert_strip = [&](const u8* const* in, u8* out) {
        switch (cvt.output_format) {
        case OutputFormat::RGBA8: {
            const Writer<OutputFormat::RGBA8> w{pk.r.data(), pk.g.data(), pk.b.data(), pk.alpha_bits, out};
            ConvertStripIn(cvt.input_format, block, t, w, in[0], in[1], in[2], width);
            break;
        }
        case OutputFormat::RGB8: {
            const Writer<OutputFormat::RGB8> w{pk.r.data(), pk.g.data(), pk.b.data(), 0, out};
            ConvertStripIn(cvt.input_format, block, t, w, in[0], in[1], in[2], width);
            break;
        }
        case OutputFormat::RGB5A1: {
            const Writer<OutputFormat::RGB5A1> w{pk.r.data(), pk.g.data(), pk.b.data(), pk.alpha_bits, out};
            ConvertStripIn(cvt.input_format, block, t, w, in[0], in[1], in[2], width);
            break;
        }
        case OutputFormat::RGB565: {
            const Writer<OutputFormat::RGB565> w{pk.r.data(), pk.g.data(), pk.b.data(), 0, out};
            ConvertStripIn(cvt.input_format, block, t, w, in[0], in[1], in[2], width);
            break;
        }
        }
    };

    unsigned strip = 0;
    for (unsigned line = 0; line < cvt.input_lines; line += 8, ++strip) {
        // sources: the same three (or one) receives as the reference, in the same order
        const u8* in[3] = {nullptr, nullptr, nullptr};
        const u8* lo[3];
        const u8* hi[3];
        u8* staging[3] = {s.src.data(), s.src.data() + 8u * width, s.src.data() + 8u * width + 4u * width};
        if (ns == 1)
            staging[0] = s.src.data();
        if (h)
            h->enter(Phase::Gather);
        for (unsigned i = 0; i < ns; ++i)
            in[i] = Receive(memory, *bufs[i], uses[i].n, uses[i].amount, staging[i], lo[i], hi[i]);
        if (h) {
            std::uint64_t read = 0;
            for (unsigned i = 0; i < ns; ++i)
                read += uses[i].amount * uses[i].n;
            h->exit(read);
        }

        // output: straight to the guest when the strip is one contiguous span not overlapping a source read in place
        ConversionBuffer& dst = cvt.dst;
        u8* out = s.out.data();
        bool direct = false;
        if (dst.gap == 0) {
            u8* g = memory.GetPointer(dst.address);
            direct = true;
            for (unsigned i = 0; i < ns; ++i)
                if (Overlaps(g, g + strip_bytes, lo[i], hi[i]))
                    direct = false;
            if (direct)
                out = g;
        }

        if (!h) {
            convert_strip(in, out);
        } else {
            h->note(direct ? Phase::Direct : Phase::Staged, strip_bytes);
            const bool sampled =
                h->sample_every != 0 && strip % h->sample_every == h->sample_every / 2;
            h->enter(sampled ? Phase::KernelS : Phase::Kernel);
            convert_strip(in, out);
            h->exit(strip_bytes);
            if (sampled) {
                s.hot.resize(strip_bytes);
                h->enter(Phase::Hot);
                convert_strip(in, s.hot.data());
                h->exit(strip_bytes);
            }
        }

        // the reference's SendData bookkeeping (units of transfer_unit bytes, gap skipped after each)
        if (direct) {
            dst.address += static_cast<VAddr>(strip_bytes);
            dst.image_size -= static_cast<u32>(strip_bytes);
        } else {
            if (h)
                h->enter(Phase::Send);
            u8* g = memory.GetPointer(dst.address);
            for (std::size_t done = 0; done < strip_bytes; done += dst.transfer_unit) {
                std::memcpy(g, out + done, dst.transfer_unit);
                g += dst.transfer_unit + dst.gap;
                dst.address += dst.transfer_unit + dst.gap;
                dst.image_size -= dst.transfer_unit;
            }
            if (h)
                h->exit(strip_bytes);
        }
    }
    return true;
}

} // namespace HW::Y2R::Fast
