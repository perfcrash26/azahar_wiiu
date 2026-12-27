// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// y2rfast (core/hw/y2r_fast.h) against the reference converter (core/hw/y2r_ref.h = upstream's y2r.cpp code), on a
// fake guest memory filled with random bytes; the whole memory (inputs, outputs, gaps, guard bytes) must be equal
// after both. Native (x86 / arm64) and big-endian (32-bit PowerPC under qemu-user).
// - every (Y, U, V) triple through every standard coefficient set (RGBA8 output: all 8 bits of each channel);
// - random configurations: 5 input x 4 output formats x 2 block alignments, widths 8..1024, standard and random
//   coefficient sets, alpha, DMA transfer units / gaps, in-place and overlapping buffers;
// - the configurations the fast path refuses (rotation, partial strips, odd DMA units, huge coefficient spans):
//   Convert returns false and writes nothing;
// - microbenchmark (hidden tag [.y2rbench]): ms per 400x240 frame, reference vs fast.

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "core/hw/y2r_fast.h"
#include "core/hw/y2r_ref.h"

using namespace Service::Y2R;
namespace Fast = HW::Y2R::Fast;

namespace {

constexpr VAddr kBase = 0x14000000;

// the 4 standard sets (y2r_u.cpp standard_coefficients)
const CoefficientSet kStd[4] = {
    {{0x100, 0x166, 0xB6, 0x58, 0x1C5, -0x166F, 0x10EE, -0x1C5B}}, // ITU_Rec601
    {{0x100, 0x193, 0x77, 0x2F, 0x1DB, -0x1933, 0xA7C, -0x1D51}},  // ITU_Rec709
    {{0x12A, 0x198, 0xD0, 0x64, 0x204, -0x1BDE, 0x10F2, -0x229B}}, // ITU_Rec601_Scaling
    {{0x12A, 0x1CA, 0x88, 0x36, 0x21C, -0x1F04, 0x99C, -0x2421}},  // ITU_Rec709_Scaling
};

struct FakeMem {
    std::vector<u8> bytes;
    u8* GetPointer(VAddr a) {
        return bytes.data() + (a - kBase);
    }
};

unsigned Bpp(OutputFormat f) {
    return Fast::BytesPerPixel(f);
}

bool Is16(InputFormat f) {
    return f == InputFormat::YUV422_Indiv16 || f == InputFormat::YUV420_Indiv16;
}
bool Is420(InputFormat f) {
    return f == InputFormat::YUV420_Indiv8 || f == InputFormat::YUV420_Indiv16;
}

/// Bytes a buffer spans for `amount` data bytes in units of `tu` (+ gap)
std::size_t Span(std::size_t amount, unsigned n, u16 tu, u16 gap) {
    const std::size_t unit = tu / n;
    const std::size_t units = (amount + unit - 1) / unit;
    return units * (tu + gap);
}

/// Runs reference and fast on copies of `mem`; the fast run must take the fast path and give the same bytes
void CheckSame(const FakeMem& mem, const ConversionConfiguration& cvt, const char* what) {
    FakeMem a = mem, b = mem;
    HW::Y2R::Ref::PerformConversion(a, cvt);
    Fast::Scratch s;
    Fast::Path why;
    const bool fast = Fast::Convert(b, cvt, s, &why);
    INFO(what << " in=" << int(cvt.input_format) << " out=" << int(cvt.output_format) << " blk="
              << int(cvt.block_alignment) << " " << cvt.input_line_width << "x" << cvt.input_lines << " path="
              << Fast::PathName(why));
    REQUIRE(fast);
    if (a.bytes != b.bytes) {
        std::size_t i = 0;
        while (a.bytes[i] == b.bytes[i])
            ++i;
        FAIL("first difference at offset " << i << ": ref " << int(a.bytes[i]) << " fast " << int(b.bytes[i]));
    }
}

/// The fast path refuses: Convert returns false and memory is untouched
void CheckRefused(const FakeMem& mem, const ConversionConfiguration& cvt, Fast::Path expect) {
    FakeMem b = mem;
    Fast::Scratch s;
    Fast::Path why = Fast::Path::Fast;
    REQUIRE_FALSE(Fast::Convert(b, cvt, s, &why));
    REQUIRE(why == expect);
    REQUIRE(b.bytes == mem.bytes);
}

ConversionBuffer Buf(VAddr a, u16 tu, u16 gap) {
    ConversionBuffer b{};
    b.address = a;
    b.image_size = 0x7fffffff;
    b.transfer_unit = tu;
    b.gap = gap;
    return b;
}

/// A plain configuration: planes one after the other, one line per transfer unit, no gaps
ConversionConfiguration Plain(InputFormat in, OutputFormat out, BlockAlignment blk, u16 w, u16 h,
                              const CoefficientSet& c, std::size_t& mem_size) {
    ConversionConfiguration cvt{};
    cvt.input_format = in;
    cvt.output_format = out;
    cvt.rotation = Rotation::None;
    cvt.block_alignment = blk;
    cvt.input_line_width = w;
    cvt.input_lines = h;
    cvt.coefficients = c;
    cvt.alpha = 0xff;
    const unsigned n = Is16(in) ? 2 : 1;
    VAddr a = kBase + 64;
    if (in == InputFormat::YUYV422_Interleaved) {
        cvt.src_YUYV = Buf(a, static_cast<u16>(w * 2), 0);
        a += w * 2 * h;
    } else {
        const unsigned cw = w / 2, ch = Is420(in) ? h / 2 : h;
        cvt.src_Y = Buf(a, static_cast<u16>(w * n), 0);
        a += w * n * h;
        cvt.src_U = Buf(a, static_cast<u16>(cw * n), 0);
        a += cw * n * ch;
        cvt.src_V = Buf(a, static_cast<u16>(cw * n), 0);
        a += cw * n * ch;
    }
    a = (a + 63) & ~63u;
    cvt.dst = Buf(a, static_cast<u16>(w * Bpp(out)), 0);
    a += w * Bpp(out) * h;
    mem_size = a - kBase + 64;
    return cvt;
}

FakeMem RandomMem(std::size_t size, std::mt19937& rng) {
    FakeMem m;
    m.bytes.resize(size);
    for (auto& x : m.bytes)
        x = static_cast<u8>(rng());
    return m;
}


/// MH Generations' intro video (Y2RFAST line, ref runner 12-26): YUV420 8-bit -> RGB8, 8x8, 512x240, Rec601, Y one
/// 512-byte line per unit, U / V 256-byte units with 256-byte gaps (the planes interleaved line by line), output one
/// 12,288-byte strip per unit
ConversionConfiguration MhGen(std::size_t& mem_size) {
    ConversionConfiguration cvt{};
    cvt.input_format = InputFormat::YUV420_Indiv8;
    cvt.output_format = OutputFormat::RGB8;
    cvt.rotation = Rotation::None;
    cvt.block_alignment = BlockAlignment::Block8x8;
    cvt.input_line_width = 512;
    cvt.input_lines = 240;
    cvt.coefficients = kStd[0];
    cvt.alpha = 0xff;
    VAddr a = kBase + 64;
    cvt.src_Y = Buf(a, 512, 0);
    a += 512 * 240;
    cvt.src_U = Buf(a, 256, 256);
    cvt.src_V = Buf(a + 256, 256, 256);
    a += 512 * 120;
    cvt.dst = Buf(a, 12288, 0);
    a += 512 * 240 * 3;
    mem_size = a - kBase + 64;
    return cvt;
}
} // namespace

