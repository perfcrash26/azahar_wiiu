// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstring>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "video_core/renderer_gx2/core/util.h"
#include "video_core/renderer_gx2/pixel/shared_shaders.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/vs_direct.h"
#include "video_core/renderer_gx2/vertex/hw_options.h"
#include "video_core/renderer_gx2/vertex/vertex_path.h"

namespace GX2::Vertex {

Stats g_stats{};

Stage Prepare(const GpuProgram* program) {
    if (!program)
        return CpuPath().Prepare(nullptr);
    if (VsDirect::g_on) {
        Stage stage = Gx2DirectPath().Prepare(program);
        if (stage.why == Fallback::None)
            return stage;
    }
    return GlslPath().Prepare(program);
}

namespace {
// gsgpu: VS + GS pairs and their draws, only once there are any (before the draws: the log cuts long
// lines). Called in the LOG_INFO arguments only: not in the Exp release build
[[maybe_unused]] std::string GsPart(const VsDirect::CompileStats& direct) {
    if (!direct.gs_compiles && !direct.gs_fallbacks && !g_stats.gs_draws)
        return {};
    return fmt::format(" | gs pairs {} fallbacks {}{} draws {}", direct.gs_compiles,
                       direct.gs_fallbacks, direct.gs_reasons, g_stats.gs_draws);
}
} // namespace

void LogStats() {
    static Stats last{};
    if (std::memcmp(&last, &g_stats, sizeof(last)) == 0)
        return;
    last = g_stats;
    const VsDirect::CompileStats direct = VsDirect::GetCompileStats();
    const auto& sh = SharedShaders::g_stats;
    const u64 first_ms = sh.first_ms;
    const Path path = !HardwareVertexShaders() ? Path::Cpu : VsDirect::g_on ? Path::Gx2 : Path::Glsl;
    LOG_INFO(Render,
             "VSPATH {} | direct {} ({} programs) mean {:.1f} max {:.1f} ms | fallbacks {}{}{} | draws direct "
             "{} glsl {} cpu {} skipped {} (vs {} ps {}) | last vertex compile {:.1f} s, last compile "
             "{:.1f} s after the first pipeline",
             PathName(path), direct.compiles, direct.programs,
             direct.compiles ? direct.compile_us / 1000.0 / direct.compiles : 0.0,
             direct.compile_max_us / 1000.0, direct.fallbacks, direct.reasons, GsPart(direct),
             g_stats.direct_draws,
             g_stats.glsl_draws, g_stats.cpu_draws, sh.skipped_vs + sh.skipped_ps, sh.skipped_vs,
             sh.skipped_ps,
             first_ms && g_stats.last_vs_ms > first_ms ? (g_stats.last_vs_ms - first_ms) / 1000.0
                                                       : 0.0,
             first_ms && sh.last_ms > first_ms ? (sh.last_ms - first_ms) / 1000.0 : 0.0);
}

} // namespace GX2::Vertex
