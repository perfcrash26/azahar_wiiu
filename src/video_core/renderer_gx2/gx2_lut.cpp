// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// LUT uploads: the PICA's lighting/fog/procedural-texture tables into GX2 textures, skipping
// re-sends identical to what is there (lutsame) and, for lighting + fog, keeping one texture per
// distinct contents so returning to known contents only rebinds (lutcache)

#include <bit>
#include <cstring>
#include <gx2/mem.h>
#include "common/hash.h"
#include "common/wiiu_perf.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/gx2_lut.h"
#include "video_core/renderer_gx2/gx2_rasterizer.h"
#include "video_core/wiiu_meas.h"

namespace GX2 {

namespace {
bool lut_skip_same = true; // lutsame=0 turns it off
bool lut_cache = false;     // lutcache=1 (W6b)
constexpr u32 LfCacheSlots = 16;
} // namespace

void SetLutSkipSame(bool on) {
    lut_skip_same = on;
}

void SetLutCache(bool on) {
    lut_cache = on;
}

void RasterizerGX2::LutTexture::Create(u32 texels, GX2SurfaceFormat format, u32 texel_size) {
    GX2Surface& surface = texture.surface;
    surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    surface.width = LUT_WIDTH;
    surface.height = (texels + LUT_WIDTH - 1) / LUT_WIDTH;
    surface.depth = 1;
    surface.mipLevels = 1;
    surface.format = format;
    surface.aa = GX2_AA_MODE1X;
    surface.use = GX2_SURFACE_USE_TEXTURE;
    surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    GX2CalcSurfaceSizeAndAlignment(&surface);
    surface.image = AllocGPU(surface.imageSize, surface.alignment);
    std::memset(surface.image, 0, surface.imageSize);
    texture.viewFirstMip = 0;
    texture.viewNumMips = 1;
    texture.viewFirstSlice = 0;
    texture.viewNumSlices = 1;
    texture.compMap = 0x00010203;
    GX2InitTextureRegs(&texture);
    Commit();
}

void RasterizerGX2::LutTexture::Release() {
    FreeGPU(texture.surface.image);
    texture.surface.image = nullptr;
}

u8* RasterizerGX2::LutTexture::Texel(u32 index, u32 texel_size) {
    const u32 row = index / LUT_WIDTH;
    const u32 column = index % LUT_WIDTH;
    return static_cast<u8*>(texture.surface.image) +
           (row * texture.surface.pitch + column) * texel_size;
}

void RasterizerGX2::LutTexture::Commit() {
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, texture.surface.image,
                  texture.surface.imageSize);
}

void RasterizerGX2::WriteAllLightFog(LutTexture& tex) {
    // Every lighting table and the fog table from the shadows (raw PICA entries; never-sent tables
    // are zero there, as in a fresh texture)
    using LightEntry = std::decay_t<decltype(pica.lighting.luts[0][0])>;
    using FogEntry = std::decay_t<decltype(pica.fog.lut[0])>;
    for (u32 index = 0; index < 24; index++) {
        for (u32 i = 0; i < LUT_SIZE; i++) {
            const auto e = std::bit_cast<LightEntry>(lut_shadow[index][i]);
            const Common::Vec2f entry{e.ToFloat(), e.DiffToFloat()};
            StoreTexel(tex.Texel(index * LUT_SIZE + i, 8), &entry, 8);
        }
    }
    for (u32 i = 0; i < 128; i++) {
        const auto e = std::bit_cast<FogEntry>(lut_shadow[24][i]);
        const Common::Vec2f entry{e.ToFloat(), e.DiffToFloat()};
        StoreTexel(tex.Texel(FOG_LUT_OFFSET + i, 8), &entry, 8);
    }
    tex.Commit();
}

