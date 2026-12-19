// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include <gx2/shaders.h>
#include "common/common_types.h"

// Compiled CafeGLSL shader pairs on the SD card, so a shader is compiled once per card instead
// of once per run (47 ms for a typical 3DS fragment shader on the console). One append-only file
// per game (the frontend names it by title ID);
// an entry is keyed by a hash of both GLSL sources and holds both GX2 shader structs, their
// variable tables (names included) and program code. Entries are only valid for the CafeGLSL
// version and struct layout in the file header; anything else starts a new file.
namespace GX2::ShaderCache {

/// Where the cache lives (frontend, before the first compile); empty = no cache
void SetPath(const std::string& path);

/// A cached pair for these sources, or false. The shaders are allocated here and must be freed
/// with Free(), not CafeGLSL's FreeShaders.
bool Load(const std::string& vertex_source, const std::string& pixel_source,
          GX2VertexShader** vertex, GX2PixelShader** pixel);

/// Appends a freshly compiled pair
void Store(const std::string& vertex_source, const std::string& pixel_source,
           const GX2VertexShader* vertex, const GX2PixelShader* pixel);

void Free(GX2VertexShader* vertex, GX2PixelShader* pixel);

/// A vertex shader stored on its own (shared by many pipelines), or nullptr; never freed
GX2VertexShader* LoadVertex(const std::string& vertex_source);
void StoreVertex(const std::string& vertex_source, const GX2VertexShader* vertex);
/// The same for a pixel shader (gx2_psshare)
GX2PixelShader* LoadPixel(const std::string& pixel_source);
void StorePixel(const std::string& pixel_source, const GX2PixelShader* pixel);

/// Changes with every SetPath to another file
u32 Generation();

} // namespace GX2::ShaderCache
