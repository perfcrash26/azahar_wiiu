// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <cafeglsl/CafeGLSLCompiler.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <coreinit/cache.h>
#include <coreinit/memdefaultheap.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include "common/wiiu_perf.h"
#include "common/assert.h"
#include "common/hash.h"
#include "common/logging/log.h"
#include "video_core/renderer_gx2/vertex/glsl/cf_split.h"
#include "video_core/renderer_gx2/pixel/shader_cache.h"
#include "video_core/renderer_gx2/pixel/async_compile.h"
#include "video_core/renderer_gx2/pixel/shared_shaders.h"
#include "video_core/wiiu_meas.h"
#include "video_core/renderer_gx2/core/util.h"
#include "video_core/renderer_gx2/diag/census_wiiu.h"

namespace GX2 {

void* AllocGPU(u32 size, u32 alignment) {
    void* ptr = MEMAllocFromDefaultHeapEx(size, static_cast<int>(alignment));
    ASSERT_MSG(ptr, "GX2: out of memory allocating {} bytes", size);
    // 0x200000: GX2 memory is not zeroed on the console; poison it (NaN floats) so Cemu shows
    // reads of memory nobody wrote
    if (DebugMask() & 0x200000) {
        std::memset(ptr, 0xFF, size);
        DCFlushRange(ptr, size);
    }
    return ptr;
}

void FreeGPU(void* ptr) {
    if (ptr) {
        MEMFreeToDefaultHeap(ptr);
    }
}

StreamBuffer::StreamBuffer(u32 size)
    : base{static_cast<u8*>(AllocGPU(size, GX2_UNIFORM_BLOCK_ALIGNMENT))}, capacity{size} {}

StreamBuffer::~StreamBuffer() {
    FreeGPU(base);
}

u8* StreamBuffer::Allocate(u32 size, u32 alignment) {
    ASSERT(size <= capacity);
    u32 start = (offset + alignment - 1) & ~(alignment - 1);
    if (start + size > capacity) {
        // Everything behind us may still be queued for the GPU
        {
            WiiUPerf::Scope perf_wait(WiiUPerf::Sub::Gx2Wait);
            Census::WaitScope census_wait(Census::WaitAt::Ring);
            GX2DrawDone();
        }
        start = 0;
        generation++;
    }
    offset = start + size;
    // 0x200000: poison what follows, so a shader reading past its block or buffer sees NaNs
    if (DebugMask() & 0x200000) {
        const u32 tail = std::min<u32>(256, capacity - offset);
        std::memset(base + offset, 0xFF, tail);
        DCFlushRange(base + offset, tail);
    }
    return base + start;
}

u8* StreamBuffer::Reserve(u32 min_size, u32 alignment, u32* available) {
    u8* ptr = Allocate(min_size, alignment);
    *available = capacity - static_cast<u32>(ptr - base);
    offset = capacity;
    return ptr;
}

void StreamBuffer::Finish(u8* ptr, u32 used) {
    offset = static_cast<u32>(ptr - base) + used;
}

void StreamBuffer::Commit(void* ptr, u32 size, GX2InvalidateMode mode) {
    WiiUPerf::Scope scope(WiiUPerf::Sub::Gx2Commit);
    GX2Invalidate(static_cast<GX2InvalidateMode>(mode | GX2_INVALIDATE_MODE_CPU), ptr, size);
}

void StreamBuffer::FlushAll() {
    DCFlushRange(base, capacity);
}

void StreamBuffer::InvalidateAll() {
    GX2Invalidate(static_cast<GX2InvalidateMode>(
                      GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER |
                      GX2_INVALIDATE_MODE_UNIFORM_BLOCK | GX2_INVALIDATE_MODE_TEXTURE |
                      GX2_INVALIDATE_MODE_SHADER),
                  base, capacity);
}

u8* CachedBlock::Get(StreamBuffer& stream, const void* data, u32 size, GX2InvalidateMode mode) {
    if (BindCacheOn() && !(DebugMask() & (0x8000000 | off_bit)) && block &&
        generation == stream.Generation() && last.size() == size &&
        std::memcmp(last.data(), data, size) == 0) {
        WiiUMeas::Uniform(true, size);
        return block;
    }
    WiiUMeas::Uniform(false, size);
    block = stream.Allocate(size, GX2_UNIFORM_BLOCK_ALIGNMENT);
    // Allocate may wrap: read the generation after it
    generation = stream.Generation();
    ZeroStreamLines(block, size);
    CopySwapped32(block, data, size);
    StreamBuffer::Commit(block, size, mode);
    last.assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
    return block;
}

u8* CachedBlock::Reuse(const StreamBuffer& stream) const {
    if (BindCacheOn() && !(DebugMask() & (0x8000000 | off_bit)) && block &&
        generation == stream.Generation()) {
        return block;
    }
    return nullptr;
}

void SetChannelMask(GX2ChannelMask mask) {
    const auto none = static_cast<GX2ChannelMask>(0);
    GX2SetTargetChannelMasks(mask, none, none, none, none, none, none, none);
}

void CopySwapped32(void* dest, const void* source, std::size_t size) {
    auto* out = static_cast<u32*>(dest);
    const auto* in = static_cast<const u32*>(source);
    for (std::size_t i = 0; i < size / 4; i++) {
        out[i] = __builtin_bswap32(in[i]);
    }
}

namespace {

void InitCompiler() {
    static const bool initialized = [] {
        InitGLSLCompiler();
        LOG_INFO(Render, "CafeGLSL {}", GetGLSLCompilerVersion());
        return true;
    }();
    (void)initialized;
}


} // namespace

namespace {

template <typename Shader>
s32 FindUniformBlock(const Shader* shader, const char* name) {
    for (u32 i = 0; i < shader->uniformBlockCount; i++) {
        if (std::strcmp(shader->uniformBlocks[i].name, name) == 0) {
            return static_cast<s32>(shader->uniformBlocks[i].offset);
        }
    }
    return -1;
}

} // namespace

s32 UniformBlockLocation(const GX2VertexShader* shader, const char* name) {
    return FindUniformBlock(shader, name);
}

s32 UniformBlockLocation(const GX2PixelShader* shader, const char* name) {
    return FindUniformBlock(shader, name);
}

s32 SamplerLocation(const GX2PixelShader* shader, const char* name) {
    for (u32 i = 0; i < shader->samplerVarCount; i++) {
        if (std::strcmp(shader->samplerVars[i].name, name) == 0) {
            return static_cast<s32>(shader->samplerVars[i].location);
        }
    }
    return -1;
}

s32 SamplerLocation(const GX2VertexShader* shader, const char* name) {
    for (u32 i = 0; shader && i < shader->samplerVarCount; i++) {
        if (std::strcmp(shader->samplerVars[i].name, name) == 0) {
            return static_cast<s32>(shader->samplerVars[i].location);
        }
    }
    return -1;
}

s32 AttribLocation(const GX2VertexShader* shader, const char* name) {
    for (u32 i = 0; i < shader->attribVarCount; i++) {
        if (std::strcmp(shader->attribVars[i].name, name) == 0) {
            return static_cast<s32>(shader->attribVars[i].location);
        }
    }
    return -1;
}

namespace {
// gx2_vs_cfsplit: rewritten vertex shaders -> their compiled program (compile thread, emulation
// thread and the shader cache writer all reach it)
bool cf_split = false;
std::mutex cf_split_mutex;
std::unordered_map<const GX2VertexShader*, CfSplitOriginal> cf_split_originals;
} // namespace

void SetCfSplit(bool on) {
    cf_split = on;
}

void ApplyCfSplit(GX2VertexShader* vertex) {
    if (!cf_split || !vertex || !vertex->program) {
        return;
    }
    {
        std::scoped_lock lock{cf_split_mutex};
        if (cf_split_originals.contains(vertex)) {
            return;
        }
    }
    std::vector<u8> out;
    u32 gprs = 0;
    const u32 old_gprs = vertex->regs.sq_pgm_resources_vs & 0xFF;
    const CfSplitResult r = CfSplit(vertex->program, vertex->size, old_gprs, out, gprs);
    if (r.bail) {
        LOG_WARNING(Render, "CFSPLIT bail ({}) vs program {} bytes: left as compiled",
                    CfSplitBailName(r.bail), vertex->size);
        return;
    }
    if (!r.splits) {
        return;
    }
    void* mem = AllocGPU(static_cast<u32>(out.size()), GX2_SHADER_PROGRAM_ALIGNMENT);
    std::memcpy(mem, out.data(), out.size());
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, mem, static_cast<u32>(out.size()));
    {
        std::scoped_lock lock{cf_split_mutex};
        cf_split_originals[vertex] = {vertex->program, vertex->size,
                                      vertex->regs.sq_pgm_resources_vs};
    }
    LOG_INFO(Render, "CFSPLIT vs program {} -> {} bytes, {} clause(s) split, gprs {} -> {}",
             vertex->size, out.size(), r.splits, old_gprs, gprs);
    vertex->program = mem;
    vertex->size = static_cast<u32>(out.size());
    vertex->regs.sq_pgm_resources_vs = (vertex->regs.sq_pgm_resources_vs & ~0xFFu) | gprs;
}

