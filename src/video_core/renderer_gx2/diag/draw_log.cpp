// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Per-draw debug lines of the rasterizer (keys drawlog, scissorlog, wipelog: DRAWLOG / DRAWLIGHT,
// SCISSOR, WIPE lines). Called from BeginDraw only while their key is on.

#include <algorithm>
#include <cstring>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "video_core/gpu.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/core/rasterizer.h"

namespace GX2 {

void RasterizerGX2::LogDrawLine(const Pipeline& pipeline, bool hw, bool using_depth_fb) {
    // drawlog=<first vblank>,<last vblank>: one line per draw (Pokemon black-scene hunt)
    const auto& output_merger = regs.framebuffer.output_merger;
    const auto& fb_regs = regs.framebuffer.framebuffer;
    const u32 vb = VideoCore::XferVblank();
    if (vb >= g_drawlog_first && vb <= g_drawlog_last) {
        std::string tex;
        const auto pica_textures = regs.texturing.GetTextures();
        for (u32 i = 0; i < pica_textures.size(); i++) {
            const auto& t = pica_textures[i];
            if (!t.enabled)
                continue;
            tex += fmt::format(" t{}={:08x}/f{}/ty{}/{}x{}", i, t.config.GetPhysicalAddress(),
                               static_cast<u32>(t.format), static_cast<u32>(t.config.type.Value()),
                               t.config.width.Value(), t.config.height.Value());
        }
        LOG_INFO(Render,
                 "DRAWLOG vb {} pipe {:016x} hw {} prog {:016x} color {:08x}/f{} depth {:08x}/f{} light {} "
                 "blend {} depthtest {}/{} write {}{}",
                 vb, pipeline.hash, hw, pica.vs_setup.GetProgramCodeHash(), fb_regs.GetColorBufferPhysicalAddress(),
                 static_cast<u32>(fb_regs.color_format.Value()),
                 using_depth_fb ? fb_regs.GetDepthBufferPhysicalAddress() : 0,
                 static_cast<u32>(fb_regs.depth_format.Value()),
                 regs.lighting.disable ? 0 : 1, output_merger.alphablend_enable.Value(),
                 output_merger.depth_test_enable.Value(),
                 static_cast<u32>(output_merger.depth_test_func.Value()),
                 output_merger.depth_write_enable.Value(), tex);
        if (!regs.lighting.disable) {
            const auto& l0 = fs_data.light_src[0];
            const auto& r0 = regs.lighting.light[0];
            LOG_INFO(Render,
                     "DRAWLIGHT vb {} uni gamb {:.3f},{:.3f},{:.3f} l0 diff {:.3f},{:.3f},{:.3f} "
                     "amb {:.3f},{:.3f},{:.3f} pos {:.2f},{:.2f},{:.2f} | regs gamb {} l0 diff {} amb {} "
                     "num {} dirty {}",
                     vb, fs_data.lighting_global_ambient.x, fs_data.lighting_global_ambient.y,
                     fs_data.lighting_global_ambient.z, l0.diffuse.x, l0.diffuse.y,
                     l0.diffuse.z, l0.ambient.x, l0.ambient.y, l0.ambient.z, l0.position.x,
                     l0.position.y, l0.position.z, regs.lighting.global_ambient.r.Value(),
                     r0.diffuse.r.Value(), r0.ambient.r.Value(), regs.lighting.max_light_index.Value(),
                     fs_data_dirty);
        }
    }
}

void RasterizerGX2::LogScissor(const FbHelper& fb_helper) {
    // Left strip (NSMB2 wipe): the PICA scissor mode and box (surface coordinates, tested in the
    // fragment shader against gl_FragCoord) and the hardware draw rect, on change
    const auto [scissor_x1, scissor_y2, scissor_x2, scissor_y1] = fb_helper.Scissor();
    static u32 last[9]{};
    static u64 scissor_draws = 0;
    scissor_draws++;
    const auto dr = fb_helper.DrawRect();
    const auto vp = fb_helper.Viewport();
    const u32 now[9] = {static_cast<u32>(regs.rasterizer.scissor_test.mode.Value()),
                        static_cast<u32>(scissor_x1), static_cast<u32>(scissor_y1),
                        static_cast<u32>(scissor_x2), static_cast<u32>(scissor_y2),
                        dr.left, dr.bottom, dr.right, dr.top};
    if (std::memcmp(now, last, sizeof(now)) != 0) {
        std::memcpy(last, now, sizeof(now));
        LOG_INFO(Render, "SCISSOR draw {} mode {} box x {}-{} y {}-{} drawrect x {}-{} y {}-{} viewport {},{} {}x{}",
                 scissor_draws, now[0], now[1], now[3], now[2], now[4], now[5], now[7],
                 now[6], now[8], vp.x, vp.y, vp.width, vp.height);
    }
}

void RasterizerGX2::LogWipe(const FbHelper& fb_helper, bool hw) {
    // wipelog=1 (NSMB2 wipe strip): every draw's target, state, texture 0 and NDC bounds
    const auto [scissor_x1, scissor_y2, scissor_x2, scissor_y1] = fb_helper.Scissor();
    const Framebuffer* framebuffer = fb_helper.Framebuffer();
    const auto dr = fb_helper.DrawRect();
    const auto vp = fb_helper.Viewport();
    const auto& om = regs.framebuffer.output_merger;
    const auto& fbr = regs.framebuffer.framebuffer;
    u32 cw = 0, ch = 0, ca = 0, dw = 0, dh = 0, da = 0;
    if (framebuffer->color_id) {
        const auto& s = res_cache.GetSurface(framebuffer->color_id);
        ca = s.addr, cw = s.width, ch = s.height;
    }
    if (framebuffer->depth_id) {
        const auto& s = res_cache.GetSurface(framebuffer->depth_id);
        da = s.addr, dw = s.width, dh = s.height;
    }
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, wmin = 1e9f;
    u32 nv = 0;
    const auto bound = [&](const HardwareVertex* v, std::size_t n) {
        for (std::size_t i = 0; i < n; i++, nv++) {
            const float w = v[i].position.w;
            wmin = std::min(wmin, w);
            if (w == 0.0f)
                continue;
            x0 = std::min(x0, v[i].position.x / w), x1 = std::max(x1, v[i].position.x / w);
            y0 = std::min(y0, v[i].position.y / w), y1 = std::max(y1, v[i].position.y / w);
        }
    };
    for (const auto& c : vertex_chunks)
        bound(reinterpret_cast<const HardwareVertex*>(c.data), c.count);
    bound(vertex_batch.data(), vertex_batch.size());
    if (nv <= 6) {
        // Small draws (quads): every vertex, clip position and texcoord 0
        const auto dump = [&](const HardwareVertex* v, std::size_t n) {
            for (std::size_t i = 0; i < n; i++) {
                LOG_INFO(Render, "WIPE3 pos {:.4f} {:.4f} {:.4f} {:.4f} tc0 {:.4f} {:.4f} col {:.3f} {:.3f}",
                         v[i].position.x, v[i].position.y, v[i].position.z, v[i].position.w,
                         v[i].tex_coord0.x, v[i].tex_coord0.y, v[i].color.x, v[i].color.w);
            }
        };
        for (const auto& c : vertex_chunks)
            dump(reinterpret_cast<const HardwareVertex*>(c.data), c.count);
        dump(vertex_batch.data(), vertex_batch.size());
    }
    const auto t0 = regs.texturing.GetTextures()[0];
    u32 blend_raw;
    std::memcpy(&blend_raw, &om.alpha_blending, sizeof(blend_raw));
    // Two lines: the console log cuts lines at ~256 characters
    LOG_INFO(Render,
             "WIPE vb {} draw hw {} fb {:08x} {}x{} flip {} color {:08x} {}x{} depth {:08x} "
             "{}x{} dr x {}-{} y {}-{} vp {},{} {}x{} sc {} {}-{} {}-{}",
             VideoCore::XferVblank(), hw, fbr.GetColorBufferPhysicalAddress(),
             fbr.GetWidth(), fbr.GetHeight(), fbr.IsFlipped(), ca, cw, ch, da, dw, dh, dr.left,
             dr.right, dr.bottom, dr.top, vp.x, vp.y, vp.width, vp.height,
             static_cast<u32>(regs.rasterizer.scissor_test.mode.Value()), scissor_x1,
             scissor_x2, scissor_y1, scissor_y2);
    LOG_INFO(Render,
             "WIPE2 st {} f{} {:02x}/{:02x}/{:02x} op {:03x} z {} f{} w{} at {} f{} {:02x} "
             "mask {:x} bl {} {:08x} t0 {} {:08x} {}x{} f{} wr {}/{} b {:08x} "
             "v {} x {:.3f}..{:.3f} y {:.3f}..{:.3f} w {:.3f}",
             static_cast<u32>(om.stencil_test.enable),
             static_cast<u32>(om.stencil_test.func.Value()),
             static_cast<u32>(om.stencil_test.reference_value),
             static_cast<u32>(om.stencil_test.input_mask),
             static_cast<u32>(om.stencil_test.write_mask), om.stencil_test.raw_op & 0xfff,
             static_cast<u32>(om.depth_test_enable),
             static_cast<u32>(om.depth_test_func.Value()),
             static_cast<u32>(om.depth_write_enable), static_cast<u32>(om.alpha_test.enable),
             static_cast<u32>(om.alpha_test.func.Value()),
             static_cast<u32>(om.alpha_test.ref), (om.depth_color_mask >> 8) & 0xf,
             static_cast<u32>(om.alphablend_enable), blend_raw, t0.enabled,
             t0.config.GetPhysicalAddress(), static_cast<u32>(t0.config.width),
             static_cast<u32>(t0.config.height), static_cast<u32>(t0.format),
             static_cast<u32>(t0.config.wrap_s.Value()),
             static_cast<u32>(t0.config.wrap_t.Value()), t0.config.border_color.raw, nv, x0,
             x1, y0, y1, wmin);
}

} // namespace GX2
