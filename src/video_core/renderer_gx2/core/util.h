// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <span>
#include <string>
#include <vector>
#include <gx2/enum.h>
#include <gx2/shaders.h>
#include "common/common_types.h"
#include "video_core/shader/generator/profile.h"

namespace GX2 {


/// GPU-visible memory from the default (MEM2) heap.
void* AllocGPU(u32 size, u32 alignment);
void FreeGPU(void* ptr);

/**
 * Ring of GPU-visible memory for per-draw data (vertices, uniform blocks, blit quads).
 * Data must stay untouched until the GPU has consumed it, so wrapping around waits for the GPU.
 */
class StreamBuffer {
public:
    explicit StreamBuffer(u32 size);
    ~StreamBuffer();

    StreamBuffer(const StreamBuffer&) = delete;
    StreamBuffer& operator=(const StreamBuffer&) = delete;

    u8* Allocate(u32 size, u32 alignment);

    /// Open-ended allocation for data written in place: at least min_size bytes (wrapping if
    /// needed); *available = the bytes up to the end of the ring. Finish(ptr, used) keeps only
    /// the first `used` bytes. Nothing else may be allocated in between.
    u8* Reserve(u32 min_size, u32 alignment, u32* available);
    void Finish(u8* ptr, u32 used);

    /// Flushes the CPU cache for the range and invalidates the matching GPU cache.
    static void Commit(void* ptr, u32 size, GX2InvalidateMode mode);

    /// Flushes the CPU cache for the whole ring (debug A/B).
    void FlushAll();
    /// Flushes the CPU cache and invalidates every GPU read cache for the whole ring (debug A/B).
    void InvalidateAll();

    /// Counts wrap-arounds: memory allocated before a wrap may be reused after it.
    u32 Generation() const {
        return generation;
    }

private:
    u8* base{};
    u32 capacity{};
    u32 offset{};
    u32 generation{};
};

/**
 * A uniform block uploaded through the stream buffer, kept while its data stays the same: a draw
 * with unchanged data binds the previous copy (no byte swap, no cache flush). gx2dbg 0x2000000
 * (bind cache off) uploads every time.
 */
class CachedBlock {
public:
    /// off_bit: a gx2dbg bit that turns reuse off for this block only (A/B)
    explicit CachedBlock(int off_bit_ = 0) : off_bit{off_bit_} {}

    /// The GPU copy of data (size bytes, a multiple of 4), uploaded only when it changed.
    u8* Get(StreamBuffer& stream, const void* data, u32 size, GX2InvalidateMode mode);
    /// The last block while it is still in the stream (nullptr: build it again with Get)
    u8* Reuse(const StreamBuffer& stream) const;

private:
    int off_bit{};
    std::vector<u8> last;
    u8* block{};
    u32 generation{};
};

/// Sets the write mask of render target 0 and masks off the others.
void SetChannelMask(GX2ChannelMask mask);

/// Copies 32-bit words, byte-swapping each one. GX2 reads uniform blocks as little-endian words.
void CopySwapped32(void* dest, const void* source, std::size_t size);

/// Shader interface lookups by GLSL name; return -1 when the shader does not use the name.
s32 UniformBlockLocation(const GX2VertexShader* shader, const char* name);
s32 UniformBlockLocation(const GX2PixelShader* shader, const char* name);
s32 SamplerLocation(const GX2PixelShader* shader, const char* name);
s32 SamplerLocation(const GX2VertexShader* shader, const char* name);
s32 AttribLocation(const GX2VertexShader* shader, const char* name);

struct VertexAttrib {
    const char* name;
    u32 offset;
    u32 components;
};

/// A vertex/pixel shader pair compiled together (so their varyings line up) plus its fetch shader.
struct Program {
    GX2VertexShader* vertex{};
    GX2PixelShader* pixel{};
    GX2FetchShader fetch{};
    void* fetch_program{};
    bool cached{}; // shaders from the SD shader cache (freed by ShaderCache::Free)
    bool shared_vertex{}; // the vertex shader is shared with other programs (not freed)
    bool shared_pixel{};  // the pixel shader too (gx2_psshare, gx2_standin)

