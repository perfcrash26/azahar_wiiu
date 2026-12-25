// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// vspath=cpu, and every draw the GPU paths leave: PicaCore shades the vertices and hands over
// triangles, drawn here with the CPU path's pass-through vertex shader (vertex/vertex_path.h)

#include <algorithm>
#include <cstring>
#include <new>
#include <gx2/draw.h>
#include <gx2/mem.h>
#include "common/logging/log.h"
#include "common/scope_exit.h"
#include "common/wiiu_perf.h"
#include "video_core/pica/output_vertex.h"
#include "video_core/renderer_gx2/core/rasterizer.h"

namespace GX2 {

namespace {
bool direct_vertices = true;

// As RasterizerAccelerated's (static there)
bool QuaternionsOpposite(Common::Vec4<Pica::f24> qa, Common::Vec4<Pica::f24> qb) {
    const Common::Vec4f a{qa.x.ToFloat32(), qa.y.ToFloat32(), qa.z.ToFloat32(), qa.w.ToFloat32()};
    const Common::Vec4f b{qb.x.ToFloat32(), qb.y.ToFloat32(), qb.z.ToFloat32(), qb.w.ToFloat32()};
    return Common::Dot(a, b) < 0.f;
}

// Sizing: which draws could run their vertex shader on GX2.
// Without geometry shaders in CafeGLSL, lit draws (quaternion fix-up) and GS draws can't.
u64 draws_unlit, draws_lit, draws_gs, verts_unlit, verts_lit, verts_gs;
} // namespace

void SetDirectVertices(bool on) {
    RasterizerGX2::SetDirectVertices(on);
}

void LogCpuDraws() {
    LOG_INFO(Render, "DRAWS unlit={} ({} verts) lit={} ({} verts) gs={} ({} verts) since last line",
             draws_unlit, verts_unlit, draws_lit, verts_lit, draws_gs, verts_gs);
    draws_unlit = draws_lit = draws_gs = verts_unlit = verts_lit = verts_gs = 0;
}

void RasterizerGX2::SetDirectVertices(bool on) {
    direct_vertices = on;
    LOG_INFO(Render, "GX2 direct vertices {}", on ? "on" : "off");
}

// CPU-shaded triangles are built in place in the stream buffer: the vertex_batch vector plus the
// memcpy into the stream was ~14% of an MK7 vst frame on the console (p11). A draw beyond half the
// ring falls back to vertex_batch, so its first chunks can't be overwritten before it is drawn.
void RasterizerGX2::AddTriangle(const Pica::OutputVertex& v0, const Pica::OutputVertex& v1,
                                const Pica::OutputVertex& v2) {
    constexpr u32 vertex_size = sizeof(HardwareVertex);
    if (!direct_vertices || chunk_vertices * vertex_size > STREAM_BUFFER_SIZE / 2) {
        RasterizerAccelerated::AddTriangle(v0, v1, v2);
        return;
    }
    if (open_count + 3 > open_capacity) {
        CloseVertexChunk();
        u32 available = 0;
        open_chunk = stream.Reserve(64 * 3 * vertex_size, GX2_VERTEX_BUFFER_ALIGNMENT, &available);
        open_capacity = available / vertex_size / 3 * 3;
        open_count = 0;
    }
    auto* out = reinterpret_cast<HardwareVertex*>(open_chunk) + open_count;
    ZeroLines(out, 3 * vertex_size);
    new (out) HardwareVertex(v0, false);
    new (out + 1) HardwareVertex(v1, QuaternionsOpposite(v0.quat, v1.quat));
    new (out + 2) HardwareVertex(v2, QuaternionsOpposite(v0.quat, v2.quat));
    open_count += 3;
    chunk_vertices += 3;
}

void RasterizerGX2::CloseVertexChunk() {
    if (!open_chunk) {
        return;
    }
    const u32 size = open_count * static_cast<u32>(sizeof(HardwareVertex));
    stream.Finish(open_chunk, size);
    if (open_count) {
        StreamBuffer::Commit(open_chunk, size, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
        vertex_chunks.push_back({open_chunk, open_count});
    }
    open_chunk = nullptr;
    open_count = open_capacity = 0;
}

void RasterizerGX2::DrawTriangles() {
    DrawCpuTriangles(0);
}

// shadowskip (pica/shadow_skip.h): PicaCore skipped LoadVertices of a shadow-mode draw. What
// DrawTriangles did for it stays: the DRAWS counts and BeginDraw (uniform sync, then
// DropShadowDraw returns nullptr), so later draws see the same state
void RasterizerGX2::DropShadowBatch(u32 vertices) {
    DrawCpuTriangles(vertices);
}

void RasterizerGX2::DrawCpuTriangles(std::size_t dropped) {
    CloseVertexChunk();
    const std::size_t total = chunk_vertices + vertex_batch.size() + dropped;
    if (total == 0) {
        return;
    }
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Gx2Submit);
    debug_draws++;
    if (regs.pipeline.use_gs != Pica::PipelineRegs::UseGS::No) {
        draws_gs++;
        verts_gs += total;
    } else if (!regs.lighting.disable) {
        draws_lit++;
        verts_lit += total;
    } else {
        draws_unlit++;
        verts_unlit += total;
    }
    SCOPE_EXIT({
        vertex_batch.clear();
        vertex_chunks.clear();
        chunk_vertices = 0;
    });
    pending = Pending::None;
    const Pipeline* pipeline = BeginDraw(nullptr);
    if (!pipeline) {
        CountSkipped(pending);
        return;
    }
    WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
    for (const auto& chunk : vertex_chunks) {
        GX2SetAttribBuffer(0, chunk.count * static_cast<u32>(sizeof(HardwareVertex)),
                           sizeof(HardwareVertex), chunk.data);
        GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, chunk.count, 0, 1);
    }
    constexpr std::size_t max_vertices =
        3 * (STREAM_BUFFER_SIZE / 4 / (3 * sizeof(HardwareVertex)));
    for (std::size_t base = 0; base < vertex_batch.size(); base += max_vertices) {
        const std::size_t count = std::min(max_vertices, vertex_batch.size() - base);
        const u32 size = static_cast<u32>(count * sizeof(HardwareVertex));
        u8* vertices = stream.Allocate(size, GX2_VERTEX_BUFFER_ALIGNMENT);
        std::memcpy(vertices, vertex_batch.data() + base, size);
        StreamBuffer::Commit(vertices, size, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
        GX2SetAttribBuffer(0, size, sizeof(HardwareVertex), vertices);
        GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, static_cast<u32>(count), 0, 1);
    }
    runtime.MarkBusy();
}

} // namespace GX2
