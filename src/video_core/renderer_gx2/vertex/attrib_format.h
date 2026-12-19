// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// PICA vertex attribute formats and topologies as GX2 fetch formats and primitive modes

#include <gx2/enum.h>
#include "video_core/pica/regs_pipeline.h"

namespace GX2::Vertex {

/// 8/16-bit integers convert to float without normalizing; `fetch8888` (fetch8888=1, A/B):
/// 2-element bytes fetched as 8_8_8_8
inline GX2AttribFormat AttribFormat(Pica::PipelineRegs::VertexAttributeFormat format, u32 elements,
                                    bool fetch8888) {
    using F = Pica::PipelineRegs::VertexAttributeFormat;
    u32 type;
    u32 flags = GX2_ATTRIB_FLAG_SCALED;
    switch (format) {
    case F::BYTE:
    case F::UBYTE:
        type = elements == 1                ? GX2_ATTRIB_TYPE_8
               : elements == 2 && !fetch8888 ? GX2_ATTRIB_TYPE_8_8
                                             : GX2_ATTRIB_TYPE_8_8_8_8;
        if (format == F::BYTE)
            flags |= GX2_ATTRIB_FLAG_SIGNED;
        break;
    case F::SHORT:
        type = elements == 1   ? GX2_ATTRIB_TYPE_16
               : elements == 2 ? GX2_ATTRIB_TYPE_16_16
                               : GX2_ATTRIB_TYPE_16_16_16_16;
        flags |= GX2_ATTRIB_FLAG_SIGNED;
        break;
    case F::FLOAT:
    default:
        type = elements == 1   ? GX2_ATTRIB_TYPE_32_FLOAT
               : elements == 2 ? GX2_ATTRIB_TYPE_32_32_FLOAT
               : elements == 3 ? GX2_ATTRIB_TYPE_32_32_32_FLOAT
                               : GX2_ATTRIB_TYPE_32_32_32_32_FLOAT;
        break;
    }
    return static_cast<GX2AttribFormat>(flags | type);
}

/// 8/16-bit integers as integers (intattr): the shader converts them to float
inline GX2AttribFormat AttribFormatInt(Pica::PipelineRegs::VertexAttributeFormat format,
                                       u32 elements, bool fetch8888) {
    using F = Pica::PipelineRegs::VertexAttributeFormat;
    const bool byte = format == F::BYTE || format == F::UBYTE;
    const u32 type = byte ? (elements == 1                ? GX2_ATTRIB_TYPE_8
                             : elements == 2 && !fetch8888 ? GX2_ATTRIB_TYPE_8_8
                                                           : GX2_ATTRIB_TYPE_8_8_8_8)
                          : (elements == 1   ? GX2_ATTRIB_TYPE_16
                             : elements == 2 ? GX2_ATTRIB_TYPE_16_16
                                             : GX2_ATTRIB_TYPE_16_16_16_16);
    u32 flags = GX2_ATTRIB_FLAG_INTEGER;
    if (format != F::UBYTE)
        flags |= GX2_ATTRIB_FLAG_SIGNED;
    return static_cast<GX2AttribFormat>(flags | type);
}

/// Emulated memory is little-endian like the GPU, so no swap (GX2's DEFAULT swaps the big-endian
/// data the CPU writes)
constexpr GX2EndianSwapMode GuestSwap = GX2_ENDIAN_SWAP_NONE;

/// Destination selects: unused components read as 0, w as 1 (PICA's default fill)
constexpr u32 AttribMasks[] = {0, 0x00040405, 0x00010405, 0x00010205, 0x00010203};
/// Integer fetches: missing components 0 (the shader sets w = 1, AttribLoadFlags::OneW)
constexpr u32 AttribMasksInt[] = {0, 0x00040404, 0x00010404, 0x00010204, 0x00010203};

inline GX2PrimitiveMode PrimitiveMode(Pica::PipelineRegs::TriangleTopology topology) {
    switch (topology) {
    case Pica::PipelineRegs::TriangleTopology::Strip:
        return GX2_PRIMITIVE_MODE_TRIANGLE_STRIP;
    case Pica::PipelineRegs::TriangleTopology::Fan:
        return GX2_PRIMITIVE_MODE_TRIANGLE_FAN;
    default:
        return GX2_PRIMITIVE_MODE_TRIANGLES;
    }
}

} // namespace GX2::Vertex