TEST_CASE("y2rfast: the folded arithmetic, every Y U V, every standard set", "[y2rfast]") {
    // 1024 x 64 YUV422 per V value: line pair (2 lines) per U row of 128 pixel pairs... laid out so that the
    // 65,536 pixels of one image take every (Y, U) pair for this V; 256 images per set
    std::mt19937 rng(1);
    for (int set = 0; set < 4; ++set) {
        std::size_t size;
        ConversionConfiguration cvt = Plain(InputFormat::YUV422_Indiv8, OutputFormat::RGBA8, BlockAlignment::Linear,
                                            1024, 64, kStd[set], size);
        FakeMem mem = RandomMem(size, rng);
        u8* y = mem.GetPointer(cvt.src_Y.address);
        u8* u = mem.GetPointer(cvt.src_U.address);
        u8* v = mem.GetPointer(cvt.src_V.address);
        // pixel i (of 65536): Y = i % 256, U = i / 256 (a pixel pair shares U: i even / odd have the same U)
        for (int i = 0; i < 65536; ++i)
            y[i] = static_cast<u8>(i);
        for (int i = 0; i < 32768; ++i)
            u[i] = static_cast<u8>(i / 128);
        for (int vv = 0; vv < 256; ++vv) {
            std::memset(v, vv, 32768);
            CheckSame(mem, cvt, "exhaustive");
        }
    }
}

