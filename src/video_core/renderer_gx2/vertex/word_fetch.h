// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// vtxwordfetch (default 1): the host-independent rule of word fetch, unit tested on x86
// (wiiu/tests/host/gx2/wordfetch_test.cpp). Latte fetches vertex data only at 4-byte aligned
// offsets (vtxalign), so a loader with one unaligned attribute gets a repacked copy of the whole
// array, and the I4 in-place draw falls back (NSMB2: u2@38 in a 40-byte vertex, ~0.94 MB/frame).
// A byte attribute whose bytes all lie inside one aligned word is fetched instead as 8_8_8_8 from
// that word, and the destination selects (GX2AttribStream.mask) pick its components: u8 x2 @38 =
// components z, w of 8_8_8_8 @36. Each component converts on its own (integer / scaled / normalised,
// signed or not: the format's flags are kept), so the values are the repacked fetch's. The array
// then needs no repack and can be bound in place. Anything else is repacked as before.

#pragma once

#include <cstdint>

namespace GX2::WordFetch {

// GX2 attribute format types and flags (gx2/enum.h; arrays.cpp checks them against wut)
constexpr std::uint32_t Type8 = 0x00, Type8_8 = 0x04, Type8_8_8_8 = 0x0A, TypeMask = 0xFF;
constexpr std::uint32_t FlagInteger = 0x100, FlagSigned = 0x200, FlagScaled = 0x800;
// Destination select values per lane (mask = x << 24 | y << 16 | z << 8 | w): 0-3 fetched X-W,
// 4 = 0, 5 = 1
constexpr std::uint32_t SelZero = 4, SelOne = 5;

/// A byte stream of a GX2 format (8, 8_8 or 8_8_8_8; 3 bytes are fetched as 8_8_8_8)
constexpr bool IsByteFormat(std::uint32_t format) {
    const std::uint32_t t = format & TypeMask;
    return t == Type8 || t == Type8_8 || t == Type8_8_8_8;
}

/// Word fetch of one stream: fetch 8_8_8_8 at offset, its bytes start at component first
struct Select {
    bool ok = false;
    std::uint32_t offset = 0;
    std::uint32_t first = 0;
};

/// format: the stream's GX2 format; bytes: its size in the vertex; offset: in the vertex.
/// Only unaligned byte streams whose bytes stay in one aligned word (aligned streams need none)
constexpr Select For(std::uint32_t format, std::uint32_t bytes, std::uint32_t offset) {
    const std::uint32_t b = offset & 3;
    if (!IsByteFormat(format) || b == 0 || bytes == 0 || b + bytes > 4)
        return {};
    return {true, offset - b, b};
}

/// The 8_8_8_8 format with the stream's own flags (integer / scaled / signed)
constexpr std::uint32_t WideFormat(std::uint32_t format) {
    return (format & ~TypeMask) | Type8_8_8_8;
}

/// The stream's destination selects with its first `bytes` lanes moved to components first..
/// (the other lanes keep their constant 0 / 1)
constexpr std::uint32_t Mask(std::uint32_t mask, std::uint32_t bytes, std::uint32_t first) {
    for (std::uint32_t i = 0; i < bytes && i < 4; i++) {
        const std::uint32_t shift = 24 - 8 * i;
        mask = (mask & ~(0xFFu << shift)) | ((i + first) << shift);
    }
    return mask;
}

/// One stream of a loader as PlanRepack sees it
struct Stream {
    std::uint32_t format; // GX2 format
    std::uint32_t bytes;  // bytes it fetches (elements x element size)
    std::uint32_t offset; // in the guest vertex
    bool swapped;         // gx2_s16swap: a byte-swapped 16-bit stream (always repacked)
};

/// A word-fetched stream's GX2 fields
struct Fetch {
    std::uint32_t offset; // the aligned word
    std::uint32_t format; // 8_8_8_8 with the stream's flags
    std::uint32_t mask;   // destination selects
};

/// The fields of a stream the plan word-fetches (For(...).ok), from its destination selects
constexpr Fetch Rewrite(const Stream& s, std::uint32_t mask) {
    const Select sel = For(s.format, s.bytes, s.offset);
    return {sel.offset, WideFormat(s.format), Mask(mask, s.bytes, sel.first)};
}

/// A loader's plan: repack (as before), or not; word = the streams (bits) fetched by word
struct Plan {
    bool repack = false;
    std::uint32_t word = 0;
};

/// PlanRepack's rule (vtxalign: unaligned stride, base (vtxinplace) or offset; gx2_s16swap), with
/// word fetch (word_fetch) for the offsets it can serve. A loader that still needs a repack for any
/// reason is repacked whole, with no word fetch. word_fetch = false: exactly the old rule.
inline Plan PlanLoader(std::uint32_t stride, bool base_unaligned, const Stream* s, std::uint32_t n,
                       bool align_on, bool swap_on, bool word_fetch) {
    Plan p;
    if (align_on) {
        p.repack = (stride & 3) != 0 || base_unaligned;
        for (std::uint32_t i = 0; i < n; i++) {
            if ((s[i].offset & 3) == 0)
                continue;
            if (word_fetch && For(s[i].format, s[i].bytes, s[i].offset).ok)
                p.word |= 1u << i;
            else
                p.repack = true;
        }
    }
    if (swap_on)
        for (std::uint32_t i = 0; i < n; i++)
            p.repack |= s[i].swapped;
    if (p.repack)
        p.word = 0;
    return p;
}

} // namespace GX2::WordFetch