    explicit operator bool() const {
        return pixel != nullptr;
    }

    void Bind() const;
    void Release();
};

/// Compiles a GLSL pair with CafeGLSL in uniform block mode and builds a fetch shader reading
/// float attributes from buffer 0. On failure the program is empty and log holds the error.
Program CompileProgram(const std::string& vertex_source, const std::string& pixel_source,
                       std::span<const VertexAttrib> attribs, std::string& log);

/// The parts of CompileProgram, for the async compiler: the CafeGLSL compile (any thread; stores
/// to the SD shader cache), the cache lookup, and the fetch shader (emulation thread).
bool CompileShaders(const std::string& vertex_source, const std::string& pixel_source,
                    Program& program, std::string& log);
bool LoadCachedShaders(const std::string& vertex_source, const std::string& pixel_source,
                       Program& program);
void FinishProgram(Program& program, std::span<const VertexAttrib> attribs);

/// What GX2 + CafeGLSL offer the GLSL generator: no texture buffers (LUTs live in 2D textures),
/// no geometry shaders, framebuffer fetch or variable border colours; logic ops are fixed-function.
const Pica::Shader::Profile& ShaderProfile();

/// TEMP debug switches from fs:/vol/content/gx2dbg: 1 = no culling, 2 = no depth/stencil,
/// 4 = half-z clip space, 8 = generator assumes [0, 1] depth range
int DebugMask();
/// Battery runs set the mask (key gx2dbg) before the renderer starts
void SetDebugMask(int mask);

/// Bind cache: GX2 state the backend set last, so per-draw binds skip repeats (gx2dbg 0x2000000
/// turns it off). ContextLost() after anyone else (SDL) has used GX2: the next MakeCurrent and
/// shader binds are issued again.
void ContextLost();
/// Bumped whenever GX2 state is set outside the rasterizer's draws (W8 state cache)
inline u32 g_state_epoch = 0;
/// statecache=1 (A/B): per-draw GX2 state calls skipped when unchanged
void SetStateCache(bool on);
/// pipememo=1 (A/B): pipeline lookups skipped when the fragment registers did not change
void SetPipelineMemo(bool on);
/// pipedirty=1 (A/B): the memo trusts PicaCore::fs_memo_dirty instead of comparing 0x1C0 registers
void SetPipelineDirty(bool on);
/// lutcache=1 (A/B): one light+fog LUT texture per distinct contents (updates rebind, no wait)
void SetLutCache(bool on);
void LutRingLog(); // I5: LUTRING line (texture/lut.cpp)
bool BindCacheOn();
void SetFetchShaderCached(const GX2FetchShader* fetch);
void ResetShaderBinds();
/// gx2_vs_cfsplit (I1b): compiled vertex shaders get their predicate-then-ALU sites split into a
/// clause of their own at load (vertex/glsl/cf_split.h), so they draw on the GPU without the guard
void SetCfSplit(bool on);
/// Applies gx2_vs_cfsplit to a vertex shader nobody uses yet (compile / cache load); idempotent
void ApplyCfSplit(GX2VertexShader* vertex);
/// Before a vertex shader is freed: back to its own program memory (the rewrite's is freed)
void UndoCfSplit(GX2VertexShader* vertex);
/// The program as compiled, for the SD shader cache (false if not rewritten)
struct CfSplitOriginal {
    void* program;
    u32 size;
    u32 sq_pgm_resources_vs;
};
bool GetCfSplitOriginal(const GX2VertexShader* vertex, CfSplitOriginal& original);
/// dcbz the stream lines about to be fully written (battery key vtxzero, default on): a store to
/// a line not in the cache first reads it from memory; dcbz claims it without the read
void SetZeroLines(bool on);
extern bool zero_lines;
/// Console A/B for GPU-vertex draws (battery keys hwsync, hwinval, zclip=0): wait for the GPU after
/// each draw; invalidate every GPU cache over the whole stream ring before each draw; no z clipping
void SetHwDebug(bool sync, bool invalidate, bool zclip);
extern bool hw_debug_sync;
extern bool hw_debug_invalidate;
extern bool z_clip;
/// strzero=1 (A/B): dcbz the uniform-block and index stream allocations before writing them too
void SetStreamZero(bool on);
extern bool stream_zero;
/// Zeroes (dcbz) the 32-byte cache lines that lie wholly inside [ptr, ptr + size)
inline void ZeroLines(void* ptr, u32 size) {
#ifdef __WIIU__
    if (!zero_lines)
        return;
    const uintptr_t begin = (reinterpret_cast<uintptr_t>(ptr) + 31) & ~uintptr_t{31};
    const uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + size) & ~uintptr_t{31};
    for (uintptr_t line = begin; line < end; line += 32)
        asm volatile("dcbz 0,%0" : : "r"(line) : "memory");
#endif
}
/// ZeroLines for the uniform and index streams (strzero)
inline void ZeroStreamLines(void* ptr, u32 size) {
#ifdef __WIIU__
    if (!stream_zero)
        return;
    const uintptr_t begin = (reinterpret_cast<uintptr_t>(ptr) + 31) & ~uintptr_t{31};
    const uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + size) & ~uintptr_t{31};
    for (uintptr_t line = begin; line < end; line += 32)
        asm volatile("dcbz 0,%0" : : "r"(line) : "memory");
