// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include "common/feature_keys.h"
#include "common/logging/log.h"
#include "video_core/gpu.h"
#include "core/wiiu/pagemarks/write_map.h"
#include "video_core/rasterizer_cache/rasterizer_cache.h"
#include "video_core/renderer_gx2/pixel/shared_shaders.h"
#include "video_core/renderer_gx2/pixel/standin_ps.h"
#include "video_core/renderer_gx2/pixel/async_compile.h"
#include "video_core/renderer_gx2/keys.h"
#include "video_core/renderer_gx2/diag/displaylist_api.h"
#include "video_core/renderer_gx2/diag/census.h"
#include "video_core/wiiu/diag/reg_census.h"
#include "video_core/renderer_gx2/core/stream_size.h"
#include "video_core/renderer_gx2/vertex/vcache.h"
#include "common/wiiu_perf.h"
#include "video_core/pica/pica_core.h"
#include "video_core/pica/shadow_skip.h"
#include "video_core/renderer_gx2/core/rasterizer.h"
#include "video_core/renderer_gx2/core/util.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/vs_direct.h"
#include "video_core/renderer_gx2/vertex/hw_options.h"
#include "video_core/renderer_gx2/vertex/path_keys.h"
#include "video_core/renderer_gx2/core/renderer_gx2.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/renderer_gx2/vertex/glsl/cafe_forms.h"
#include "video_core/shader/shader_interpreter.h"
#include "video_core/wiiu_meas.h"