TEST_CASE("y2rfast: every format pair, both alignments, standard sets", "[y2rfast]") {
    std::mt19937 rng(2);
    for (int in = 0; in < 5; ++in)
        for (int out = 0; out < 4; ++out)
            for (int blk = 0; blk < 2; ++blk)
                for (int set = 0; set < 4; ++set) {
                    std::size_t size;
                    const u16 w = blk ? 400 : 320, h = 240;
                    ConversionConfiguration cvt =
                        Plain(static_cast<InputFormat>(in), static_cast<OutputFormat>(out),
                              static_cast<BlockAlignment>(blk), w, h, kStd[set], size);
                    cvt.alpha = static_cast<u16>(rng());
                    CheckSame(RandomMem(size, rng), cvt, "formats");
                }
}

TEST_CASE("y2rfast: random configurations (sizes, DMA units, gaps, coefficients, alpha, overlap)", "[y2rfast]") {
    std::mt19937 rng(3);
    int fast = 0, overlap_runs = 0;
    for (int iter = 0; iter < 2500; ++iter) {
        ConversionConfiguration cvt{};
        const auto in = static_cast<InputFormat>(rng() % 5);
        const auto out = static_cast<OutputFormat>(rng() % 4);
        cvt.input_format = in;
        cvt.output_format = out;
        cvt.rotation = Rotation::None;
        cvt.block_alignment = static_cast<BlockAlignment>(rng() % 2);
        const u16 w = static_cast<u16>(8 * (1 + (rng() % 4 == 0 ? rng() % 128 : rng() % 16)));
        const u16 h = static_cast<u16>(8 * (1 + rng() % 6));
        cvt.input_line_width = w;
        cvt.input_lines = h;
        if (rng() % 3 == 0) {
            // random set, small enough for the clamp tables (values like the standard ones, any sign)
            for (int i = 0; i < 5; ++i)
                cvt.coefficients[i] = static_cast<s16>(static_cast<int>(rng() % 1024) - 256);
            for (int i = 5; i < 8; ++i)
                cvt.coefficients[i] = static_cast<s16>(static_cast<int>(rng() % 0x8000) - 0x4000);
        } else {
            cvt.coefficients = kStd[rng() % 4];
        }
        cvt.alpha = static_cast<u16>(rng());
        const unsigned n = Is16(in) ? 2 : 1;
        // a transfer unit (bytes) whose sample count divides `amount`, sometimes a gap
        auto unit = [&](std::size_t amount, unsigned nn) -> u16 {
            std::vector<std::size_t> divs;
            for (std::size_t d = 1; d <= amount && d * nn <= 0xffff; ++d)
                if (amount % d == 0)
                    divs.push_back(d);
            std::size_t d = rng() % 2 ? amount / 8 : divs[rng() % divs.size()]; // one line, or any divisor
            if (d == 0 || amount % d != 0 || d * nn > 0xffff)
                d = divs.back();
            return static_cast<u16>(d * nn);
        };
        auto gap = [&]() -> u16 { return rng() % 2 ? 0 : static_cast<u16>(rng() % 64); };
        const std::size_t px = 8u * w;
        VAddr a = kBase + 32 + rng() % 32;
        std::size_t src_end;
        if (in == InputFormat::YUYV422_Interleaved) {
            cvt.src_YUYV = Buf(a, unit(px * 2, 1), gap());
            a += static_cast<VAddr>(Span(px * 2, 1, cvt.src_YUYV.transfer_unit, cvt.src_YUYV.gap) * (h / 8));
        } else {
            const std::size_t camount = Is420(in) ? px / 4 : px / 2;
            cvt.src_Y = Buf(a, unit(px, n), gap());
            a += static_cast<VAddr>(Span(px, n, cvt.src_Y.transfer_unit, cvt.src_Y.gap) * (h / 8));
            cvt.src_U = Buf(a, unit(camount, n), gap());
            a += static_cast<VAddr>(Span(camount, n, cvt.src_U.transfer_unit, cvt.src_U.gap) * (h / 8));
            cvt.src_V = Buf(a, unit(camount, n), gap());
            a += static_cast<VAddr>(Span(camount, n, cvt.src_V.transfer_unit, cvt.src_V.gap) * (h / 8));
        }
        src_end = a;
        const unsigned bpp = Bpp(out);
        const std::size_t strip = px * bpp;
        // output unit: a multiple of the pixel size dividing the strip
        std::vector<u16> douts;
        for (std::size_t d = bpp; d <= strip && d <= 0xffff; d += bpp)
            if (strip % d == 0)
                douts.push_back(static_cast<u16>(d));
        cvt.dst = Buf(0, rng() % 2 ? static_cast<u16>(w * bpp) : douts[rng() % douts.size()], gap());
        const std::size_t dst_span = (strip / cvt.dst.transfer_unit) * (cvt.dst.transfer_unit + cvt.dst.gap) * (h / 8);
        std::size_t size;
        switch (rng() % 6) {
        case 0: // in place: output over the first source
            cvt.dst.address = in == InputFormat::YUYV422_Interleaved ? cvt.src_YUYV.address : cvt.src_Y.address;
            size = std::max<std::size_t>(src_end, cvt.dst.address + dst_span) - kBase + 64;
            ++overlap_runs;
            break;
        case 1: // overlapping the sources part way
            cvt.dst.address = kBase + 32 + static_cast<VAddr>((src_end - kBase) / 3);
            size = std::max<std::size_t>(src_end, cvt.dst.address + dst_span) - kBase + 64;
            ++overlap_runs;
            break;
        default:
            cvt.dst.address = static_cast<VAddr>(src_end + rng() % 64);
            size = cvt.dst.address + dst_span - kBase + 64;
            break;
        }
        FakeMem mem = RandomMem(size, rng);
        REQUIRE(Fast::Plan(cvt) == Fast::Path::Fast);
        CheckSame(mem, cvt, "random");
        ++fast;
    }
    REQUIRE(fast == 2500);
    REQUIRE(overlap_runs > 500);
}

