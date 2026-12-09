// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <span>

#include <array>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>
#include "video_core/rasterizer_accelerated.h"
#include "video_core/shader/generator/shader_uniforms.h"
#include "video_core/renderer_gx2/gx2_texture_runtime.h"
#include "video_core/renderer_gx2/gx2_util.h"

namespace VideoCore {
class CustomTexManager;
class RendererBase;
} // namespace VideoCore

namespace GX2 {

/// Per-frame stream buffer for vertices and uniform blocks
constexpr u32 STREAM_BUFFER_SIZE = 8 * 1024 * 1024;

/// Rasterizes on the Wii U GPU. Vertices are shaded on the CPU (PicaCore runs the PICA vertex
/// shader and hands us triangles), fragments run Citra's generated GLSL compiled by CafeGLSL.
/// texmemo (battery key): SyncTextureUnits keeps the last result when the texture-unit registers
/// and VideoCore::g_cache_gen are unchanged (exact: the lookups are functions of those)
extern bool g_tex_memo;
/// proj2d (default off, A/B): Projection2D textures on unit 0 bind as 2D textures (off: null texture)
extern bool g_proj2d;
/// drawlog=<first vblank>,<last vblank>: one DRAWLOG line per draw
inline u32 g_drawlog_first = 0, g_drawlog_last = 0;
/// skippipe=<hex>,<hex>: pipelines whose draws are dropped (debug)
inline std::vector<u64> g_skip_pipes;
inline std::vector<u64> g_skip_tex; // skiptex=<hex address>,...: draws sampling these textures are dropped (debug)
inline std::vector<u64> g_red_pipes; // redpipe=<hex>,...: these pipelines draw solid red (debug)
inline u32 g_pipe_out = 0; // pipeout=<n>: what redpipe pipelines show (0 red, 1 tex0, 2 vertex colour, 3 light, 4 alpha, 5 tex0 alpha)
/// vsmemo (battery key): the hardware vertex shader's key hash is reused when its config and
/// extra state are byte-equal to the previous draw's (the hash is a function of those bytes)
extern bool g_vs_memo;
/// fetchmemo (battery key, C1): the fetch shader of the previous draw when the attribute stream
/// layout bytes are the same (skips the layout hash and map lookup)
extern bool g_fetch_memo;

class RasterizerGX2 : public VideoCore::RasterizerAccelerated {
public:
    explicit RasterizerGX2(Memory::MemorySystem& memory, Pica::PicaCore& pica,
                           VideoCore::CustomTexManager& custom_tex_manager,
                           VideoCore::RendererBase& renderer);
    ~RasterizerGX2() override;

    void TickFrame();
    void AddTriangle(const Pica::OutputVertex& v0, const Pica::OutputVertex& v1,
                     const Pica::OutputVertex& v2) override;
    void DrawTriangles() override;
    static void SetDirectVertices(bool on);
    bool AccelerateDrawBatch(bool is_indexed) override;
    /// Hardware vertex shaders on GX2 (P2); off = every vertex is shaded on the CPU
    static void SetHardwareShaders(bool on);
    void FlushAll() override;
    void FlushRegion(PAddr addr, u32 size) override;
    void InvalidateRegion(PAddr addr, u32 size) override;
    void FlushAndInvalidateRegion(PAddr addr, u32 size) override;
    void ClearAll(bool flush) override;
    bool AccelerateDisplayTransfer(const Pica::DisplayTransferConfig& config) override;
    bool AccelerateTextureCopy(const Pica::DisplayTransferConfig& config) override;
    bool AccelerateFill(const Pica::MemoryFillConfig& config) override;

    /// GPU present: the display framebuffer at `addr` as a cached GX2 surface (created and
    /// uploaded from emulated memory if the CPU drew it), plus the screen's sub-rectangle in
    /// surface texels. The surface's colour writes are flushed for texture reads.
    bool AccelerateDisplay(const Pica::FramebufferConfig& config, PAddr addr, u32 pixel_stride,
                           const GX2Texture** texture, Common::Rectangle<u32>* rect);

private:
    struct Pipeline {
        Program program;
        u64 hash = 0; // fragment (+ vertex) shader hash, as in the shaderdump file names
        s32 vs_block = -1;
        s32 fs_block = -1;
        s32 vs_pica_block = -1; // hardware vertex shaders: the PICA uniforms
        std::array<s32, 3> textures{-1, -1, -1};
        std::array<s32, 3> luts{-1, -1, -1};
        // Hardware vertex shaders: attribute location of vs_in_typed_reg<N>, looked up once
        // (-2: not yet; a name lookup per attribute per draw was about 2% of MK7's samples)
        mutable std::array<s8, 16> reg_locations{-2, -2, -2, -2, -2, -2, -2, -2,
                                                 -2, -2, -2, -2, -2, -2, -2, -2};
        s32 RegLocation(u32 reg) const;
    };