void UndoCfSplit(GX2VertexShader* vertex) {
    if (!vertex) {
        return;
    }
    std::scoped_lock lock{cf_split_mutex};
    const auto it = cf_split_originals.find(vertex);
    if (it == cf_split_originals.end()) {
        return;
    }
    FreeGPU(vertex->program);
    vertex->program = it->second.program;
    vertex->size = it->second.size;
    vertex->regs.sq_pgm_resources_vs = it->second.sq_pgm_resources_vs;
    cf_split_originals.erase(it);
}

bool GetCfSplitOriginal(const GX2VertexShader* vertex, CfSplitOriginal& original) {
    std::scoped_lock lock{cf_split_mutex};
    const auto it = cf_split_originals.find(vertex);
    if (it == cf_split_originals.end()) {
        return false;
    }
    original = it->second;
    return true;
}

namespace {
// One compiling thread at a time (emulation thread, or the async compile thread), and no
// thread_local in RPX builds (TLS relocations)
std::mutex compile_mutex;

std::vector<char>& CompileLog() {
    static std::vector<char> buffer(16384);
    return buffer;
}

u64 ElapsedUs(u64 start) {
    // (Cemu: the time base sometimes steps back a few ticks)
    const u64 now = WiiUPerf::Now();
    return now > start ? OSTicksToMicroseconds(now - start) : 0;
}

// diag (gx2_slow_vs / gx2_slow_ps): a compile lasts n times as long, for console-like waits in Cemu
void SlowDown(u32 n, u64 start) {
    if (n > 1) [[unlikely]]
        OSSleepTicks(OSMicrosecondsToTicks(ElapsedUs(start) * (n - 1)));
}

// Under compile_mutex: one stage, flushed for the GPU and counted; nullptr: the log says why
GX2VertexShader* VertexStage(const std::string& source) {
    auto& buffer = CompileLog();
    const u64 start = WiiUPerf::Now();
    GX2VertexShader* vertex = nullptr;
    const bool ok = CompileVertexShader(source.c_str(), GLSL_COMPILE_BLOCK, &vertex, buffer.data(),
                                        static_cast<int>(buffer.size()),
                                        GLSL_COMPILER_FLAG_NONE) != GLSL_SHADER_MODE_ERROR;
    SlowDown(SharedShaders::g_slow_vs, start);
    SharedShaders::CountCompile(true, ElapsedUs(start));
    if (!ok)
        return nullptr;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, vertex->program, vertex->size);
    return vertex;
}

