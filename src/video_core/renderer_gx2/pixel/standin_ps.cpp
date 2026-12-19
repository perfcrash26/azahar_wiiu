// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <gx2/mem.h>
#include "common/logging/log.h"
#include "video_core/renderer_gx2/pixel/shared_shaders.h"
#include "video_core/renderer_gx2/pixel/standin.h"
#include "video_core/renderer_gx2/pixel/standin_ps.h"
#include "video_core/renderer_gx2/core/util.h"

namespace GX2::Standin {

u32 g_standin = 0;
bool g_rt_wait = true;
bool g_log = false;

namespace {

struct EmbeddedBlock {
    const char* name;
    u32 offset, size;
};
struct EmbeddedSampler {
    const char* name;
    u32 type, location;
};
struct EmbeddedShader {
    std::span<const u32> regs, program;
    std::span<const EmbeddedBlock> blocks;
    std::span<const EmbeddedSampler> samplers;
    std::span<const GX2LoopVar> loops; // loop constants GX2SetPixelShader loads
};

#include "video_core/renderer_gx2/pixel/standin_ps.inc"

static_assert(std::size(Embedded) == NumVariants);
static_assert(sizeof(Regs0) == sizeof(GX2PixelShader::regs));

std::array<GX2PixelShader*, NumVariants> shaders{};

} // namespace

GX2PixelShader* PixelShader(int variant) {
    GX2PixelShader*& ps = shaders[variant];
    if (ps)
        return ps;
    const EmbeddedShader& e = Embedded[variant];
    ps = new GX2PixelShader{};
    std::memcpy(&ps->regs, e.regs.data(), sizeof(ps->regs));
    ps->size = static_cast<u32>(e.program.size_bytes());
    ps->program = AllocGPU(ps->size, GX2_SHADER_PROGRAM_ALIGNMENT);
    std::memcpy(ps->program, e.program.data(), ps->size);
    ps->mode = GX2_SHADER_MODE_UNIFORM_BLOCK;
    ps->uniformBlockCount = static_cast<u32>(e.blocks.size());
    ps->uniformBlocks = new GX2UniformBlock[e.blocks.size()];
    for (std::size_t i = 0; i < e.blocks.size(); i++)
        ps->uniformBlocks[i] = {e.blocks[i].name, e.blocks[i].offset, e.blocks[i].size};
    ps->samplerVarCount = static_cast<u32>(e.samplers.size());
    ps->samplerVars = new GX2SamplerVar[e.samplers.size()];
    for (std::size_t i = 0; i < e.samplers.size(); i++)
        ps->samplerVars[i] = {e.samplers[i].name,
                              static_cast<GX2SamplerVarType>(e.samplers[i].type),
                              e.samplers[i].location};
    ps->loopVarCount = static_cast<u32>(e.loops.size());
    ps->loopVars = new GX2LoopVar[e.loops.size()];
    std::copy(e.loops.begin(), e.loops.end(), ps->loopVars);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, ps->program, ps->size);
    return ps;
}

void Check() {
    int same = 0;
    for (int v = 0; v < NumVariants; v++) {
        std::string log;
        const GX2PixelShader* a = PixelShader(v);
        const GX2PixelShader* b = SharedShaders::CompilePixel(Source(v), log);
        if (!b) {
            LOG_ERROR(Render, "STANDINCHK v{} in-app compile failed: {}", v, log);
            continue;
        }
        const bool regs = std::memcmp(&a->regs, &b->regs, sizeof(a->regs)) == 0;
        const bool program =
            a->size == b->size && std::memcmp(a->program, b->program, a->size) == 0;
        bool tables = a->mode == b->mode && a->uniformBlockCount == b->uniformBlockCount &&
                      a->samplerVarCount == b->samplerVarCount && !b->initialValueCount &&
                      a->loopVarCount == b->loopVarCount &&
                      std::memcmp(a->loopVars, b->loopVars, a->loopVarCount * sizeof(GX2LoopVar)) == 0;
        for (u32 i = 0; tables && i < a->uniformBlockCount; i++)
            tables = UniformBlockLocation(b, a->uniformBlocks[i].name) ==
                         static_cast<s32>(a->uniformBlocks[i].offset) &&
                     a->uniformBlocks[i].size == b->uniformBlocks[i].size;
        for (u32 i = 0; tables && i < a->samplerVarCount; i++)
            tables = SamplerLocation(b, a->samplerVars[i].name) ==
                     static_cast<s32>(a->samplerVars[i].location);
        same += regs && program && tables;
        LOG_INFO(Render, "STANDINCHK v{} regs {} program {} ({} / {} bytes) tables {}", v,
                 regs ? "same" : "DIFFER", program ? "same" : "DIFFER", a->size, b->size,
                 tables ? "same" : "DIFFER");
    }
    LOG_INFO(Render, "STANDINCHK {} of {} variants identical to the in-app compile", same,
             static_cast<int>(NumVariants));
}

} // namespace GX2::Standin
