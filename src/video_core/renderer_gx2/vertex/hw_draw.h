// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Inside the GPU vertex paths (vertex/*.cpp only): their switches, counters and the state of one
// hardware-vertex draw while it is set up. Other modules use hw_options.h and vertex_path.h.

#include <array>
#include <string>
#include <vector>
#include <gx2/shaders.h>
#include "common/common_types.h"
#include "video_core/renderer_gx2/core/rasterizer.h"

namespace GX2::Vertex {

/// The switches behind hw_options.h (defaults: before keys.cpp sets them)
struct HwOptions {
    bool hardware_shaders = false;
    // Vertex shaders CafeGLSL compiles with a control-flow stack of DeepStack or more (MK7's and
    // NSMB2's skinned models: 6) once came out garbled on GX2; since p108 they render right on the
    // console and in Cemu, so they run on GX2 by default (hwaddr=0 keeps them on the CPU, A/B)
    bool address_programs_on_gpu = true;
    bool address_programs_cpu = false; // addrcpu=1
    std::vector<u64> cpu_vs_hashes;    // cpuvs=
    std::vector<u64> cpu_programs;     // cpuprog= (PICA program hashes, as in HWVSRES/HWNEST lines)
    bool dump_vertex_glsl = false;
    std::string glsl_variant;
    bool int_attributes = false;
    bool hw_accurate_mul = true;
    bool uniform_reuse = true;
    bool uniform_delta = true; // unidelta=0: convert all 96 float uniforms per block (A/B)
    bool uniform_flags = false;
    bool hardware_lit = true; // lit draws on GX2 too (hwlit=0: on the CPU, as before p17b)
    bool vertices_in_place = false; // vtxinplace=1
    // vtxalign (default 1): Latte (R7xx) fetches vertex data only at 4-byte aligned offsets and
    // strides (Mesa's r600 repacks for the same reason; Cemu has no such limit). 3DS layouts pack
    // bytes and shorts tightly (NSMB2's bone indices and weights: the intro's Koopalings fell apart
    // on the console), so such loaders get a repacked copy with every attribute 4-byte aligned
    bool vertex_align = true;
    // vtxwordfetch (default 1, keys.cpp): with vtxalign, an unaligned byte attribute whose bytes lie in one
    // aligned word is fetched as 8_8_8_8 from that word (the mask selects its bytes), so the
    // loader needs no repack (NSMB2 u2@38) and I4 can place it (vertex/word_fetch.h)
    bool word_fetch = false;
    // I4 gx2_vtxinplace (gxlab k5p): indexed draws bind every vertex array in place at vertex 0, so
    // the indices need no rebase and sparse draws no gather; u16 indices are read in place
    // (GX2_INDEX_TYPE_U16_LE, gx2_vtxinplace_idx=1) or copied byte-swapped, u8 ones widened. Any
    // array that can not be bound in place (unaligned, CPU-written since, not contiguous) sends the
    // whole draw down the old path (copy / gather + rebase), counted as fallbacks. Off = the old path.
    bool vip_on = false;
    bool vip_idx_in_place = false;
    // depthpair (pokegfx): see route.cpp
    bool depth_pair = true;
    bool nested_index_cpu = false; // hwnest (default = not gx2_vs_gsel, keys.cpp)
    // gx2_vs_predcpu (I1, default = gx2_vs_gsel and not gx2_vs_cfsplit): a compiled VS with an
    // exec-mask predicate (OP2 ALU with UPDATE_EXECUTE_MASK) followed by more ALU groups in its
    // clause draws nothing on the console (gxlab kdd / vsdd, docs/gx2-facts.md); gsel removes the
    // generator's own sites, the compiler's scheduler can still make one: those programs draw on
    // the CPU (vertex/glsl/pred_scan.h)
    bool pred_site_cpu = false;
    // fetch8888=1 (A/B): 2-element byte attributes fetched as 8_8_8_8 (the extra two components
    // masked off). NSMB2's two-bone skinning (bone index / weight pairs, UINT_8_8) drew wrong on the
    // console GPU while single bytes (UINT_8) and colours (8_8_8_8) were right; Cemu draws all of them
    bool fetch_8_8_as_8888 = false;
    // gx2_s16swap=1 (Cemu only): signed 16-bit inputs of 2-4 elements go through a byte-swapped
    // copy. Cemu cannot decode little-endian signed 16_16 integer fetches ("Unsupported fmt 0f nfa 1
    // signed 1 endian 0"): OoT3D texture coordinates came out as garbage there
    bool s16_swapped_copy = false;
    u64 debug_program = 0;         // vsdbg
    bool debug_program_b0 = false; // vsdbgb0
};
extern HwOptions g_opt;

/// Control-flow stack depth from which a CafeGLSL vertex shader counts as deep (hwaddr)
constexpr u32 DeepStack = 5;

/// The HWVS and VTXIP lines' counts (since the last line)
struct HwCounters {
    u64 draws, vertices, fallbacks, too_large, gathered, pending;
    u64 cpu_gs, cpu_lighting, cpu_shadow; // why draws stay on the CPU
    u64 addr_cpu, nest_cpu, pred_cpu, pair_cpu;
    u64 repacked_arrays, repacked_bytes, inplace_arrays; // repacked: copies made (once per array)
    u64 vip_draws, vip_fallbacks, vip_idx_placed, vip_gather_saved;
    // Counted only with kLogCounts (vertex_path.h):
    u64 word_arrays, word_streams; // vtxwordfetch: loader plans with word-fetched streams
    // gsgpu: geometry-shader draws on the GPU (and their points), and why the others stayed on the
    // CPU (by GsGpu::Reason; also counted in cpu_gs)
    u64 gs_gpu, gs_points;
    std::array<u64, 16> gs_cpu;
};
extern HwCounters g_count;

/// The last DrawHardwareVertices fallback was a pipeline still compiling (gx2async): transient,
/// so depthpair does not record that geometry (route.cpp)
extern bool g_pipeline_pending;

/// The HWVS (and VTXIP, VTXWF, LUTRING) lines, every 2 s (draw.cpp)
void LogSummaryEvery2s(std::size_t fetch_shaders);
/// Its HWVS gs line (gsgpu, gs_draw.cpp)
void LogGsCounts();

} // namespace GX2::Vertex