TEST_CASE("y2rfast: refused configurations write nothing", "[y2rfast]") {
    std::mt19937 rng(4);
    std::size_t size;
    const ConversionConfiguration base = Plain(InputFormat::YUV420_Indiv8, OutputFormat::RGB565,
                                               BlockAlignment::Block8x8, 64, 32, kStd[0], size);
    const FakeMem mem = RandomMem(size + 4096, rng);
    for (int r = 1; r < 4; ++r) {
        ConversionConfiguration c = base;
        c.rotation = static_cast<Rotation>(r);
        CheckRefused(mem, c, Fast::Path::Rotation);
    }
    {
        ConversionConfiguration c = base;
        c.block_alignment = BlockAlignment::Linear;
        c.input_lines = 30; // partial last strip: the reference reads stale chroma there
        CheckRefused(mem, c, Fast::Path::Lines);
        c.input_lines = 0;
        CheckRefused(mem, c, Fast::Path::Lines);
    }
    {
        ConversionConfiguration c = base;
        c.input_line_width = 1032;
        CheckRefused(mem, c, Fast::Path::Width);
        c.input_line_width = 0;
        CheckRefused(mem, c, Fast::Path::Width);
    }
    {
        ConversionConfiguration c = base;
        c.input_format = static_cast<InputFormat>(5);
        CheckRefused(mem, c, Fast::Path::Format);
        c = base;
        c.output_format = static_cast<OutputFormat>(4);
        CheckRefused(mem, c, Fast::Path::Format);
        c = base;
        c.block_alignment = static_cast<BlockAlignment>(2);
        CheckRefused(mem, c, Fast::Path::Format);
    }
    {
        ConversionConfiguration c = base;
        c.src_U.transfer_unit = 0;
        CheckRefused(mem, c, Fast::Path::SrcUnit);
        c.src_U.transfer_unit = 7; // does not divide 128 bytes per strip
        CheckRefused(mem, c, Fast::Path::SrcUnit);
        c = base;
        c.input_format = InputFormat::YUV420_Indiv16;
        c.src_Y.transfer_unit = 1; // 16-bit: a 1-byte unit carries no sample
        CheckRefused(mem, c, Fast::Path::SrcUnit);
    }
    {
        ConversionConfiguration c = base;
        c.dst.transfer_unit = 0;
        CheckRefused(mem, c, Fast::Path::DstUnit);
        c.dst.transfer_unit = 3; // not a multiple of the 2-byte pixel: the reference runs past each unit
        CheckRefused(mem, c, Fast::Path::DstUnit);
        c.dst.transfer_unit = 6 * 2; // pixels, but 1024-byte strips do not split into 12-byte units
        CheckRefused(mem, c, Fast::Path::DstUnit);
        c.output_format = OutputFormat::RGB8;
        c.dst.transfer_unit = 64; // RGB8 strip 1536 bytes: 64 divides it but is no multiple of 3
        CheckRefused(mem, c, Fast::Path::DstUnit);
    }
    {
        ConversionConfiguration c = base;
        c.coefficients = {{0x7fff, 0x7fff, -0x8000, -0x8000, 0x7fff, 0, 0, 0}}; // spans far beyond kMaxSpan
        CheckRefused(mem, c, Fast::Path::Range);
    }
}

