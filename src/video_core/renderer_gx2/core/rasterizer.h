// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <span>

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <coreinit/time.h>
#include "video_core/pica/regs_external.h"
#include "video_core/rasterizer_accelerated.h"
#include "video_core/shader/generator/pica_fs_config.h"
#include "video_core/shader/generator/shader_uniforms.h"
#include "video_core/renderer_gx2/vertex/inplace.h"
#include "video_core/renderer_gx2/texture/texture_runtime.h"
#include "video_core/renderer_gx2/core/util.h"
#include "video_core/renderer_gx2/vertex/vertex_path.h"

namespace Pica {
struct ShaderSetup;
}
namespace Pica::Shader::Generator {
struct PicaVSConfigState;
struct ExtraVSConfig;
} // namespace Pica::Shader::Generator

namespace VideoCore {
class CustomTexManager;
class RendererBase;
} // namespace VideoCore

namespace GX2::VsDirect {
struct GsShader;
}

namespace GX2 {

/// Per-frame stream buffer for vertices and uniform blocks
constexpr u32 STREAM_BUFFER_SIZE = 8 * 1024 * 1024;

/// Rasterizes on the Wii U GPU. Vertices are shaded on the CPU (PicaCore runs the PICA vertex
/// shader and hands us triangles), fragments run Citra's generated GLSL compiled by CafeGLSL.
/// texmemo (battery key): SyncTextureUnits keeps the last result when the texture-unit registers
/// and VideoCore::g_cache_gen are unchanged (exact: the lookups are functions of those)
extern bool g_tex_memo;
/// proj2d (default on): Projection2D textures on unit 0 bind as 2D textures (off: null texture)
extern bool g_proj2d;
extern bool g_cubemap;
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
    /// shadowskip: DrawTriangles' side effects for a dropped shadow-mode draw (vertex/cpu/draw.cpp)
    void DropShadowBatch(u32 vertices) override;
    static void SetDirectVertices(bool on);
    bool AccelerateDrawBatch(bool is_indexed) override;
    /// gsgpu: covered geometry-shader draws on the GPU (vertex/gs_draw.cpp)
    bool AccelerateGsDraw(bool is_indexed) override;
    /// Hardware vertex shaders on GX2 (P2); off = every vertex is shaded on the CPU
    static void SetHardwareShaders(bool on);
    static bool HardwareShaders();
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
        // gx2_vs_predcpu: the compiled VS has an exec-mask predicate with ALU groups after it in
        // its clause (draws nothing on the console): -1 not scanned yet, 0 no, 1 yes
        mutable s8 pred_after = -1;
        // gx2_psshare: the GLSL keys of its stages (0: the pipeline compiled its own pair)
        u64 vs_key = 0, ps_key = 0;
        GX2VertexShader* direct = nullptr; // gx2_vsdirect: its vertex shader (vs_key: its hash)
        s32 standin_block = -1; // gx2_standin: the configuration block of a general pixel shader
    };

    /// A 1024-wide float texture standing in for one of the generator's texture buffers.
    struct LutTexture {
        GX2Texture texture{};

        void Create(u32 texels, GX2SurfaceFormat format, u32 texel_size);
        void Release();
        u8* Texel(u32 index, u32 texel_size);
        void Commit();
    };

    const Pipeline* GetPipeline(const Vertex::GpuProgram* hw = nullptr);
    // GetPipeline's steps (core/pipeline.cpp; the pixel stage: pixel/pixel_shaders.h)
    void CollectAsyncPrograms();
    const Pipeline* MemoPipeline(const Vertex::GpuProgram* hw);
    const Pipeline* KnownPipeline(Pipeline& pipeline, const Pica::Shader::FSConfig& config,
                                  const Vertex::GpuProgram* hw);
    const Pipeline* NewSharedPipeline(std::size_t hash, const Vertex::GpuProgram* hw,
                                      const Vertex::Stage& vs_stage, const std::string& fragment_source,
                                      const Pica::Shader::FSConfig& config, OSTime start);
    const Pipeline* NewAsyncPipeline(std::size_t hash, const std::string& vs_source,
                                     const std::string& fragment_source);
    const Pipeline* NewCompiledPipeline(std::size_t hash, const std::string& vs_source,
                                        const std::string& fragment_source, OSTime start);
    const Pipeline* PendingPipeline(Pipeline& pipeline, const Pica::Shader::FSConfig& config);
    const Pipeline* BeginDraw(const Vertex::GpuProgram* hw);
    // BeginDraw's steps (core/rasterizer.cpp; the debug lines in diag/draw_log.cpp)
    using FbHelper = VideoCore::FramebufferHelper<Traits>;
    struct DrawTargets {
        bool color = false; // a colour target is set
        bool depth = false; // the depth target is set and depth or stencil is used
    };
    bool DropShadowDraw();
    void NoteDrawState(const Pipeline* pipeline, const void* color);
    void AfterBind(const Pipeline& pipeline, const Framebuffer& framebuffer, bool hw);
    DrawTargets UsedTargets() const;
    void NoteTargets(DrawTargets targets);
    bool DroppedByDebugKeys(const Pipeline& pipeline) const;
    void SyncLutsForDraw();
    void SetScissorUniforms(const FbHelper& fb_helper, bool hw);
    void BindTargets(const FbHelper& fb_helper, const Pipeline& pipeline);
    void BindPipelineTextures(const Pipeline& pipeline);
    void LogDrawLine(const Pipeline& pipeline, bool hw, bool using_depth_fb);
    void LogScissor(const FbHelper& fb_helper);
    void LogWipe(const FbHelper& fb_helper, bool hw);
    bool DrawHardwareVertices(bool is_indexed);
    // Hardware-vertex draws (vertex/draw.cpp, arrays.cpp, route.cpp; HwDraw, LoaderLayout:
    // vertex/hw_draw.h)
    struct HwDraw;
    struct LoaderLayout;
    enum class HwPrep { Draw, Nothing, TooLarge };
    bool HwProgramOnCpu(const Pipeline& compiled, Pica::ShaderSetup& setup, u64 vs_hash);
    HwPrep PrepareHwDraw(HwDraw& d);
    bool ReadDrawRange(HwDraw& d);
    HwPrep CheckCopySize(const HwDraw& d);
    void PlanCopies(HwDraw& d);
    void PlanGather(HwDraw& d);
    static const std::vector<u32>& GatherCompact();
    u8* ArraySource(const HwDraw& d, u32 data_offset, u32 stride, bool from_zero);
    bool GpuMayReadLate(PAddr addr, u32 size);
    bool BindVertexArrays(HwDraw& d, const Pipeline& pipeline);
    bool BindLoaderArrays(HwDraw& d, const Pipeline& pipeline, bool place);
    bool BindLoaderArray(HwDraw& d, const Pipeline& pipeline, u32 loader, bool place);
    void AddLoaderStreams(HwDraw& d, const Pipeline& pipeline, LoaderLayout& l);
    void PlanRepack(HwDraw& d, LoaderLayout& l, u32 byte_count);
    void PlanWordFetch(HwDraw& d, LoaderLayout& l, u32 byte_count);
    bool PlaceLoaderArray(HwDraw& d, const LoaderLayout& l);
    void BindArrayWhereItIs(HwDraw& d, const LoaderLayout& l, u8* in_place, u32 byte_count);
    void CopyArrayRepacked(HwDraw& d, const LoaderLayout& l, u32 data_offset, u32 byte_count);
    void CopyArray(HwDraw& d, const LoaderLayout& l, u32 data_offset, u32 byte_count);
    void BindDefaultAttributes(HwDraw& d, const Pipeline& pipeline, bool instanced = false);
    void BindFetchShader(const HwDraw& d);
    void UploadPicaUniforms(const Pipeline& pipeline);
    void ConvertPicaUniforms(const Pica::ShaderSetup& setup);
    void IssueHwDraw(HwDraw& d);
    void DrawIndexedInPlace(HwDraw& d, GX2PrimitiveMode mode);
    void DrawIndexedRebased(HwDraw& d, GX2PrimitiveMode mode);
    void LogProgramDraw(const HwDraw& d);
    // gsgpu (vertex/gs_draw.cpp, same translation unit as the hardware-vertex draw)
    bool DrawGsOnGpu(bool is_indexed);
    HwPrep PrepareGsDraw(HwDraw& d);
    void BindGsVertices(HwDraw& d, const Pipeline& pipeline);
    void UploadGsUniforms();
    void IssueGsDraw(const VsDirect::GsShader& pair, u32 instances);
    static void FindPipelineLocations(Pipeline& pipeline);
    static std::span<const VertexAttrib> PipelineAttribs();
    void ApplyDrawState(const Framebuffer& framebuffer);
    void SyncTextureUnits();
    void SyncAndUploadLUTs();
    // SyncAndUploadLUTs' steps (texture/lut.cpp)
    struct LutChanges {
        u32 light = 0; // lighting LUT bits
        bool fog = false, noise = false, color_map = false, alpha_map = false, color = false,
             diff = false;
    };
    LutChanges ChangedLuts();
    void LightFogCache(LutChanges& c);
    void WriteLutTextures(const LutChanges& c);
    void UploadUniforms(const Pipeline& pipeline);
    /// Ends the open stream chunk of CPU-shaded vertices (flushed for the GPU)
    void CloseVertexChunk();
    /// DrawTriangles, counting `dropped` more vertices (shadowskip: a draw not shaded)
    void DrawCpuTriangles(std::size_t dropped);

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

    std::unordered_map<std::size_t, Pipeline> pipelines;
    // pipememo=1 (W9): the last lookup's fragment registers (0x40-0x1FF), vertex shader and result
    std::array<u32, 0x1C0> memo_regs{};
    u64 memo_hw = 0;
    bool memo_has_hw = false;
    const Pipeline* memo_pipeline = nullptr;
    /// Why the last GetPipeline found nothing to draw with: a stage is compiling (gx2async)
    enum class Pending { None, Vertex, Pixel, NotCovered };
    Pending pending = Pending::None;
    static void CountSkipped(Pending why);
    // gx2_standin: general pixel shaders paired with each vertex shader, by its key and the variant;
    // the configuration of the draw being set up with one
    std::unordered_map<u64, Pipeline> standin_pipelines;
    std::optional<Pica::Shader::FSConfig> standin_config;
    // gx2_standin_rt: addresses sampled as textures so far (last one per unit to skip repeats);
    // gx2_standin_log: target address -> vblank of the last stand-in / skipped draw into it
    std::unordered_set<u32> sampled_addrs;
    std::array<u32, 3> last_sampled{};
    std::unordered_map<u32, u32> standin_written;
    u32 rt_waits = 0, standin_lines = 0;
    u32 draw_color = 0, draw_depth = 0; // the targets of the draw being set up (0: none)
    void NoteSampled();
    bool TargetSampled() const;
    void LogStandinDraw(const Pipeline* pipeline);
    CachedBlock standin_block_cache{0x400};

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

    /// Draws issued so far, GPU and CPU vertex paths (the frontend's loading screen waits for the first)
    [[nodiscard]] u64 DrawCount() const noexcept {
        return debug_draws;
    }

