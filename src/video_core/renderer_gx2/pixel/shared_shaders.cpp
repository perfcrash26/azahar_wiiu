// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <coreinit/time.h>
#include "common/hash.h"
#include "common/logging/log.h"
#include "video_core/renderer_gx2/pixel/async_compile.h"
#include "video_core/renderer_gx2/pixel/shader_cache.h"
#include "video_core/renderer_gx2/pixel/shared_shaders.h"
#include "video_core/renderer_gx2/core/util.h"
#include "video_core/renderer_gx2/vertex/vertex_path.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/r700/isa.h"

namespace GX2::SharedShaders {

bool g_on = true;
u32 g_slow_vs = 1, g_slow_ps = 1;
Stats g_stats{};

namespace {

template <typename Shader>
struct Entry {
    State state = State::Pending;
    Shader* shader = nullptr;
    u32 cache_generation = 0; // the cache file it was read from or stored to
};

// Held for lookups only, never over a compile: the emulation thread asks while one runs
std::mutex mutex;
std::unordered_map<u64, Entry<GX2VertexShader>> vertex_shaders;
std::unordered_map<u64, Entry<GX2PixelShader>> pixel_shaders;

template <typename Shader>
auto& Map() {
    if constexpr (std::is_same_v<Shader, GX2VertexShader>)
        return vertex_shaders;
    else
        return pixel_shaders;
}

template <typename Shader>
Shader* LoadStage(const std::string& source) {
    if constexpr (std::is_same_v<Shader, GX2VertexShader>)
        return ShaderCache::LoadVertex(source);
    else
        return ShaderCache::LoadPixel(source);
}

template <typename Shader>
void StoreStage(const std::string& source, const Shader* shader) {
    if constexpr (std::is_same_v<Shader, GX2VertexShader>)
        ShaderCache::StoreVertex(source, shader);
    else
        ShaderCache::StorePixel(source, shader);
}

template <typename Shader>
void Publish(u64 key, Shader* shader, u32 generation) {
    if (shader)
        CountLoops(shader->program, shader->size, shader->loopVarCount);
    std::scoped_lock lock{mutex};
    Map<Shader>()[key] = {shader ? State::Ready : State::Failed, shader, generation};
}

template <typename Shader>
Shader* Compile(const std::string& source, u64 key) {
    std::string log;
    const u32 generation = ShaderCache::Generation();
    Shader* shader;
    if constexpr (std::is_same_v<Shader, GX2VertexShader>)
        shader = CompileVertex(source, log);
    else
        shader = CompilePixel(source, log);
    if (!shader) {
        LOG_ERROR(Render, "GX2: {} shader {:016x} failed to compile: {}",
                  std::is_same_v<Shader, GX2VertexShader> ? "vertex" : "pixel", key, log);
    } else {
        // Before it is published: ApplyCfSplit must not change a program in use
        if constexpr (std::is_same_v<Shader, GX2VertexShader>)
            ApplyCfSplit(shader);
    }
    Publish(key, shader, generation);
    if (shader)
        StoreStage(source, shader); // (the cache keeps the program as compiled)
    return shader;
}

template <typename Shader>
State Find(u64 key, Shader** shader) {
    std::scoped_lock lock{mutex};
    const auto it = Map<Shader>().find(key);
    if (it == Map<Shader>().end())
        return State::Failed;
    *shader = it->second.shader;
    return it->second.state;
}

template <typename Shader>
State Get(const std::string& source, u64 key, bool async, Shader** shader) {
    *shader = nullptr;
    bool other_game = false;
    {
        std::scoped_lock lock{mutex};
        if (const auto it = Map<Shader>().find(key); it != Map<Shader>().end()) {
            auto& entry = it->second;
            *shader = entry.shader;
            if (entry.state != State::Ready || entry.cache_generation == ShaderCache::Generation())
                return entry.state;
            entry.cache_generation = ShaderCache::Generation();
            other_game = true;
        } else {
            Map<Shader>()[key] = {};
        }
    }
    if (other_game) { // compiled for the previous game: this game's cache file gets it too
        StoreStage(source, *shader);
        return State::Ready;
    }
    if (Shader* cached = LoadStage<Shader>(source)) {
        g_stats.cache_hits++;
        if constexpr (std::is_same_v<Shader, GX2VertexShader>)
            ApplyCfSplit(cached);
        Publish(key, cached, ShaderCache::Generation());
        *shader = cached;
        return State::Ready;
    }
    if (async) {
        constexpr bool vertex = std::is_same_v<Shader, GX2VertexShader>;
        AsyncCompile::SubmitStage(vertex, [source, key, queued = OSGetSystemTime()] {
            Compile<Shader>(source, key);
            const u64 us = OSTicksToMicroseconds(OSGetSystemTime() - queued);
            g_stats.wait_max_us = std::max(g_stats.wait_max_us, us);
            LOG_INFO(Render, "SHWAIT {} {:016x} ready {:.1f} ms after it was asked for",
                     vertex ? "vs" : "ps", key, us / 1000.0);
        });
        return State::Pending;
    }
    *shader = Compile<Shader>(source, key);
    return *shader ? State::Ready : State::Failed;
}

} // namespace

u64 Key(const std::string& source) {
    return Common::ComputeHash64(source.data(), source.size());
}

State GetVertex(const std::string& source, u64 key, bool async, GX2VertexShader** shader) {
    return Get(source, key, async, shader);
}

State GetPixel(const std::string& source, u64 key, bool async, GX2PixelShader** shader) {
    return Get(source, key, async, shader);
}

State FindVertex(u64 key, GX2VertexShader** shader) {
    return Find(key, shader);
}

State FindPixel(u64 key, GX2PixelShader** shader) {
    return Find(key, shader);
}

void CountLoops(const void* program, u32 size, u32 loop_vars) {
    const auto* code = static_cast<const u8*>(program);
    for (u32 at = 0; at + 8 <= size; at += 8) {
        const u32 word1 = r700::Get(code + at + 4);
        if ((word1 >> 26 & 15) >= 8) // ALU clause
            continue;
        const u32 op = word1 >> 23 & 0x7F;
        if (op == r700::CF_LOOP_START || op == r700::CF_LOOP_START_DX10 ||
            op == r700::CF_LOOP_START_NO_AL) {
            g_stats.loops++;
            if (!loop_vars) {
                g_stats.loops_bad++;
                LOG_ERROR(Render, "GX2: a shader of {} bytes has loops and no loop constant", size);
            }
            return;
        }
        if (word1 >> 21 & 1) // end of program
            return;
    }
}

void CountCompile(bool vertex, u64 us) {
    Stats& s = g_stats;
    const bool async = AsyncCompile::OnThread();
    (vertex ? s.vs_compiles : s.ps_compiles)++;
    (vertex ? s.vs_async : s.ps_async) += async;
    (vertex ? s.vs_us : s.ps_us) += us;
    auto& max_us = vertex ? s.vs_max_us : s.ps_max_us;
    max_us = std::max(max_us, us);
    s.last_ms = OSTicksToMilliseconds(OSGetSystemTime());
    if (vertex)
        Vertex::g_stats.last_vs_ms = s.last_ms;
}

void LogStats() {
    Vertex::LogStats();
    static Stats last{};
    const Stats& s = g_stats;
    if (std::memcmp(&last, &s, sizeof(s)) == 0)
        return;
    last = s;
    LOG_INFO(Render,
             "SHSTAT compiles {} (vs {} ps {}) ms {} (vs {} ps {}) cached {} pipelines {} | draws "
             "standin {} (cpu vertices {}) skipped {} (vs {} ps {}, not covered {}) cpu pending {} | "
             "with loops {} (without the loop constant {})",
             s.vs_compiles + s.ps_compiles, s.vs_compiles, s.ps_compiles,
             (s.vs_us + s.ps_us) / 1000, s.vs_us / 1000, s.ps_us / 1000, s.cache_hits, s.pipelines,
             s.standin, s.standin_cpu, s.skipped_vs + s.skipped_ps, s.skipped_vs, s.skipped_ps,
             s.skipped_config, s.cpu_pending, s.loops, s.loops_bad);
    const auto mean = [](u64 us, u32 n) { return n ? us / 1000.0 / n : 0.0; };
    LOG_INFO(Render,
             "SHTIME vs n {} ({} on the compile thread) mean {:.1f} max {:.1f} ms | ps n {} ({} on the "
             "compile thread) mean {:.1f} max {:.1f} ms | longest wait {:.1f} ms | last compile ended "
             "{:.1f} s after the first pipeline",
             s.vs_compiles, s.vs_async, mean(s.vs_us, s.vs_compiles), s.vs_max_us / 1000.0,
             s.ps_compiles, s.ps_async, mean(s.ps_us, s.ps_compiles), s.ps_max_us / 1000.0,
             s.wait_max_us / 1000.0,
             s.first_ms && s.last_ms > s.first_ms ? (s.last_ms - s.first_ms) / 1000.0 : 0.0);
}

} // namespace GX2::SharedShaders
