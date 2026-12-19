// Copyright Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The pixel stage of a pipeline (core/pipeline.cpp: RasterizerGX2::GetPipeline):
//   source     PixelShaders::Source (this file): the PICA fragment GLSL plus the debug edits
//   compile    one of three ways, by key: shared shaders per stage (gx2_psshare,
//              pixel/shared_shaders.h; async there with gx2_async), whole programs on core 0
//              (gx2_async without gx2_psshare, pixel/async_compile.h) or at once (pixel/shader_cache.h)
//   result     ready (pipeline->program), stand-in (pipeline->standin_block >= 0: the general
//              shader of pixel/standin.h while the real one compiles) or skip (nullptr; the
//              rasterizer's `pending` says why: vertex, pixel or not covered)

#pragma once

#include <string>
#include "common/common_types.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"

namespace GX2::PixelShaders {

/// The fragment GLSL of a configuration, with the DebugMask (256-16384) and redpipe / pipeout edits
std::string Source(const Pica::Shader::FSConfig& config, const Pica::Shader::UserConfig& user,
                   u64 pipeline_hash);

/// A "shaderdump" file (content or the SD folder): each new pipeline's sources to
/// <SD folder>/shaders/<hash>.{vert,frag}, to compile them on the PC
void DumpSources(u64 pipeline_hash, const std::string& vs_source, const std::string& fs_source);

} // namespace GX2::PixelShaders