    /// A 1024-wide float texture standing in for one of the generator's texture buffers.
    struct LutTexture {
        GX2Texture texture{};

        void Create(u32 texels, GX2SurfaceFormat format, u32 texel_size);
        void Release();
        u8* Texel(u32 index, u32 texel_size);
        void Commit();
    };

    /// A PICA vertex shader run by GX2 (P2): its config hash and a GLSL generator, called only
    /// when the pipeline isn't cached yet
    struct HwVertexShader {
        u64 hash;
        // GLSL generator, called synchronously by GetPipeline for a new pipeline (a function
        // reference: no allocation per draw)
        const void* gen_ctx;
        std::string (*gen_fn)(const void*);
        std::string generate() const {
            return gen_fn(gen_ctx);
        }
    };

    const Pipeline* GetPipeline(const HwVertexShader* hw = nullptr);
    const Pipeline* BeginDraw(const HwVertexShader* hw);
    bool DrawHardwareVertices(bool is_indexed);
    static void FindPipelineLocations(Pipeline& pipeline);
    static std::span<const VertexAttrib> PipelineAttribs();
    void ApplyDrawState(const Framebuffer& framebuffer);
    void SyncTextureUnits();
    void SyncAndUploadLUTs();
    void UploadUniforms(const Pipeline& pipeline);
    /// Ends the open stream chunk of CPU-shaded vertices (flushed for the GPU)
    void CloseVertexChunk();

    // Direct vertices: CPU-shaded triangles go straight into stream chunks (no vertex_batch copy)
    struct VertexChunk {
        u8* data;
        u32 count;
    };
    std::vector<VertexChunk> vertex_chunks;
    u8* open_chunk = nullptr;
    u32 open_count = 0, open_capacity = 0;
    u32 chunk_vertices = 0;

    Context context;
    StreamBuffer stream;
    // gx2dbg bits turning reuse off per block: 0x8000 vs, 0x400 fs, 0x40000000 PICA uniforms
    CachedBlock vs_block_cache{0x8000}, fs_block_cache{0x400}, pica_block_cache{0x40000000};
    /// hwutex: the PICA uniform block (VSPicaUniformData, 101 float4s) seen as a 1-row float
    /// texture; its image is pointed at each draw's block
    TextureRuntime runtime;
    RasterizerCache res_cache;

    std::string vertex_source;
    std::unordered_map<std::size_t, Pipeline> pipelines;
    // pipememo=1 (W9): the last lookup's fragment registers (0x40-0x1FF), vertex shader and result
    std::array<u32, 0x1C0> memo_regs{};
    u64 memo_hw = 0;
    bool memo_has_hw = false;
    const Pipeline* memo_pipeline = nullptr;

    std::array<GX2Texture, 3> bound_textures{};
    std::array<GX2Sampler, 3> bound_samplers{};
    // texmemo: texture-unit registers 0x80-0xAF and the cache generation of the last
    // SyncTextureUnits (bound_* still hold its results)
    std::array<u32, 0x30> tex_memo_regs{};
    u64 tex_memo_gen = ~0ULL;
    GX2Sampler lut_sampler{};
    LutTexture lut_lf;
    LutTexture lut_rg;
    LutTexture lut_rgba;
    // Raw PICA entries last written per table (0-23 lighting, 24 fog, 25-29 proctex noise, colour
    // map, alpha map, colour, difference) and which are valid: unchanged re-sends skip the wait
    std::array<std::array<u32, 256>, 30> lut_shadow{};
    u64 lut_shadow_valid = 0;

public:
    /// statecache: per-draw GX2 state calls skipped when their arguments are the ones last sent
    /// since anything else set GX2 state (g_state_epoch). Slots: see StateSlot in the .cpp.
    struct ArgCache {
        static constexpr u32 Slots = 48;
        u32 epoch = ~0u;
        std::array<u32, Slots> size{};
        std::array<std::array<u8, 256>, Slots> data{};
        bool Same(u32 slot, const void* args, u32 n);
    };

private:
    ArgCache arg_cache;
    /// unidelta: the converted PICA uniforms of the last block, and whose they are
    Pica::Shader::Generator::VSPicaUniformData pica_shadow{};
    const void* pica_shadow_owner = nullptr;
    // lutcache=1 (W6b): one light+fog LUT texture per distinct contents (MK7 cycles through ~10),
    // so an update that returns to known contents only rebinds: no GPU wait, no write
    struct LfCacheEntry {
        u64 key;
        LutTexture tex;
        u64 last_use;
    };
    std::vector<LfCacheEntry> lf_cache;
    LutTexture* lf_current = nullptr; // null: lut_lf
    std::array<u64, 25> lf_table_hash{};
    u64 lf_clock = 0;
    void WriteAllLightFog(LutTexture& tex);
    u64 debug_draws{};
    struct FetchShader {
        GX2FetchShader shader{};
        void* program{};
    };
    std::unordered_map<u64, FetchShader> fetch_shaders; // by vertex layout
};

} // namespace GX2