namespace GX2 {

/// One hardware-vertex draw while DrawHardwareVertices sets it up
struct RasterizerGX2::HwDraw {
    bool is_indexed;
    u32 index_min, index_max, input_size; // AnalyzeVertexArray
    u32 vertex_count; // index_max - index_min + 1
    u32 count;        // vertices drawn (PICA num_vertices)
    bool index_u16;
    const u8* index_source; // the guest's indices (indexed draws)
    PAddr base_address;
    // As ShaderUnit::LoadInput: attributes 0..max_input_attribute_index each feed one register (a
    // later attribute overwrites an earlier one on the same register), and a default attribute
    // wins over loader data (VertexLoader::LoadVertex). source_attr[reg] = the attribute that ends
    // up in reg, -1 if none.
    std::array<s32, 16> source_attr;
    bool use_gather = false; // copy only the used vertices (gather, compact: arrays.cpp)
    u32 copied;              // vertices copied per array
    std::array<GX2AttribStream, 32> streams{};
    u32 stream_count = 0;
    u32 buffer_index = 0;
    bool placed = false;     // I4: every array bound in place at vertex 0
    bool gs_instanced = false; // gsgpu: per-instance streams, 32-bit floats fetched 8IN32 (GsGpu::InstanceStreamSwap)
    u64 rep_data = 0;        // measrep=1: hash of the copied vertex data
};

/// One loader's arrays as BindLoaderArray lays them out
struct RasterizerGX2::LoaderLayout {
    u32 loader;
    u32 first_stream;
    std::array<u32, 12> stream_bytes{};  // bytes each stream of this loader fetches
    std::array<u32, 12> source_offset{}; // repack: where each stream's bytes are in a guest vertex
    bool repack = false;
    u32 stride;
    PAddr data_addr;
    u32 data_size;
    bool guarded_dynamic;
};

} // namespace GX2