void RasterizerGX2::SyncAndUploadLUTs() {
    const bool lf_dirty = pica.lighting.lut_dirty || pica.fog.lut_dirty;
    if (!lf_dirty && !pica.proctex.table_dirty) {
        return;
    }
    static bool uploaded_once = false;
    if (g_exp_lutskip && uploaded_once) { // lutskip (ceiling experiment): tables never updated again
        pica.lighting.lut_dirty = 0;
        pica.fog.lut_dirty = false;
        pica.proctex.table_dirty = 0;
        return;
    }
    uploaded_once = true;
    // Tables the game re-sent unchanged are already in the LUT textures: drop them before
    // waiting (lutsame=0 turns it off, A/B). The shadows hold the raw PICA entries last written
    const auto unchanged = [this](const auto& table, u32* shadow, u32 bit) {
        static_assert(sizeof(table) <= sizeof(u32) * 256);
        if (lut_skip_same && (lut_shadow_valid >> bit & 1) &&
            std::memcmp(&table, shadow, sizeof(table)) == 0) {
            WiiUMeas::LutUpdate(false);
            return true;
        }
        std::memcpy(shadow, &table, sizeof(table));
        lut_shadow_valid |= u64{1} << bit;
        WiiUMeas::LutUpdate(true);
        return false;
    };
    u32 light = pica.lighting.lut_dirty;
    for (u32 bits = light; bits;) {
        const u32 index = std::countr_zero(bits);
        bits &= ~(1u << index);
        if (unchanged(pica.lighting.luts[index], lut_shadow[index].data(), index))
            light &= ~(1u << index);
    }
    bool fog = pica.fog.lut_dirty && !unchanged(pica.fog.lut, lut_shadow[24].data(), 24);
    auto& proctex = pica.proctex;
    const bool noise =
        proctex.noise_lut_dirty && !unchanged(proctex.noise_table, lut_shadow[25].data(), 25);
    const bool color_map =
        proctex.color_map_dirty && !unchanged(proctex.color_map_table, lut_shadow[26].data(), 26);
    const bool alpha_map =
        proctex.alpha_map_dirty && !unchanged(proctex.alpha_map_table, lut_shadow[27].data(), 27);
    const bool color = proctex.lut_dirty && !unchanged(proctex.color_table, lut_shadow[28].data(), 28);
    const bool diff =
        proctex.diff_lut_dirty && !unchanged(proctex.color_diff_table, lut_shadow[29].data(), 29);
    pica.lighting.lut_dirty = 0;
    pica.fog.lut_dirty = false;
    proctex.table_dirty = 0;
    if ((light || fog) && WiiUMeas::g_on) {
        // meas=1: key of the whole lighting+fog LUT contents after this update
        static std::array<u64, 25> table_hash{};
        for (u32 bits = light; bits; bits &= bits - 1) {
            const u32 index = std::countr_zero(bits);
            table_hash[index] = Common::ComputeHash64(lut_shadow[index].data(), 256 * 4);
        }
        if (fog)
            table_hash[24] = Common::ComputeHash64(lut_shadow[24].data(), 128 * 4);
        WiiUMeas::LutState(Common::ComputeHash64(table_hash.data(), sizeof(table_hash)));
    }
    if ((light || fog) && lut_cache) {
        for (u32 bits = light; bits; bits &= bits - 1) {
            const u32 index = std::countr_zero(bits);
            lf_table_hash[index] = Common::ComputeHash64(lut_shadow[index].data(), 256 * 4);
        }
        if (fog)
            lf_table_hash[24] = Common::ComputeHash64(lut_shadow[24].data(), 128 * 4);
        const u64 key = Common::ComputeHash64(lf_table_hash.data(), sizeof(lf_table_hash));
        lf_clock++;
        LfCacheEntry* hit = nullptr;
        for (auto& entry : lf_cache)
            if (entry.key == key)
                hit = &entry;
        if (!hit && lf_cache.size() < LfCacheSlots) {
            // A new texture: the GPU has never read it, so no wait
            if (lf_cache.capacity() < LfCacheSlots)
                lf_cache.reserve(LfCacheSlots); // entries never move (lf_current)
            hit = &lf_cache.emplace_back(LfCacheEntry{key, {}, 0});
            hit->tex.Create(LF_TEXELS, GX2_SURFACE_FORMAT_FLOAT_R32_G32, 8);
            WriteAllLightFog(hit->tex);
        } else if (!hit) {
            // Full: rewrite the least recently used one once the GPU is done with everything
            hit = &lf_cache[0];
            for (auto& entry : lf_cache)
                if (entry.last_use < hit->last_use)
                    hit = &entry;
            runtime.WaitIdle(TextureRuntime::WaitLut);
            hit->key = key;
            WriteAllLightFog(hit->tex);
        }
        hit->last_use = lf_clock;
        lf_current = &hit->tex;
        light = 0;
        fog = false;
    }
    if (!light && !fog && !noise && !color_map && !alpha_map && !color && !diff) {
        return;
    }
    // The GPU may still be reading the previous contents (a ring of LUT images was slower on the
    // console)
    runtime.WaitIdle(TextureRuntime::WaitLut);

    if (light || fog) {
        while (light) {
            const u32 index = std::countr_zero(light);
            light &= ~(1u << index);
            const auto& lut = pica.lighting.luts[index];
            for (u32 i = 0; i < lut.size(); i++) {
                const Common::Vec2f entry{lut[i].ToFloat(), lut[i].DiffToFloat()};
                StoreTexel(lut_lf.Texel(index * LUT_SIZE + i, 8), &entry, 8);
            }
        }
        if (fog) {
            for (u32 i = 0; i < pica.fog.lut.size(); i++) {
                const Common::Vec2f entry{pica.fog.lut[i].ToFloat(),
                                          pica.fog.lut[i].DiffToFloat()};
                StoreTexel(lut_lf.Texel(FOG_LUT_OFFSET + i, 8), &entry, 8);
            }
        }
        lut_lf.Commit();
    }

    const auto write_value_lut = [&](const auto& lut, u32 offset) {
        for (u32 i = 0; i < lut.size(); i++) {
            const Common::Vec2f entry{lut[i].ToFloat(), lut[i].DiffToFloat()};
            StoreTexel(lut_rg.Texel(offset + i, 8), &entry, 8);
        }
    };
    if (noise)
        write_value_lut(proctex.noise_table, PROCTEX_NOISE_OFFSET);
    if (color_map)
        write_value_lut(proctex.color_map_table, PROCTEX_COLOR_MAP_OFFSET);
    if (alpha_map)
        write_value_lut(proctex.alpha_map_table, PROCTEX_ALPHA_MAP_OFFSET);
    if (noise || color_map || alpha_map)
        lut_rg.Commit();
    if (color) {
        for (u32 i = 0; i < proctex.color_table.size(); i++) {
            const Common::Vec4f entry = proctex.color_table[i].ToVector() / 255.0f;
            StoreTexel(lut_rgba.Texel(PROCTEX_LUT_OFFSET + i, 16), &entry, 16);
        }
    }
    if (diff) {
        for (u32 i = 0; i < proctex.color_diff_table.size(); i++) {
            const Common::Vec4f entry = proctex.color_diff_table[i].ToVector() / 255.0f;
            StoreTexel(lut_rgba.Texel(PROCTEX_DIFF_LUT_OFFSET + i, 16), &entry, 16);
        }
    }
    if (color || diff)
        lut_rgba.Commit();
}

} // namespace GX2
