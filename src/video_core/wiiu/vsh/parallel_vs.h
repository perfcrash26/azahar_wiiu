// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Parallel vertex shading of one CPU-shaded draw (PicaCore::LoadVertices): the vertex cache
// decides which vertices run the shader (it depends only on the indices), the shader runs on the
// vertex worker cores too (vertex_workers.h), then the outputs go to the geometry pipeline in order.

#pragma once

#include "common/common_types.h"
#include "common/swap.h"
#include "video_core/pica/output_vertex.h"

namespace Pica {

class GeometryPipeline;
class ShaderEngine;
class VertexLoader;
struct ShaderRegs;
struct ShaderSetup;

namespace ParallelVs {

struct Draw {
    const VertexLoader& loader;
    PAddr base_address;
    AttributeBuffer& input_default_attributes;
    const ShaderRegs& vs;
    ShaderEngine& engine;
    const ShaderSetup& setup;
    GeometryPipeline& geometry_pipeline;
    u32 num_vertices;
    u32 vertex_offset;
    bool is_indexed;
    bool index_u16;
    const u8* index_8;
    const u16_le* index_16;
};

/// Whether a draw of num_vertices goes to Run (workers on, a big enough draw, no geometry shader,
/// no PICA debugging)
bool Applies(u32 num_vertices, bool debugging, bool geometry_shader);
/// Shades the draw and submits its vertices to the geometry pipeline (GPU thread)
void Run(const Draw& draw);

} // namespace ParallelVs
} // namespace Pica