TEST_CASE("y2rfast: MH Generations' configuration", "[y2rfast]") {
    std::mt19937 rng(6);
    for (int i = 0; i < 4; ++i) {
        std::size_t size;
        const ConversionConfiguration cvt = MhGen(size);
        REQUIRE(Fast::Plan(cvt) == Fast::Path::Fast);
        CheckSame(RandomMem(size, rng), cvt, "mh_gen");
    }
}

TEST_CASE("y2rfast: clamp spans of the standard sets", "[y2rfast]") {
    for (const auto& c : kStd) {
        Fast::Terms t;
        REQUIRE(Fast::MakeTerms(c, t));
        for (int ch = 0; ch < 3; ++ch) {
            REQUIRE(t.span[ch] > 256);
            REQUIRE(t.span[ch] < 1024);
            REQUIRE(t.lo[ch] < 0); // the sums do go below 0 and above 255: the clamp matters
            REQUIRE(t.lo[ch] + t.span[ch] - 1 > 255);
        }
    }
}

TEST_CASE("y2rfast: microbenchmark, ms per frame", "[.y2rbench]") {
    struct Case {
        const char* name;
        InputFormat in;
        OutputFormat out;
        BlockAlignment blk;
    };
    const Case cases[] = {
        {"mh_gen 512x240 420->rgb8", InputFormat::YUV420_Indiv8, OutputFormat::RGB8, BlockAlignment::Block8x8},
        {"420-8 -> rgb565 8x8", InputFormat::YUV420_Indiv8, OutputFormat::RGB565, BlockAlignment::Block8x8},
        {"420-8 -> rgba8 8x8", InputFormat::YUV420_Indiv8, OutputFormat::RGBA8, BlockAlignment::Block8x8},
        {"420-8 -> rgb8 8x8", InputFormat::YUV420_Indiv8, OutputFormat::RGB8, BlockAlignment::Block8x8},
        {"420-8 -> rgb5a1 8x8", InputFormat::YUV420_Indiv8, OutputFormat::RGB5A1, BlockAlignment::Block8x8},
        {"422-8 -> rgba8 linear", InputFormat::YUV422_Indiv8, OutputFormat::RGBA8, BlockAlignment::Linear},
        {"yuyv -> rgb565 linear", InputFormat::YUYV422_Interleaved, OutputFormat::RGB565, BlockAlignment::Linear},
    };
    const int reps = std::getenv("Y2R_BENCH_REPS") ? std::atoi(std::getenv("Y2R_BENCH_REPS")) : 40;
    std::mt19937 rng(5);
    bool first = true;
    for (const Case& k : cases) {
        std::size_t size;
        // first: MH Gen's own configuration (512x240, chroma units with gaps); the rest 400x240, plain DMA
        const ConversionConfiguration cvt = first ? MhGen(size) : Plain(k.in, k.out, k.blk, 400, 240, kStd[0], size);
        first = false;
        FakeMem mem = RandomMem(size, rng);
        Fast::Scratch s;
        using Clock = std::chrono::steady_clock;
        auto t0 = Clock::now();
        for (int i = 0; i < reps; ++i)
            HW::Y2R::Ref::PerformConversion(mem, cvt);
        auto t1 = Clock::now();
        for (int i = 0; i < reps; ++i)
            REQUIRE(Fast::Convert(mem, cvt, s));
        auto t2 = Clock::now();
        const double ref = std::chrono::duration<double, std::milli>(t1 - t0).count() / reps;
        const double fast = std::chrono::duration<double, std::milli>(t2 - t1).count() / reps;
        std::printf("Y2RBENCH %-26s ref %8.3f ms  fast %8.3f ms  x%.1f\n", k.name, ref, fast, ref / fast);
    }
}