GX2PixelShader* PixelStage(const std::string& source) {
    auto& buffer = CompileLog();
    const u64 start = WiiUPerf::Now();
    GX2PixelShader* pixel = nullptr;
    const bool ok = CompilePixelShader(source.c_str(), GLSL_COMPILE_BLOCK, &pixel, buffer.data(),
                                       static_cast<int>(buffer.size()),
                                       GLSL_COMPILER_FLAG_NONE) != GLSL_SHADER_MODE_ERROR;
    SlowDown(SharedShaders::g_slow_ps, start);
    SharedShaders::CountCompile(false, ElapsedUs(start));
    if (!ok)
        return nullptr;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, pixel->program, pixel->size);
    return pixel;
}

template <typename Stage>
auto CompileStage(const char* name, const std::string& source, std::string& log, Stage&& stage) {
    InitCompiler();
    std::scoped_lock lock{compile_mutex};
    CompileLog()[0] = '\0';
    const u64 start = WiiUPerf::Now();
    auto* const shader = stage(source);
    log = CompileLog().data();
    LOG_INFO(Render, "GX2 {} stage {:016x} ({} chars): {:.1f} ms on the {} thread{}", name,
             SharedShaders::Key(source), source.size(),
             ElapsedUs(start) / 1000.0, AsyncCompile::OnThread() ? "compile" : "calling",
             shader ? "" : " FAILED");
    return shader;
}
} // namespace

