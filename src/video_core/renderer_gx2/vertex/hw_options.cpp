// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The switches of the GPU vertex paths (hw_options.h), kept in Vertex::g_opt

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>
#include <sys/stat.h>
#include "common/logging/log.h"
#include "common/wiiu_home.h"
#include "video_core/renderer_gx2/vertex/hw_draw.h"
#include "video_core/renderer_gx2/vertex/hw_options.h"

namespace GX2 {

namespace Vertex {
HwOptions g_opt;
HwCounters g_count{};
} // namespace Vertex

using Vertex::g_opt;

int g_dbg_draw = 0;
bool g_gs_gpu_skip = false;

namespace {
// <hex>[,<hex>...]; zero entries kept or skipped
std::vector<u64> HexList(const std::string& list, bool keep_zero) {
    std::vector<u64> out;
    for (std::size_t pos = 0; pos < list.size();) {
        const std::size_t end = std::min(list.find(',', pos), list.size());
        const u64 h = std::strtoull(list.substr(pos, end - pos).c_str(), nullptr, 16);
        if (keep_zero || h)
            out.push_back(h);
        pos = end + 1;
    }
    return out;
}
} // namespace

bool HardwareVertexShaders() {
    return RasterizerGX2::HardwareShaders();
}

void SetHardwareVertexShaders(bool on) {
    RasterizerGX2::SetHardwareShaders(on);
}

bool RasterizerGX2::HardwareShaders() {
    return g_opt.hardware_shaders;
}

void RasterizerGX2::SetHardwareShaders(bool on) {
    g_opt.hardware_shaders = on;
    LOG_INFO(Render, "GX2 hardware vertex shaders {}", on ? "on" : "off");
}

void SetVerticesInPlace(bool on) {
    g_opt.vertices_in_place = on;
}

void SetIndexedInPlace(bool on, bool indices_in_place) {
    g_opt.vip_on = on;
    g_opt.vip_idx_in_place = indices_in_place;
}

void SetHardwareLit(bool on) {
    g_opt.hardware_lit = on;
}

void SetUniformFlags(bool on) {
    g_opt.uniform_flags = on;
}

bool UniformFlags() {
    return g_opt.uniform_flags;
}

void SetUniformReuse(bool on) {
    g_opt.uniform_reuse = on;
}

void SetUniformDelta(bool on) {
    g_opt.uniform_delta = on;
}

void SetHwAccurateMul(bool on) {
    g_opt.hw_accurate_mul = on;
}

void SetIntAttributes(bool on) {
    g_opt.int_attributes = on;
}

void SetCpuVertexShaders(const std::string& list) {
    g_opt.cpu_vs_hashes = HexList(list, true);
    if (!g_opt.cpu_vs_hashes.empty())
        LOG_INFO(Render, "GX2 cpuvs: {} shader configurations on the CPU", g_opt.cpu_vs_hashes.size());
}

void SetCpuPrograms(const std::string& list) {
    // cpuprog=<hex>[,<hex>...] (debug): these PICA programs (any configuration) draw on the CPU
    g_opt.cpu_programs = HexList(list, false);
}

void SetDebugProgram(u64 hash, bool b0) {
    g_opt.debug_program_b0 = b0;
    g_opt.debug_program = hash;
}

void SetS16SwappedCopy(bool on) {
    g_opt.s16_swapped_copy = on;
}

void SetFetch8888(bool on) {
    g_opt.fetch_8_8_as_8888 = on;
    LOG_INFO(Render, "GX2 2-byte attributes fetched as 8_8_8_8 {}", on ? "on" : "off");
}

void SetAddressProgramsOnCpu(bool on) {
    g_opt.address_programs_cpu = on;
    LOG_INFO(Render, "GX2 all address-register programs on the CPU {}", on ? "on" : "off");
}

void SetVertexAlign(bool on) {
    g_opt.vertex_align = on;
    LOG_INFO(Render, "GX2 vertex repack for unaligned layouts {}", on ? "on" : "off");
}

void SetVertexWordFetch(bool on) {
    g_opt.word_fetch = on;
    LOG_INFO(Render, "GX2 unaligned byte attributes fetched from their aligned word {}", on ? "on" : "off");
}

void SetDumpVertexGlsl(bool on) {
    g_opt.dump_vertex_glsl = on;
    if (on)
        mkdir(Common::WiiUHome("glsl").c_str(), 0777);
}

void SetGlslVariant(const std::string& name) {
    g_opt.glsl_variant = name;
    if (!name.empty())
        LOG_INFO(Render, "GLSL overrides from glsl/{}/", name);
}

void SetAddressProgramsOnGpu(bool on) {
    g_opt.address_programs_on_gpu = on;
    LOG_INFO(Render, "GX2 hw VS for address-register programs {}", on ? "on" : "off");
}

void SetPredSiteCpu(bool on) {
    g_opt.pred_site_cpu = on;
}

void SetNestedIndexOnCpu(bool on) {
    g_opt.nested_index_cpu = on;
    LOG_INFO(Render, "GX2 nested-index vertex shaders on the CPU {}", on ? "on" : "off");
}

} // namespace GX2