namespace {
// fbprof hooks: every call in order (phase, enter / exit / note, bytes), and the open depth
struct HookLog {
    struct Ev {
        char kind; // 'e' enter, 'x' exit, 'n' note
        Fast::Phase phase;
        std::uint64_t bytes;
    };
    std::vector<Ev> ev;
    int depth = 0, max_depth = 0;
    Fast::Phase open = Fast::Phase::Count;
};
HookLog g_hooklog;
void LogEnter(Fast::Phase p) {
    g_hooklog.ev.push_back({'e', p, 0});
    g_hooklog.open = p;
    g_hooklog.max_depth = std::max(g_hooklog.max_depth, ++g_hooklog.depth);
}
void LogExit(std::uint64_t b) {
    g_hooklog.ev.push_back({'x', g_hooklog.open, b});
    --g_hooklog.depth;
}
void LogNote(Fast::Phase p, std::uint64_t b) {
    g_hooklog.ev.push_back({'n', p, b});
}

/// Runs the fast path with and without the hooks on copies of `mem`: the bytes must be equal (and equal the
/// reference's); returns the hook log of the hooked run
HookLog RunHooked(const FakeMem& mem, const ConversionConfiguration& cvt, unsigned sample_every) {
    FakeMem plain = mem, hooked = mem, ref = mem;
    HW::Y2R::Ref::PerformConversion(ref, cvt);
    Fast::Scratch s0;
    REQUIRE(Fast::Convert(plain, cvt, s0));
    const Fast::Hooks hooks{LogEnter, LogExit, LogNote, sample_every};
    Fast::Scratch s1;
    s1.hooks = &hooks;
    g_hooklog = {};
    REQUIRE(Fast::Convert(hooked, cvt, s1));
    REQUIRE(hooked.bytes == plain.bytes);
    REQUIRE(hooked.bytes == ref.bytes);
    return g_hooklog;
}

std::size_t Count(const HookLog& l, char kind, Fast::Phase p) {
    return static_cast<std::size_t>(
        std::count_if(l.ev.begin(), l.ev.end(), [&](const HookLog::Ev& e) { return e.kind == kind && e.phase == p; }));
}
std::uint64_t Bytes(const HookLog& l, char kind, Fast::Phase p) {
    std::uint64_t b = 0;
    for (const auto& e : l.ev)
        if (e.kind == kind && e.phase == p)
            b += e.bytes;
    return b;
}
} // namespace

