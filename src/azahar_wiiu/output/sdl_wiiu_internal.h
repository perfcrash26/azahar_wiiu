// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// GPU present needs the GX2Texture behind an SDL_Texture. SDL keeps it in internal structs; these
// mirror SDL 2.32 (src/render/SDL_sysrender.h, src/render/wiiu/SDL_render_wiiu.h). The frontend
// checks the mirror against values it knows (size) and falls back to the CPU path on a mismatch.

#include <SDL.h>
#include <coreinit/time.h>
#include <gx2/sampler.h>
#include <gx2/surface.h>
#include <gx2/texture.h>

namespace SdlWiiU {

struct Texture { // SDL_Texture
    const void* magic;
    Uint32 format;
    int access;
    int w;
    int h;
    int modMode;
    SDL_BlendMode blendMode;
    SDL_ScaleMode scaleMode;
    SDL_Color color;
    SDL_Renderer* renderer;
    SDL_Texture* native;
    void* yuv;
    void* pixels;
    int pitch;
    SDL_Rect locked_rect;
    SDL_Surface* locked_surface;
    Uint32 last_command_generation;
    void* driverdata;
};

struct TextureData { // WIIU_TextureData
    GX2Sampler sampler;
    GX2Texture texture;
    GX2ColorBuffer cbuf;
    OSTime timestamp;
};

/// The GX2 data of an SDL texture of size w x h, or nullptr if the layout doesn't match
inline TextureData* Data(SDL_Texture* texture, int w, int h) {
    auto* t = reinterpret_cast<Texture*>(texture);
    if (!t || t->w != w || t->h != h || !t->driverdata)
        return nullptr;
    auto* d = static_cast<TextureData*>(t->driverdata);
    if (d->texture.surface.width != static_cast<uint32_t>(w) ||
        d->texture.surface.height != static_cast<uint32_t>(h))
        return nullptr;
    return d;
}

} // namespace SdlWiiU
