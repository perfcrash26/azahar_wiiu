// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// gsgpu (default 1, keys.cpp): geometry-shader draws on the GPU (design notes not
// included). The PICA VS and a straight-line point-mode GS compile into one
// GX2 vertex shader (r700/picavs.h CompileGs), drawn instanced: one instance per point, the vertex id
// is the corner (the EMIT whose outputs it takes), the index list is the compiler's GsTopology.
// The pure parts (host tests: wiiu/tests/host/gx2/gsgpu_test.cpp): the route rule on the registers,
// the compiler's inputs, the program key, the per-instance vertex list, the GS uniform block and the
// GS state the CPU path leaves behind. The draw: vertex/gs_draw.cpp.
//
// GS state Azahar keeps between draws, and what a GPU GS draw does with it:
// - gs_setup.uniforms.b[15]: set after every GS invocation (geometry_pipeline.cpp); AfterDraw sets it.
// - The GS unit's temporaries, both output banks, the bank selector, the emitter's three slots and
//   SETEMIT state: left as the last CPU invocation left them. A covered program never reads them
//   (coverage: no temp / output read before it is written in the invocation, SETEMIT before the
//   first EMIT, prim emits only with all three slots written this invocation; the banks are
//   symmetric, so the starting bank does not change what is emitted). Only an uncovered program
//   that reads registers it did not write could see the difference: undefined leftovers on the
//   hardware too, not emulated.
// - The point-mode attribute buffer (GeometryPipeline_Point): with GS inputs == VS outputs it is
//   empty after every vertex; the GPU path never fills it.
// - The primitive assembler: Shader topology, each prim emit sends three vertices, so an empty
//   assembler (required) stays empty, its winding flag cleared.

#include <string>
#include <vector>
#include "common/common_types.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/r700/picavs.h"

namespace Pica {
struct RegsInternal;
struct ShaderSetup;
} // namespace Pica
namespace Pica::Shader::Generator {
struct VSPicaUniformData;
}

namespace GX2::GsGpu {

/// Where a geometry-shader draw went, and why not the GPU (counted per draw, HWVS line)
enum class Reason : u8 {
    Gpu,        // drawn on the GPU
    Off,        // gsgpu=0
    NotPoint,   // GS mode not Point (or inputs to uniforms / variable primitives)
    Topology,   // triangle topology not Shader
    VsOutputs,  // vs_outmap_total (a / b) != the number of VS output registers
    GsInputs,   // GS inputs per invocation != VS outputs (more than one point per invocation)
    Assembler,  // the primitive assembler holds vertices of an earlier draw
    NotCovered, // the compiler did not take the pair (its reasons: VSPATH line)
    Path,       // no direct GPU vertex path (vspath not gx2)
    Lighting,   // hwlit=0 and lighting on
    Shadow,     // shadow rendering
    VsOnCpu,    // the VS draws on the CPU by the HW VS rules (debug keys, predicate site)
    Pending,    // the pipeline is still compiling
    NoData,     // no vertex data, or too large
    Count
};
/// Log lines only (not in the Exp release build): a reason's name, and the HWVS gs line's tail for
/// counts by reason (Count entries): ", <name> <n>" for each one counted; total = their sum
const char* Name(Reason why);
std::string CpuReasons(const u64* counts, u64& total);

/// The register rule: Gpu when this GS draw may take the GPU path (the compiler decides the rest)
Reason Route(const Pica::RegsInternal& regs, bool on, bool assembler_empty);

/// The compiler's inputs for the draw's VS + GS pair (code pointers into the setups)
void FillInputs(const Pica::RegsInternal& regs, const Pica::ShaderSetup& vs,
                const Pica::ShaderSetup& gs, const u8 load_flags[16], bool sanitize_mul,
                i9::VsInput& vin, i9::GsInput& gin);

/// The compiled pair's key: program / swizzle hashes and every register FillInputs reads
u64 Key(const Pica::RegsInternal& regs, u64 vs_code, u64 vs_swizzle, u64 gs_code, u64 gs_swizzle,
        const u8 load_flags[16], bool sanitize_mul);

/// The source vertex of each instance (= point): vertex_offset + n, or index[n] (little-endian u8 /
/// u16) for indexed draws. Returns the instance count.
u32 InstanceSources(bool indexed, u32 count, u32 vertex_offset, const u8* indices, bool index_u16,
                    std::vector<u32>& out);

/// gs_pica_data (uniform block 2): the GS unit's uniforms, converted as vs_pica_data
void PackUniforms(const Pica::ShaderSetup& gs, Pica::Shader::Generator::VSPicaUniformData& out);

/// The GS state the CPU path leaves after `invocations` GS invocations: b15 set
void AfterDraw(Pica::ShaderSetup& gs, u32 invocations);

// Per-instance loader streams (gsfix 12-22). A per-instance FLOAT_32 stream (one component)
// fetched with endian swap NONE from the guest's little-endian words gives wrong values on the
// console and in Cemu (Pokemon OR title: thick orange smoke over Groudon); the same values as
// big-endian words fetched 8IN32 give the CPU path's picture (also NONE as FLOAT_32_32_32_32, or
// NONE for the 3-component streams alone). The mechanism is unknown. GS draws therefore fetch
// every 32-bit float stream 8IN32 from a word-swapped copy (arrays.cpp: the repacked copy).
constexpr u32 kSwap8In32 = 2; // GX2_ENDIAN_SWAP_8_IN_32
/// FLOAT_32, FLOAT_32_32, FLOAT_32_32_32, FLOAT_32_32_32_32 (GX2AttribFormat)
constexpr bool IsFloat32Format(u32 format) {
    return format == 0x806 || format == 0x80d || format == 0x811 || format == 0x813;
}
/// The endian swap of a loader stream in a GS (per-instance) draw: 8IN32 for 32-bit floats
constexpr u32 InstanceStreamSwap(u32 format, u32 swap) {
    return IsFloat32Format(format) ? kSwap8In32 : swap;
}
/// The copy an 8IN32 stream reads: each 4-byte word reversed
inline void SwapWords(u8* p, u32 bytes) {
    for (u32 i = 0; i + 4 <= bytes; i += 4) {
        const u8 a = p[i], b = p[i + 1];
        p[i] = p[i + 3], p[i + 1] = p[i + 2], p[i + 2] = b, p[i + 3] = a;
    }
}

} // namespace GX2::GsGpu