TEST_CASE("y2rfast: fbprof hooks change no byte and report each strip's phases", "[y2rfast][fbprof]") {
    std::mt19937 rng(11);
    using P = Fast::Phase;
    SECTION("MH Gen: gathered chroma, direct output, a Hot re-run on strips 4, 12, 20, 28") {
        std::size_t size;
        const ConversionConfiguration cvt = MhGen(size);
        const HookLog l = RunHooked(RandomMem(size, rng), cvt, 8);
        const std::size_t strips = 240 / 8, strip_bytes = 512 * 8 * 3;
        CHECK(l.max_depth == 1); // phases never nest
        CHECK(l.depth == 0);
        REQUIRE(!l.ev.empty());
        CHECK(l.ev.front().kind == 'e');
        CHECK(l.ev.front().phase == P::Plan);
        CHECK(Count(l, 'e', P::Plan) == 1);
        CHECK(Count(l, 'e', P::Gather) == strips);
        CHECK(Bytes(l, 'x', P::Gather) == strips * (512 * 8 + 2 * 256 * 4)); // Y 8 lines, U and V 4 half lines
        CHECK(Count(l, 'n', P::Direct) == strips);
        CHECK(Bytes(l, 'n', P::Direct) == strips * strip_bytes);
        CHECK(Count(l, 'n', P::Staged) == 0);
        CHECK(Count(l, 'e', P::Send) == 0);
        CHECK(Count(l, 'e', P::KernelS) == 4);
        CHECK(Count(l, 'e', P::Hot) == 4);
        CHECK(Count(l, 'e', P::Kernel) == strips - 4);
        CHECK(Bytes(l, 'x', P::Kernel) + Bytes(l, 'x', P::KernelS) == strips * strip_bytes);
        // the sampled strips: KernelS then Hot, strip index 4 + 8k
        std::size_t strip = 0;
        for (std::size_t i = 0; i < l.ev.size(); i++) {
            const auto& e = l.ev[i];
            if (e.kind != 'e')
                continue;
            if (e.phase == P::Gather)
                strip++;
            if (e.phase == P::KernelS) {
                CHECK((strip - 1) % 8 == 4);
                REQUIRE(i + 2 < l.ev.size());
                CHECK(l.ev[i + 2].kind == 'e');
                CHECK(l.ev[i + 2].phase == P::Hot);
            }
        }
    }
    SECTION("staged output (output gap), 16-bit sources, no sampling") {
        std::size_t size;
        ConversionConfiguration cvt =
            Plain(InputFormat::YUV422_Indiv16, OutputFormat::RGB565, BlockAlignment::Linear, 64, 32, kStd[1], size);
        cvt.dst.transfer_unit = 64 * 2;
        cvt.dst.gap = 16;
        size += 32 * 16 + 64;
        const HookLog l = RunHooked(RandomMem(size, rng), cvt, 0);
        const std::size_t strips = 4, strip_bytes = 64 * 8 * 2;
        CHECK(l.max_depth == 1);
        CHECK(Count(l, 'n', P::Staged) == strips);
        CHECK(Count(l, 'n', P::Direct) == 0);
        CHECK(Count(l, 'e', P::Send) == strips);
        CHECK(Bytes(l, 'x', P::Send) == strips * strip_bytes);
        CHECK(Count(l, 'e', P::Hot) == 0);
        CHECK(Count(l, 'e', P::KernelS) == 0);
        CHECK(Count(l, 'e', P::Kernel) == strips);
        CHECK(Bytes(l, 'x', P::Gather) == strips * (64 * 8 * 2 + 2 * 32 * 8 * 2)); // 16-bit samples read
    }
    SECTION("every format pair with hooks, sampling every strip") {
        for (unsigned in = 0; in < 5; ++in)
            for (unsigned out = 0; out < 4; ++out)
                for (unsigned blk = 0; blk < 2; ++blk) {
                    std::size_t size;
                    const ConversionConfiguration cvt =
                        Plain(static_cast<InputFormat>(in), static_cast<OutputFormat>(out),
                              static_cast<BlockAlignment>(blk), 48, 16, kStd[in % 4], size);
                    const HookLog l = RunHooked(RandomMem(size, rng), cvt, 1);
                    CHECK(Count(l, 'e', P::Hot) == 2);
                    CHECK(Count(l, 'e', P::KernelS) == 2);
                }
    }
    SECTION("a refused configuration: Plan only, nothing written") {
        std::size_t size;
        ConversionConfiguration cvt =
            Plain(InputFormat::YUV420_Indiv8, OutputFormat::RGBA8, BlockAlignment::Linear, 64, 16, kStd[0], size);
        cvt.rotation = Rotation::Clockwise_90;
        const FakeMem mem = RandomMem(size, rng);
        FakeMem b = mem;
        const Fast::Hooks hooks{LogEnter, LogExit, LogNote, 1};
        Fast::Scratch s;
        s.hooks = &hooks;
        g_hooklog = {};
        REQUIRE_FALSE(Fast::Convert(b, cvt, s));
        CHECK(b.bytes == mem.bytes);
        REQUIRE(g_hooklog.ev.size() == 2);
        CHECK(g_hooklog.ev[0].phase == P::Plan);
        CHECK(g_hooklog.ev[1].kind == 'x');
    }
}
