// Copyright 2017 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include "common/bit_field.h"
#include "common/color.h"
#include "common/common_types.h"
#include "common/vector_math.h"
#include "video_core/texture/etc1.h"

namespace Pica::Texture {

namespace {

constexpr std::array<std::array<u8, 2>, 8> etc1_modifier_table = {{
    {2, 8},
    {5, 17},
    {9, 29},
    {13, 42},
    {18, 60},
    {24, 80},
    {33, 106},
    {47, 183},
}};

union ETC1Tile {
    u64 raw;

    // Each of these two is a collection of 16 bits (one per lookup value)
    BitField<0, 16, u64> table_subindexes;
    BitField<16, 16, u64> negation_flags;

    unsigned GetTableSubIndex(unsigned index) const {
        return (table_subindexes >> index) & 1;
    }

    bool GetNegationFlag(unsigned index) const {
        return ((negation_flags >> index) & 1) == 1;
    }

    BitField<32, 1, u64> flip;
    BitField<33, 1, u64> differential_mode;

    BitField<34, 3, u64> table_index_2;
    BitField<37, 3, u64> table_index_1;

    union {
        // delta value + base value
        BitField<40, 3, s64> db;
        BitField<43, 5, u64> b;

        BitField<48, 3, s64> dg;
        BitField<51, 5, u64> g;

        BitField<56, 3, s64> dr;
        BitField<59, 5, u64> r;
    } differential;

    union {
        BitField<40, 4, u64> b2;
        BitField<44, 4, u64> b1;

        BitField<48, 4, u64> g2;
        BitField<52, 4, u64> g1;

        BitField<56, 4, u64> r2;
        BitField<60, 4, u64> r1;
    } separate;

    const Common::Vec3<u8> GetRGB(unsigned int x, unsigned int y) const {
        int texel = 4 * x + y;

        if (flip)
            std::swap(x, y);

        // Lookup base value
        Common::Vec3<int> ret;
        if (differential_mode) {
            ret.r() = static_cast<int>(differential.r);
            ret.g() = static_cast<int>(differential.g);
            ret.b() = static_cast<int>(differential.b);
            if (x >= 2) {
                ret.r() += static_cast<int>(differential.dr);
                ret.g() += static_cast<int>(differential.dg);
                ret.b() += static_cast<int>(differential.db);
            }
            ret.r() = Common::Color::Convert5To8(ret.r());
            ret.g() = Common::Color::Convert5To8(ret.g());
            ret.b() = Common::Color::Convert5To8(ret.b());
        } else {
            if (x < 2) {
                ret.r() = Common::Color::Convert4To8(static_cast<u8>(separate.r1));
                ret.g() = Common::Color::Convert4To8(static_cast<u8>(separate.g1));
                ret.b() = Common::Color::Convert4To8(static_cast<u8>(separate.b1));
            } else {
                ret.r() = Common::Color::Convert4To8(static_cast<u8>(separate.r2));
                ret.g() = Common::Color::Convert4To8(static_cast<u8>(separate.g2));
                ret.b() = Common::Color::Convert4To8(static_cast<u8>(separate.b2));
            }
        }

        // Add modifier
        unsigned table_index =
            static_cast<int>((x < 2) ? table_index_1.Value() : table_index_2.Value());

        int modifier = etc1_modifier_table[table_index][GetTableSubIndex(texel)];
        if (GetNegationFlag(texel))
            modifier *= -1;

        ret.r() = std::clamp(ret.r() + modifier, 0, 255);
        ret.g() = std::clamp(ret.g() + modifier, 0, 255);
        ret.b() = std::clamp(ret.b() + modifier, 0, 255);

        return ret.Cast<u8>();
    }
};

} // anonymous namespace

Common::Vec3<u8> SampleETC1Subtile(u64 value, unsigned int x, unsigned int y) {
    ETC1Tile tile{value};
    return tile.GetRGB(x, y);
}

void DecodeETC1Subtile(u64 value, Common::Vec3<u8> out[16]) {
    const ETC1Tile tile{value};
    const bool flip = tile.flip;
    // Base colour per half (x < 2 / x >= 2 after the flip), as GetRGB computes it
    int base[2][3];
    if (tile.differential_mode) {
        const int r = static_cast<int>(tile.differential.r);
        const int g = static_cast<int>(tile.differential.g);
        const int b = static_cast<int>(tile.differential.b);
        const int r2 = r + static_cast<int>(tile.differential.dr);
        const int g2 = g + static_cast<int>(tile.differential.dg);
        const int b2 = b + static_cast<int>(tile.differential.db);
        base[0][0] = Common::Color::Convert5To8(r);
        base[0][1] = Common::Color::Convert5To8(g);
        base[0][2] = Common::Color::Convert5To8(b);
        base[1][0] = Common::Color::Convert5To8(r2);
        base[1][1] = Common::Color::Convert5To8(g2);
        base[1][2] = Common::Color::Convert5To8(b2);
    } else {
        base[0][0] = Common::Color::Convert4To8(static_cast<u8>(tile.separate.r1));
        base[0][1] = Common::Color::Convert4To8(static_cast<u8>(tile.separate.g1));
        base[0][2] = Common::Color::Convert4To8(static_cast<u8>(tile.separate.b1));
        base[1][0] = Common::Color::Convert4To8(static_cast<u8>(tile.separate.r2));
        base[1][1] = Common::Color::Convert4To8(static_cast<u8>(tile.separate.g2));
        base[1][2] = Common::Color::Convert4To8(static_cast<u8>(tile.separate.b2));
    }
    const unsigned table[2] = {static_cast<unsigned>(tile.table_index_1.Value()),
                               static_cast<unsigned>(tile.table_index_2.Value())};
    const u32 sub = static_cast<u32>(tile.table_subindexes.Value());
    const u32 neg = static_cast<u32>(tile.negation_flags.Value());
    for (unsigned x = 0; x < 4; x++) {
        for (unsigned y = 0; y < 4; y++) {
            const unsigned texel = 4 * x + y;
            const unsigned half = (flip ? y : x) >= 2;
            int modifier = etc1_modifier_table[table[half]][(sub >> texel) & 1];
            if ((neg >> texel) & 1)
                modifier *= -1;
            out[texel] = Common::Vec3<int>{std::clamp(base[half][0] + modifier, 0, 255),
                                           std::clamp(base[half][1] + modifier, 0, 255),
                                           std::clamp(base[half][2] + modifier, 0, 255)}
                             .Cast<u8>();
        }
    }
}

} // namespace Pica::Texture