GX2VertexShader* SharedShaders::CompileVertex(const std::string& source, std::string& log) {
    return CompileStage("vertex", source, log, VertexStage);
}

GX2PixelShader* SharedShaders::CompilePixel(const std::string& source, std::string& log) {
    return CompileStage("pixel", source, log, PixelStage);
}

bool CompileShaders(const std::string& vertex_source, const std::string& pixel_source,
                    Program& program, std::string& log) {
    InitCompiler();
    std::scoped_lock lock{compile_mutex};
    auto& buffer = CompileLog();
    buffer[0] = '\0';
    if (DebugMask() & 0x100000) { // A/B: the old pair compile
        if (CompileShaderPair(vertex_source.c_str(), pixel_source.c_str(), GLSL_COMPILE_BLOCK,
                              &program.vertex, &program.pixel, buffer.data(),
                              static_cast<int>(buffer.size()),
                              GLSL_COMPILER_FLAG_NONE) == GLSL_SHADER_MODE_ERROR) {
            log = buffer.data();
            program = {};
            return false;
        }
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, program.vertex->program, program.vertex->size);
        ApplyCfSplit(program.vertex);
    } else {
        // Each stage on its own: a hardware vertex shader (thousands of lines of GLSL, seconds of
        // CafeGLSL on the console) compiles once and is shared by every pipeline using it. In
        // block mode the result is byte-identical to a pair compile.
        static std::unordered_map<u64, GX2VertexShader*> vertex_shaders;
        const u64 vs_hash = Common::ComputeHash64(vertex_source.data(), vertex_source.size());
        auto it = vertex_shaders.find(vs_hash);
        if (it == vertex_shaders.end()) {
            const u64 start = WiiUPerf::Now();
            GX2VertexShader* vertex = ShaderCache::LoadVertex(vertex_source);
            const bool from_cache = vertex != nullptr;
            if (!vertex) {
                vertex = VertexStage(vertex_source);
                if (!vertex) {
                    log = buffer.data();
                    program = {};
                    return false;
                }
                ShaderCache::StoreVertex(vertex_source, vertex);
            }
            ApplyCfSplit(vertex); // before anyone draws with it (the cache keeps the original)
            it = vertex_shaders.emplace(vs_hash, vertex).first;
            if (vertex_source.size() > 4096)
                LOG_INFO(Render, "GX2 vertex shader {:016x} ({} chars) {} in {:.1f} ms ({} shared)",
                         vs_hash, vertex_source.size(), from_cache ? "loaded" : "compiled",
                         OSTicksToMicroseconds(WiiUPerf::Now() - start) / 1000.0,
                         vertex_shaders.size());
        }
        program.vertex = it->second;
        program.shared_vertex = true;
        program.pixel = PixelStage(pixel_source);
        if (!program.pixel) {
            log = buffer.data();
            program = {};
            return false;
        }
    }
    log = buffer.data();
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, program.pixel->program, program.pixel->size);
    ShaderCache::Store(vertex_source, pixel_source, program.vertex, program.pixel);
    return true;
}