private:
    ArgCache arg_cache;
    /// unidelta: the converted PICA uniforms of the last block, and whose they are
    Pica::Shader::Generator::VSPicaUniformData pica_shadow{};
    const void* pica_shadow_owner = nullptr;
    // lutcache=1 (W6b): one light+fog LUT texture per distinct contents (MK7 cycles through ~10),
    // so an update that returns to known contents only rebinds: no GPU wait, no write
    // (InPlace::FencedLru: keys, LRU and gx2_lutring fences; textures created on first use)
    static constexpr u32 LfCacheSlots = 16;
    InPlace::FencedLru<LfCacheSlots> lf_lru;
    std::array<LutTexture, LfCacheSlots> lf_tex{};
    LutTexture* lf_current = nullptr; // null: lut_lf
    std::array<u64, 25> lf_table_hash{};
    void WriteAllLightFog(LutTexture& tex);
    // I5 gx2_lutring (gxlab klut "ring": versioned, no GPU-idle wait): each LUT texture is a ring
    // of slots; a changed table goes into the next slot (previous contents copied forward), which
    // is reused only once the GPU retired the work queued while it was bound (GX2 timestamps).
    // The light+fog cache (lutcache) evicts by the same fences. Off = one texture each + WaitIdle.
    struct LutRing {
        static constexpr u32 Slots = 4;
        std::array<LutTexture, Slots> slot{};
        InPlace::FenceRing<Slots> fences;
    };
    LutRing ring_lf, ring_rg, ring_rgba;
    /// Leaves the current slot (fenced), enters the next one (waits for its readers) with the
    /// current contents copied in; returns it
    LutTexture* LutRingAdvance(LutRing& ring);
    const GX2Texture* LutBound(u32 which) const;
    u64 debug_draws{};
    struct FetchShader {
        GX2FetchShader shader{};
        void* program{};
    };
    std::unordered_map<u64, FetchShader> fetch_shaders; // by vertex layout
};

} // namespace GX2
