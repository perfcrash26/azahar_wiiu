// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include "common/feature_keys.h"
#include "common/logging/log.h"
#include "video_core/gpu.h"
#include "video_core/gpu_write_map.h"
#include "video_core/rasterizer_cache/rasterizer_cache.h"
#include "video_core/renderer_gx2/gx2_async_compile.h"
#include "video_core/renderer_gx2/gx2_keys.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/gx2_rasterizer.h"
#include "video_core/renderer_gx2/gx2_util.h"
#include "video_core/renderer_gx2/renderer_gx2.h"
#include "video_core/shader/generator/glsl_shader_decompiler.h"
#include "video_core/shader/shader_interpreter.h"
#include "video_core/wiiu_meas.h"

namespace GX2 {

void ApplyKeys(const Common::FeatureKeys& k, bool gx2, bool battery) {
    // gx2dbg=<mask> (battery): renderer debug switches, see GX2::DebugMask
    if (!k.Get("gx2dbg").empty())
        GX2::SetDebugMask(std::atoi(k.Get("gx2dbg").c_str()));
    // P2: PICA vertex shaders on GX2, lit draws too: the default since p17b (MK7 x2.6, the four
    // games like the CPU path); hwvs=0 / hwlit=0 turn them off
    SetHardwareVertexShaders(gx2 && k.On("hwvs", true));
    SetHardwareLit(k.On("hwlit", true));
    SetDirectVertices(k.On("vtxdirect", true));
    SetZeroLines(k.On("vtxzero", true));
    SetStreamZero(k.On("strzero", true));
    SetHwDebug(k.On("hwsync", false), k.On("hwinval", false), k.On("zclip", true));
    // p107-p109: deep-stack (address-register) programs render right on the console GPU with
    // flatjmp off, at the same speed (NSMB2 47.1, MK7 34.5 fps); flatjmp=1 miscompiled NSMB2's
    // skinned quaternion code (intro Koopalings missing)
    GX2::SetAddressProgramsOnGpu(k.On("hwaddr", true));
    SetNestedIndexOnCpu(k.On("hwnest", true)); // p79/p80: fixes the console missing glyphs
    SetDepthPair(k.On("depthpair", true)); // pokegfx: CPU/GPU depth mismatch between passes (Pokemon)
    Pica::Shader::Generator::GLSL::SetFlatJumps(k.On("flatjmp", false));
    SetAddressProgramsOnCpu(k.On("addrcpu", false));
    SetFetch8888(k.On("fetch8888", false));
    SetCpuVertexShaders(k.Get("cpuvs"));
    // cpufix: PICA programs that draw wrong on the console GPU (not in Cemu) and are cheap on the
    // CPU path: 817a4cf3f5a9e9bb = Pokemon OR intro, the furry Pokemon at the pond (console pg4: a
    // white streak across the water on GX2; 2 draws, 26.1 -> 24.9 fps). cpufix=none: off
    SetCpuPrograms(k.Get("cpuprog") + "," + k.Get("cpufix", "none"));
    // vtxalign (default on, console pg5): Latte fetches 32-bit vertex elements only at 4-byte aligned
    // offsets; Pokemon OR's skinned models (bone weights at offsets 39/51) garbled on the console only
    SetVertexAlign(k.On("vtxalign", true));
    SetDumpVertexGlsl(k.On("glsldump", false));
    SetGlslVariant(k.Get("glslvar"));
    SetIntAttributes(k.On("intattr", true));
    SetHwAccurateMul(k.On("hwmul", false));
    SetUniformReuse(k.On("unireuse", true));
    SetUniformDelta(k.On("unidelta", true));
    SetUniformFlags(k.On("uniflags", true));
    SetTinyScissor(k.On("gpuscissor", false));
    SetScissorLog(k.On("scissorlog", false));
    VideoCore::g_wipe_log = k.On("wipelog", false);
    // ETC1/ETC1A4 decoded by a GX2 draw (p112: NSMB2 47.2 -> 48.8 fps, slow frames halved, exact)
    g_etc_gpu = k.On("etcgpu", true);
    g_depth_fill = static_cast<int>(k.Num("depthfill", 0));
    g_reinterp = k.On("reinterp", false); // Pokemon OR intro: D24S8 depth read as RGBA8
    g_reinterp_bytes = k.On("reinterpbytes", true);
    g_exp_uniskip = k.On("uniskip", false);
    g_exp_funiskip = k.On("funiskip", false);
    g_exp_lutskip = k.On("lutskip", false);
    g_exp_cpuvsskip = k.On("cpuvsskip", false);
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
    Pica::Shader::Generator::GLSL::SetClampedOffsets(k.On("offreg", false));
    Pica::Shader::Generator::GLSL::SetSingleSelectMul(k.On("mulsel", true));
    // Async shader compiles (draws wait instead of the game stalling 50-340 ms per new shader):
    // on for play, off in batteries (deterministic frames)
    AsyncCompile::SetEnabled(gx2 && k.On("gx2async", !battery));
    g_tex_memo = k.On("texmemo", true); // D2c: repeat texture-unit lookups skipped (p73 MK7 +1.4%)
    g_proj2d = k.On("proj2d", true); // Pokemon OR intro: projected sunlight texture (ground was black)
    // lightfix: light uniforms follow their own dirty bits on big-endian hosts; matches the PC reference
    // (Pokemon, NSMB2, MK7). F4 (MK7 yellow flash) is a Cemu-only artifact, not on the console (pg2/pg6)
    VideoCore::g_light_fix = k.On("lightfix", true);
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
    VideoCore::g_inv_memo =
        k.On("invmemo", true); // D2a: repeat draw-target invalidations skipped (p70 MK7 +4.4%)
    WiiUMeas::g_on = k.On("meas", false);
    WiiUMeas::g_upmeas = k.On("upmeas", false); // U1: texture upload volume, timing, repeats
    WiiUMeas::g_texskip = k.On("texskip", false); // G1 (pa28, exact): Pokemon +11%, MK7/NSMB2 hashes identical
    WiiUMeas::g_lookmeas = k.On("lookmeas", false); // pa32 bet R: rasterizer-cache lookup counters
    // P5 frameskip (GX2): frameskip=N draws one of every N + 1 frames
    {
        const u32 frames = k.Num("frameskip", 0);
        RendererGX2::SetFrameskip(frames);
        if (frames)
            LOG_INFO(Render, "Frameskip: 1 of {} frames drawn", frames + 1);
    }
    // gx2core2: CPU reads skip the GPU-thread wait where the GPU never writes (battery key
    // flushskip=0 turns that off; video_core/gpu_write_map.h)
    VideoCore::GpuWriteMap::enabled = k.On("flushskip", true);
    // Decoded shader interpreter (default on): fastvs=0 turns it off
    Pica::Shader::g_decoded_interpreter = k.On("fastvs", true);
    LOG_INFO(Render, "Decoded shader interpreter {}",
             Pica::Shader::g_decoded_interpreter ? "on" : "off");
}

} // namespace GX2