bool LoadCachedShaders(const std::string& vertex_source, const std::string& pixel_source,
                       Program& program) {
    if (!ShaderCache::Load(vertex_source, pixel_source, &program.vertex, &program.pixel))
        return false;
    SharedShaders::g_stats.cache_hits++;
    program.cached = true;
    ApplyCfSplit(program.vertex); // this pipeline's own copy
    return true;
}

Program CompileProgram(const std::string& vertex_source, const std::string& pixel_source,
                       std::span<const VertexAttrib> attribs, std::string& log) {
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Gx2Compile);
    Program program;
    const u64 compile_start = WiiUPerf::Now();
    struct CompileTimer { // one line per compile: the console's CafeGLSL cost (G1)
        u64 start; std::size_t vs, ps; Program* p;
        ~CompileTimer() {
            static u32 count = 0;
            LOG_INFO(Render, "GX2 compile #{}: {:.1f} ms (vs {} chars, ps {} chars){}", ++count,
                     OSTicksToMicroseconds(WiiUPerf::Now() - start) / 1000.0, vs, ps,
                     !p->vertex ? " FAILED" : p->cached ? " (cache)" : "");
        }
    } compile_timer{compile_start, vertex_source.size(), pixel_source.size(), &program};
    if (!LoadCachedShaders(vertex_source, pixel_source, program) &&
        !CompileShaders(vertex_source, pixel_source, program, log)) {
        return {};
    }
    FinishProgram(program, attribs);
    return program;
}

void FinishProgram(Program& program, std::span<const VertexAttrib> attribs) {
    // Destination selects: unused components read as 0, w as 1
    static constexpr u32 masks[] = {0, 0x00040405, 0x00010405, 0x00010205, 0x00010203};
    static constexpr GX2AttribFormat formats[] = {
        GX2_ATTRIB_FORMAT_FLOAT_32, GX2_ATTRIB_FORMAT_FLOAT_32, GX2_ATTRIB_FORMAT_FLOAT_32_32,
        GX2_ATTRIB_FORMAT_FLOAT_32_32_32, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32};

    std::vector<GX2AttribStream> streams;
    for (const auto& attrib : attribs) {
        const s32 location = AttribLocation(program.vertex, attrib.name);
        if (location < 0) {
            continue; // optimized out of the shader
        }
        GX2AttribStream stream{};
        stream.location = static_cast<u32>(location);
        stream.buffer = 0;
        stream.offset = attrib.offset;
        stream.format = formats[attrib.components];
        stream.type = GX2_ATTRIB_INDEX_PER_VERTEX;
        stream.aluDivisor = 0;
        stream.mask = masks[attrib.components];
        stream.endianSwap = GX2_ENDIAN_SWAP_DEFAULT;
        streams.push_back(stream);
    }

    const u32 count = static_cast<u32>(streams.size());
    const u32 size = GX2CalcFetchShaderSizeEx(count, GX2_FETCH_SHADER_TESSELLATION_NONE,
                                              GX2_TESSELLATION_MODE_DISCRETE);
    program.fetch_program = AllocGPU(size, GX2_SHADER_PROGRAM_ALIGNMENT);
    GX2InitFetchShaderEx(&program.fetch, static_cast<u8*>(program.fetch_program), count,
                         streams.data(), GX2_FETCH_SHADER_TESSELLATION_NONE,
                         GX2_TESSELLATION_MODE_DISCRETE);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, program.fetch_program, size);
}