#endif
}
/// CPU-shaded triangles written straight into the stream buffer (battery key vtxdirect, default
/// on); off = the old vector + memcpy (A/B)
void SetDirectVertices(bool on);
/// DRAWS line: CPU-path draws by kind since the last one (vertex/cpu/draw.cpp)
void LogCpuDraws();
/// gpuscissor=1 (measurement): every PICA draw scissored to one pixel, to see what the Wii U
/// GPU's pixel work costs (pictures wrong)
void SetTinyScissor(bool on);
/// scissorlog=1: SCISSOR lines (PICA scissor mode/box, draw rect, viewport) on change
void SetScissorLog(bool on);
extern bool g_rt_flush; // rtflush: see NoteRendered (texture/texture_runtime.h)
// Bet 3 ceiling experiments (pa10; wrong output, timing only): uniskip = the PICA uniform block of
// the previous draw is reused (no conversion / copy); funiskip = the same for the vertex/pixel data
// blocks; lutskip = LUTs uploaded once; cpuvsskip = draws that would fall back to the CPU are dropped
extern bool g_exp_uniskip, g_exp_funiskip, g_exp_lutskip, g_exp_cpuvsskip;
// gx2pendskip (default 1): a draw whose hardware-VS pipeline is still compiling (gx2async) is skipped, not
// drawn on the CPU vertex path (which needs a second pipeline compiled for the same draw)
extern bool g_pend_skip;
extern bool g_etc_gpu;  // etcgpu: ETC1/ETC1A4 uploads decoded by a GX2 draw (TextureRuntime)
extern bool g_texdecode; // gx2_texdecode (I2): non-ETC texture uploads decoded by a GX2 draw
extern bool g_texdecode_linear_cpu; // gx2_texdec_linear: linear (untiled) surfaces decode on the CPU
extern bool g_lutring; // gx2_lutring (I5): LUT textures as fenced rings, no GPU-idle wait on a change
extern u32 g_texdecode_mask; // gx2_texdecode_mask (diag): formats (bit = PixelFormat) on the GPU route
extern int g_texdecode_log;  // gx2_texdecode_log (diag): TEXDEC lines to log
/// depthfill=<byte> (Pokemon probe): what unimplemented depth downloads write (default 0)
extern int g_depth_fill;
/// reinterp (default on): D24S8 depth buffers read as RGBA8 textures are converted on the GPU
extern bool g_reinterp;
extern bool g_reinterp_bytes; // reinterpbytes (default on): stencil byte read too
/// lutsame (default on): LUT re-sends identical to the last written contents skip the GPU wait
void SetLutSkipSame(bool on);

/// Prepended to generated GLSL, which leaves the version line to the backend.
constexpr const char* GLSL_PREAMBLE = "#version 430 core\n";

} // namespace GX2