namespace GX2 {

extern bool g_texdecode_cemu; // texture/texture_runtime.cpp (diag, Cemu only)

namespace {

// Vertex shading: the path (vspath), its programs and the CafeGLSL forms
Vertex::PathChoice ApplyVertexKeys(const Common::FeatureKeys& k, bool gx2) {
    // gx2dbg=<mask> (battery): renderer debug switches, see GX2::DebugMask
    if (!k.Get("gx2dbg").empty())
        GX2::SetDebugMask(std::atoi(k.Get("gx2dbg").c_str()));
    // P2: PICA vertex shaders on GX2, lit draws too: the default since p17b (MK7 x2.6, the four
    // games like the CPU path); hwvs=0 / hwlit=0 turn them off
    // vspath=gx2|glsl|cpu (default gx2), or its aliases hwvs / gx2_vsdirect (vertex/path_keys.h)
    const Vertex::PathChoice vs_path = Vertex::ResolvePath(k, gx2, k.On("gx2_psshare", true));
    SetHardwareVertexShaders(vs_path.hardware);
    SetHardwareLit(k.On("hwlit", true));
    // gsgpu (B3, default 1 since the B4 console A/B gsab 12-22: MHST intro 19.3 -> 32.7 fps steady,
    // hashes equal): covered geometry-shader draws (point mode, straight-line GS) on the GPU,
    // VS + GS in one shader drawn instanced (vertex/gs_draw.cpp); 0 = all of them on the CPU as before
    Pica::g_gs_gpu = gx2 && k.On("gsgpu", true);
    g_gs_gpu_skip = Pica::g_gs_gpu && k.On("gsgpuskip", false); // test only: no GX2 draw call
    SetDirectVertices(k.On("vtxdirect", true));
    SetZeroLines(k.On("vtxzero", true));
    SetStreamZero(k.On("strzero", true));
    SetHwDebug(k.On("hwsync", false), k.On("hwinval", false), k.On("zclip", true));
    // p107-p109: deep-stack (address-register) programs render right on the console GPU with
    // flatjmp off, at the same speed (NSMB2 47.1, MK7 34.5 fps); flatjmp=1 miscompiled NSMB2's
    // skinned quaternion code (intro Koopalings missing)
    GX2::SetAddressProgramsOnGpu(k.On("hwaddr", true));
    // I1 gx2_vs_gsel (default on; 0 = the code before I1): no data-dependent branch around an ALU
    // op in the VS (gsel uniform reads, RCP/RSQ guards as selects), so nested-index programs draw
    // on the GPU (hwnest default off) and the VS sums are ordered (gx2_vs_nofma, default = gsel)
    const bool vs_gsel = k.On("gx2_vs_gsel", true);
    auto& forms = Vertex::Glsl::g_forms; // CafeGLSL forms of the GLSL VS (vertex/glsl/cafe_forms.h)
    forms.gather_select = vs_gsel;
    forms.no_fma = k.On("gx2_vs_nofma", vs_gsel);
    // gx2_vs_selmax=<n>: IFs over at most n ALU ops become selects (default 0 = none: Cemu lost NSMB2 particles
    // with 32; A/B)
    forms.select_limit = k.Num("gx2_vs_selmax", 0);
    // MH Stories: shaders with shadow textures did not compile (image units), their draws were dropped
    Pica::Shader::Generator::GLSL::g_shadow_lit = k.On("gx2_shadowlit", true);
    // shadowskip (Exp7; default on, shadowskip=0 turns it off): shadow-mode draws, which GX2 drops (DropShadowDraw),
    // dropped before the CPU shades their vertices (pica/shadow_skip.h); HWVS shadowskip line
    Pica::ShadowSkip::g_on = gx2 && k.On("shadowskip", true);
    // p79/p80: fixed the console missing glyphs under the branchy reads (gsel off)
    SetNestedIndexOnCpu(k.On("hwnest", !vs_gsel));
    // I1b gx2_vs_cfsplit (default = gsel): each compiled VS's predicate-then-ALU site is split at
    // load (the predicate in a clause of its own, vertex/glsl/cf_split.h; CFSPLIT lines), so the guard that
    // sends those programs to the CPU VS (gx2_vs_predcpu) defaults off with it
    const bool vs_cfsplit = k.On("gx2_vs_cfsplit", vs_gsel);
    SetCfSplit(vs_cfsplit);
    SetPredSiteCpu(k.On("gx2_vs_predcpu", vs_gsel && !vs_cfsplit)); // CPU VS for sites (HWPRED lines)
    SetDepthPair(k.On("depthpair", true)); // pokegfx: CPU/GPU depth mismatch between passes (Pokemon)
    forms.flat_jumps = k.On("flatjmp", false);
    SetAddressProgramsOnCpu(k.On("addrcpu", false));
    SetFetch8888(k.On("fetch8888", false));
    SetS16SwappedCopy(k.On("gx2_s16swap", false)); // Cemu only: OoT3D texture coordinates
    SetDebugProgram(std::strtoull(k.Get("vsdbg").c_str(), nullptr, 16), k.On("vsdbgb0", false)); // diag
    g_dbg_draw = k.Num("vsdbgdraw", 0); // diag: 1 index buffer, 2 chunks of 24 vertices, 3 GPU idle first
    SetCpuVertexShaders(k.Get("cpuvs"));
    // cpufix: PICA programs that draw wrong on the console GPU (not in Cemu) and are cheap on the
    // CPU path: 817a4cf3f5a9e9bb = Pokemon OR intro, the furry Pokemon at the pond (console pg4: a
    // white streak across the water on GX2; 2 draws, 26.1 -> 24.9 fps). cpufix=none: off
    SetCpuPrograms(k.Get("cpuprog") + "," + k.Get("cpufix", "none"));
    // vtxalign (default on, console pg5): Latte fetches 32-bit vertex elements only at 4-byte aligned
    // offsets; Pokemon OR's skinned models (bone weights at offsets 39/51) garbled on the console only
    SetVertexAlign(k.On("vtxalign", true));
    // vtxwordfetch (default 1): unaligned byte attributes fetched from their aligned word, no repack.
    // Console A/B (5da98355c): NSMB2 steady 44.4 -> 55.4 fps (+25 %), Pokemon OR + SM3DL + MK7 even;
    // every video and audio hash equal 0/1. 0: repack as before.
    SetVertexWordFetch(k.On("vtxwordfetch", true));
    SetDumpVertexGlsl(k.On("glsldump", false));
    SetGlslVariant(k.Get("glslvar"));
    SetIntAttributes(k.On("intattr", true));
    SetHwAccurateMul(k.On("hwmul", false));
    return vs_path;
}

// Uniforms, scissor, textures, and the experiment skips
void ApplyDrawKeys(const Common::FeatureKeys& k) {
    SetUniformReuse(k.On("unireuse", true));
    SetUniformDelta(k.On("unidelta", true));
    SetUniformFlags(k.On("uniflags", true));
    SetTinyScissor(k.On("gpuscissor", false));
    SetScissorLog(k.On("scissorlog", false));
    VideoCore::g_wipe_log = k.On("wipelog", false);
    // ETC1/ETC1A4 decoded by a GX2 draw (p112: NSMB2 47.2 -> 48.8 fps, slow frames halved, exact)
    g_etc_gpu = k.On("etcgpu", true);
    g_depth_fill = static_cast<int>(k.Num("depthfill", 0));
    // I2 gx2_texdecode / I3 gx2_depthreload (stable names, one switch each; 0 = the CPU path before
    // I2 / I3, kept as the fallback). Both are read per upload / per reinterpretation, so changing
    // the global at run time takes effect at the next one (no state to rebuild; texdecode texels are
    // the same either way, depthreload gives the real depth / stencil where the CPU path gives 0).
    // gx2_texdecode: non-ETC texture levels decoded from guest bytes by a GX2 draw (texture/texdec.h)
    g_texdecode = k.On("gx2_texdecode", true);
    // gx2_texdec_linear: the GPU decode reads 8x8 tiles; a linear surface (the screen capture
    // SaveVramSysArea leaves before a library applet, ALBW name entry) decodes on the CPU instead.
    // 0 = the old path: such a screen showed as repeated sawtooth bands
    g_texdecode_linear_cpu = k.On("gx2_texdec_linear", true);
    g_texdecode_mask = static_cast<u32>(k.Num("gx2_texdecode_mask", 0xFFF)); // diag: bisect formats
    g_texdecode_log = static_cast<int>(k.Num("gx2_texdecode_log", 8));
    g_texdecode_cemu = k.On("gx2_texdecode_cemu", false);
    // gx2_depthreload: a D24S8 target read as an RGBA8 texture (Pokemon OR outlines) converted on
    // the GPU (ReinterpretD24S8, bytes view = gxlab k2dre) instead of FlushRegion + upload of the
    // zeros the backend's depth download writes. reinterp = its old name
    g_reinterp = k.On("gx2_depthreload", k.On("reinterp", true)); // default on: console c2t matches citra_ref swrast
    g_reinterp_bytes = k.On("reinterpbytes", true);
    g_exp_uniskip = k.On("uniskip", false);
    g_exp_funiskip = k.On("funiskip", false);
    g_exp_lutskip = k.On("lutskip", false);
    g_exp_cpuvsskip = k.On("cpuvsskip", false);
}

// Shared shaders, stand-ins, direct vertex programs
void ApplyShaderKeys(const Common::FeatureKeys& k, bool gx2, const Vertex::PathChoice& vs_path) {
    // gx2_psshare (default on; 0 = the code before): shaders compiled, cached and shared per stage.
    // Set it before a game starts
    SharedShaders::g_on = k.On("gx2_psshare", true);
    // gx2_standin (default 1, Exp4 default with gx2_vsdirect, user 2026-12-17): what draws while a pipeline's pixel shader
    // compiles. 0 nothing (gx2pendskip); 1 a general pixel shader where its vertex shader is ready;
    // 2 also where it isn't (vertices shaded on the CPU); 3 (diag) always, also once the shader is
    // ready. Needs gx2_psshare. Read per draw
    Standin::g_standin = SharedShaders::g_on ? static_cast<u32>(k.Num("gx2_standin", 1)) : 0;
    SharedShaders::g_slow_vs = static_cast<u32>(k.Num("gx2_slow_vs", 1));
    Standin::g_rt_wait = k.On("gx2_standin_rt", false); // pixel/standin_ps.h; off: moves the Pokemon OR intro one-frame flash, does not remove it (console 2026-12-17), -3 %
    Standin::g_log = k.On("gx2_standin_log", false);
    SharedShaders::g_slow_ps = static_cast<u32>(k.Num("gx2_slow_ps", 1));
    AsyncCompile::g_pixel_first = k.On("gx2_psfirst", false);
    // gx2_vsdirect (default 1, Exp4 default; 0 = CafeGLSL): 1 = PICA vertex programs compiled straight to GX2 microcode, GLSL and
    // CafeGLSL for those not covered. With hwvs=0 (CPU) the third way to shade vertices. Needs
    // gx2_psshare. Set it before a game starts
    VsDirect::g_on = vs_path.direct; // = gx2_psshare && (vspath=gx2 or gx2_vsdirect)
    VsDirect::g_cap = static_cast<u32>(k.Num("gx2_vsdirect_cap", 0)); // diag: larger programs fall back
    VsDirect::g_dump = static_cast<u32>(k.Num("vsdump", 0)); // diag: VSDUMP lines (test programs)
    // vsloop (default 0, A/B): main-level jumps back (Luigi's Mansion DM: 16 configurations, ~11 s CafeGLSL
    // compiles each on the console) compiled by the direct compiler as a dispatch loop. Set it before a game starts
    VsDirect::g_loops = k.On("vsloop", false);
    if (gx2 && k.On("gx2_standin_check", false)) // diag: embedded general shaders == in-app compile
        Standin::Check();
    g_pend_skip = k.On("gx2pendskip", true); // default on: Cemu NSMB2 cold boot half the compiles, 23/25 frames == sync
}

// Lookup memos, in-place vertices, LUT rings, async compiles
void ApplyCacheKeys(const Common::FeatureKeys& k, bool gx2, bool battery) {
    auto& forms = Vertex::Glsl::g_forms;
    Pica::SetListRep(k.On("listrep", false));
    g_rt_flush = k.On(
        "rtflush",
        true); // CB flush before sampling a rendered surface (p83: left strip fixed, 0 fps cost)
    if (const std::string x = k.Get("xferlog"); !x.empty()) {
        // xferlog=<first vblank>,<last vblank>: XFER lines (video_core/gpu.cpp)
        VideoCore::g_xfer_first = static_cast<u32>(std::strtoul(x.c_str(), nullptr, 10));
        const auto comma = x.find(',');
        VideoCore::g_xfer_last =
            comma == std::string::npos
                ? VideoCore::g_xfer_first + 60
                : static_cast<u32>(std::strtoul(x.c_str() + comma + 1, nullptr, 10));
    }
    SetLutSkipSame(k.On("lutsame", true));
    SetStateCache(k.On("statecache", true));
    SetPipelineMemo(k.On("pipememo", true));
    SetPipelineDirty(k.On("pipedirty", true));
    SetLutCache(k.On("lutcache", true));
    SetVerticesInPlace(k.On("vtxinplace", true));
    // I4 gx2_vtxinplace (stable name; 0 = the old path: copies / gather + rebased indices): indexed
    // draws bind every vertex array in place at vertex 0 (no gather, no rebase; fallbacks counted
    // in VTXIP lines). gx2_vtxinplace_idx: u16 indices read in place as U16_LE (gxlab k5p: console
    // exact; Cemu draws nothing with U16_LE) instead of a swapped copy. Both are read per draw, so a
    // run-time switch takes effect at the next draw.
    SetIndexedInPlace(k.On("gx2_vtxinplace", true), k.On("gx2_vtxinplace_idx", false));
    // I5 gx2_lutring (stable name; 0 = one texture per LUT kind + GPU-idle wait on a change): LUT
    // textures as rings of 4 fenced slots (LUTRING lines). Read at every LUT change, but a switch at
    // run time keeps the other mode's last tables: set it before a game starts.
    g_lutring = k.On("gx2_lutring", true);
    forms.clamped_offsets = k.On("offreg", false);
    forms.single_select_mul = k.On("mulsel", true);
    // Async shader compiles (draws wait instead of the game stalling 50-340 ms per new shader):
    // on for play, off in batteries (deterministic frames)
    AsyncCompile::SetEnabled(gx2 && k.On("gx2async", !battery));
    g_tex_memo = k.On("texmemo", true); // D2c: repeat texture-unit lookups skipped (p73 MK7 +1.4%)
    g_proj2d = k.On("proj2d", true); // Pokemon OR intro: projected sunlight texture (ground was black)
    g_cubemap = k.On("cubemap", true); // FE Echoes sky: cube textures on unit 0 (were a null texture)
    // lightfix: light uniforms follow their own dirty bits on big-endian hosts; matches the PC reference
    // (Pokemon, NSMB2, MK7). F4 (MK7 yellow flash) is a Cemu-only artifact, not on the console (pg2/pg6)
    VideoCore::g_light_fix = k.On("lightfix", true);
}

// Debug lists (skippipe, skiptex, redpipe, drawlog), more memos, display lists
void ApplyDebugKeys(const Common::FeatureKeys& k, bool gx2) {
    const auto hex_list = [&](const char* key, std::vector<u64>& out) {
        out.clear();
        const std::string list = k.Get(key);
        for (size_t pos = 0; pos < list.size();) {
            const size_t comma = std::min(list.find(',', pos), list.size());
            out.push_back(std::strtoull(list.substr(pos, comma - pos).c_str(), nullptr, 16));
            pos = comma + 1;
        }
    };
    hex_list("skippipe", g_skip_pipes);
    hex_list("skiptex", g_skip_tex);
    hex_list("redpipe", g_red_pipes);
    g_pipe_out = k.Num("pipeout", 0);
    if (const std::string d = k.Get("drawlog"); !d.empty()) {
        g_drawlog_first = static_cast<u32>(std::strtoul(d.c_str(), nullptr, 10));
        const auto comma = d.find(',');
        g_drawlog_last = comma == std::string::npos ? g_drawlog_first + 2
                                                    : static_cast<u32>(std::strtoul(d.c_str() + comma + 1, nullptr, 10));
    }
    g_fetch_memo = k.On("fetchmemo", false); // C1: repeat fetch-shader layouts skipped
    g_vs_memo = k.On("vsmemo", true);        // D2d: repeat HW VS key hashes skipped (p73 MK7 +0.8%)
    VideoCore::g_fb_memo =
        k.On("fbmemo", true); // D2b: repeat framebuffer lookups skipped (p72 MK7 +2.6%)
    // I7 gx2_fbmemo (stable name; 0 = the fbmemo key before I7, all of regs 0x40-0x7F + 0x100-0x13F):
    // the memo key is the target words + viewport only (the words the lookup reads; FbMemoNarrow).
    // SM3DL: 38 % of fb lookups missed on registers alone. Read per lookup (run-time switch: next draw)
    VideoCore::g_fb_memo_narrow = k.On("gx2_fbmemo", true);
    // I8 gx2_displaylists (stable name; default OFF; 0 = every command straight into the command buffer,
    // the path before I8): each run of draws between GX2 syncs / side passes / PICA list ends is recorded
    // into a GX2 display list and called (gxlab kdl record path: SQ config packet in its idle form where
    // the texture set / VS / PS changes, list buffer flushed before recording, 32-byte pad). Read per
    // draw: a run-time switch takes effect at the next draw. Diag: gx2_dl_sqcfg (0 off, 1 changes =
    // decided, 2 every), gx2_dl_draws (draws a list, default 32)
    GX2DL::Configure(gx2 && k.On("gx2_displaylists", false), static_cast<u32>(k.Num("gx2_dl_sqcfg", 1)),
                     static_cast<u32>(k.Num("gx2_dl_draws", 32)));
    VideoCore::g_inv_memo =
        k.On("invmemo", true); // D2a: repeat draw-target invalidations skipped (p70 MK7 +4.4%)
}

// Measurement (meas, gpusplit, ...), frameskip, flushskip, fastvs
void ApplyDiagKeys(const Common::FeatureKeys& k) {
    WiiUMeas::g_on = k.On("meas", false);
#ifndef CITRA_WIIU_RELEASE // Exp7 measurement keys: diag builds only (compiled out of release builds)
    // vcensus / wcensus (diag/census.h): vertex copy reasons + reuse, gx2_wait sites
    GX2::Census::g_copies = k.On("vcensus", false);
    GX2::Census::g_waits = k.On("wcensus", false);
    // fbprof (video_core/wiiu/fbprof.h): the GPU thread's rasterizer-cache work by operation (FBPROF
    // lines once per PERF window); the Y2R profile reads the same key (azahar_wiiu session)
    FbProf::g_on = k.On("fbprof", false);
    // regcensus (video_core/wiiu/diag/reg_census.h): the gpu_regs bucket by PICA register
    Pica::RegCensus::g_on = k.On("regcensus", false);
#endif
    g_stream_buffer_bytes = StreamBufferBytes(static_cast<long>(k.Num("streammb", kStreamBufferMiB)));
    // Exp7 vertex cache (vertex/vcache.h): reuse unchanged vertex copies, off by default
    GX2::VCache::g_on = k.On("vcache", false);
    GX2::VCache::g_index = k.On("vcacheidx", false); // index buffers too (alone or with vcache)
    GX2::VCache::g_budget = GX2::VCache::BudgetBytes(static_cast<long>(k.Num("vcachemb", GX2::VCache::kDefaultMiB)));
    WiiUMeas::g_upmeas = k.On("upmeas", false); // U1: texture upload volume, timing, repeats
    WiiUMeas::g_texskip = k.On("texskip", false); // G1 (pa28, exact): Pokemon +11%, MK7/NSMB2 hashes identical
    WiiUMeas::g_texskip_wait = k.On("texskipwait", false); // 2026-12-09 core-0 stall hunt
    WiiUMeas::g_tex_read = k.On("texread", false); // 2026-12-09 stall hunt
    WiiUMeas::g_tex_hash = k.On("texhash", false);
    WiiUMeas::g_lookmeas = k.On("lookmeas", false); // pa32 bet R: rasterizer-cache lookup counters
    // gpusplit (gd2 D14): GPU-thread idle / surface-sync buckets
    WiiUPerf::g_gpu_split = k.On("gpusplit", false);
    // P5 frameskip (GX2): frameskip=N draws one of every N + 1 frames
    {
        const u32 frames = k.Num("frameskip", 0);
        RendererGX2::SetFrameskip(frames);
        if (frames)
            LOG_INFO(Render, "Frameskip: 1 of {} frames drawn", frames + 1);
    }
    // gx2core2: CPU reads skip the GPU-thread wait where the GPU never writes (battery key
    // flushskip=0 turns that off; core/wiiu/pagemarks/write_map.h)
    VideoCore::GpuWriteMap::enabled = k.On("flushskip", true);
    // markwords (exp5, default on; console A/B 12-21 with svctick): Mark sets the write map 32 pages at a time, skips what is set
    VideoCore::GpuWriteMap::mark_words = k.On("markwords", true);
    // Decoded shader interpreter (default on): fastvs=0 turns it off
    Pica::Shader::g_decoded_interpreter = k.On("fastvs", true);
    LOG_INFO(Render, "Decoded shader interpreter {}",
             Pica::Shader::g_decoded_interpreter ? "on" : "off");
}

} // namespace

void ApplyKeys(const Common::FeatureKeys& k, bool gx2, bool battery) {
    const Vertex::PathChoice vs_path = ApplyVertexKeys(k, gx2);
    ApplyDrawKeys(k);
    ApplyShaderKeys(k, gx2, vs_path);
    ApplyCacheKeys(k, gx2, battery);
    ApplyDebugKeys(k, gx2);
    ApplyDiagKeys(k);
}

} // namespace GX2