namespace {
// What was bound last (emulation thread only). Our context state keeps these across SDL's draws,
// but ContextLost() resets them anyway.
bool shader_mode_set = false;
const GX2FetchShader* last_fetch = nullptr;
const GX2VertexShader* last_vertex = nullptr;
const GX2PixelShader* last_pixel = nullptr;
} // namespace

bool BindCacheOn() {
    static const bool on = !(DebugMask() & 0x2000000);
    return on;
}

void ResetShaderBinds() {
    g_state_epoch++;
    shader_mode_set = false;
    last_fetch = nullptr;
    last_vertex = nullptr;
    last_pixel = nullptr;
}

void SetFetchShaderCached(const GX2FetchShader* fetch) {
    if (BindCacheOn() && !(DebugMask() & 0x10000000) && fetch == last_fetch)
        return;
    GX2SetFetchShader(const_cast<GX2FetchShader*>(fetch));
    last_fetch = fetch;
}

void Program::Bind() const {
    if (!BindCacheOn() || !shader_mode_set) {
        GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
        shader_mode_set = true;
    }
    SetFetchShaderCached(&fetch);
    if (!BindCacheOn() || (DebugMask() & 0x10000000) || vertex != last_vertex) {
        GX2SetVertexShader(vertex);
        last_vertex = vertex;
    }
    if (!BindCacheOn() || (DebugMask() & 0x10000000) || pixel != last_pixel) {
        GX2SetPixelShader(pixel);
        last_pixel = pixel;
    }
}

void Program::Release() {
    if (!shared_vertex)
        UndoCfSplit(vertex); // its own program memory back before the free
    if (cached)
        ShaderCache::Free(vertex, pixel);
    else if (shared_vertex && shared_pixel)
        ; // both stay for the other pipelines
    else if (shared_vertex)
        FreePixelShader(pixel); // the vertex shader stays for the other pipelines
    else
        FreeShaders(vertex, pixel);
    FreeGPU(fetch_program);
    *this = {};
    ResetShaderBinds(); // the memory may come back as another shader
}

static int debug_mask_override = -1;
static int debug_mask = -1; // resolved on first use

// May come after the first DebugMask() (the SDL-free frontend sets GX2 up before the battery
// settings; p17 ran with mask 0): the override replaces what was resolved
void SetDebugMask(int mask) {
    debug_mask_override = mask;
    debug_mask = mask;
    LOG_INFO(Render, "GX2DBG mask {} (battery)", mask);
}

int DebugMask() {
    if (debug_mask >= 0)
        return debug_mask;
    debug_mask = [] {
        if (debug_mask_override >= 0) {
            return debug_mask_override;
        }
        int value = 0;
        if (FILE* file = std::fopen("fs:/vol/content/gx2dbg", "r")) {
            std::fscanf(file, "%d", &value);
            std::fclose(file);
        }
        LOG_INFO(Render, "GX2DBG mask {}", value);
        return value;
    }();
    return debug_mask;
}

const Pica::Shader::Profile& ShaderProfile() {
    static const Pica::Shader::Profile profile{
        .has_separable_shaders = false,
        .has_clip_planes = false,
        .has_geometry_shader = false,
        .has_custom_border_color = false,
        .has_fragment_shader_interlock = false,
        .has_fragment_shader_barycentric = false,
        .has_blend_minmax_factor = false,
        .has_minus_one_to_one_range = (DebugMask() & 8) == 0,
        .has_logic_op = true,
        .has_gl_ext_framebuffer_fetch = false,
        .has_gl_arm_framebuffer_fetch = false,
        .has_gl_nv_fragment_shader_interlock = false,
        .has_gl_intel_fragment_shader_ordering = false,
        .has_gl_nv_fragment_shader_barycentric = false,
        .has_lut_textures_2d = true,
        .use_hardware_texture_lod = true,
        .is_vulkan = false,
    };
    return profile;
}

} // namespace GX2
