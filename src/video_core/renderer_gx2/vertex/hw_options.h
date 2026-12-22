// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// The switches of the GPU vertex paths (vspath=gx2 / glsl), set by keys.cpp before a game starts
// (most are A/B or debug keys; the defaults are the release behaviour)

#include <string>
#include "common/common_types.h"

namespace GX2 {

/// P2: PICA vertex shaders on GX2 (RasterizerGX2::SetHardwareShaders, for the frontend)
void SetHardwareVertexShaders(bool on);
bool HardwareVertexShaders();
/// hwaddr (default on since p108): also the deep-control-flow vertex shaders on GX2 (off: CPU)
void SetAddressProgramsOnGpu(bool on);
/// hwnest: vertex shaders with nested indexed uniform reads (text) on the CPU
void SetNestedIndexOnCpu(bool on);
/// gx2_vs_predcpu: compiled vertex shaders with a predicate-then-ALU site draw on the CPU
void SetPredSiteCpu(bool on);
/// depthpair: geometry drawn on the CPU path with depth writes keeps later draws of it on the CPU
void SetDepthPair(bool on);
/// addrcpu: every program with address-register uniform reads draws on the CPU
void SetAddressProgramsOnCpu(bool on);
/// fetch8888: 2-element byte attributes fetched as 8_8_8_8 (extra components masked off)
void SetFetch8888(bool on);
void SetS16SwappedCopy(bool on); // gx2_s16swap (Cemu only)
void SetDebugProgram(u64 hash, bool b0); // vsdbg, vsdbgb0 (diag)
extern int g_dbg_draw; // vsdbgdraw (diag): how non-indexed hardware-vertex draws are issued
/// cpuvs: comma-separated shader configuration hashes (hex) that draw on the CPU (debug)
void SetCpuVertexShaders(const std::string& list);
void SetCpuPrograms(const std::string& list);
/// vtxalign: repack vertex arrays whose stride or attribute offsets aren't 4-byte aligned
void SetVertexAlign(bool on);
/// vtxwordfetch: unaligned byte attributes inside one aligned word fetched as 8_8_8_8 from that
/// word (destination selects pick the bytes) instead of repacking the array (vertex/word_fetch.h)
void SetVertexWordFetch(bool on);
/// glsldump: write each hardware vertex shader's GLSL to <SD folder>/glsl/ (debug)
void SetDumpVertexGlsl(bool on);
/// glslvar=<name> (battery): hardware vertex shader overrides from glsl/<name>/ on the SD
void SetGlslVariant(const std::string& name);
// intattr: 8/16-bit vertex inputs fetched as integers, converted in the shader
void SetIntAttributes(bool on);
// hwmul=0: plain multiplies in the hardware vertex shaders (A/B)
void SetHwAccurateMul(bool on);
// unireuse=0: rebuild the PICA uniform block every hardware draw (A/B)
void SetUniformReuse(bool on);
/// uniflags=1 (D7): the rasterizer's vs/fs uniform blocks rebind the previous copy when its dirty
/// flags say unchanged, instead of comparing the whole block each draw (p53 GPUPROF: memcmp ~7.6%)
void SetUniformFlags(bool on);
bool UniformFlags();
// unidelta=0: convert all 96 float uniforms for every new PICA uniform block (A/B)
void SetUniformDelta(bool on);
// hwlit=0: draws with lighting on stay on the CPU vertex path
void SetHardwareLit(bool on);
// vtxinplace=1: GX2 reads guest vertex arrays in place (A/B)
void SetVerticesInPlace(bool on);
/// I4 gx2_vtxinplace: indexed draws with every array bound in place at vertex 0 (no rebase, no
/// gather); indices_in_place: u16 indices read in place (GX2_INDEX_TYPE_U16_LE), else swapped copies
void SetIndexedInPlace(bool on, bool indices_in_place);
/// gsgpuskip=1 (test only, with gsgpu=1): covered GS draws are routed and counted but not drawn
/// (negative control: which hashed frames see the GS draws)
extern bool g_gs_gpu_skip;

} // namespace GX2
