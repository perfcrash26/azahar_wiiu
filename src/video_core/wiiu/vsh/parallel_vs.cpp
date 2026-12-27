// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <array>
#include <vector>
#include "video_core/pica/geometry_pipeline.h"
#include "video_core/pica/regs_shader.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/pica/shader_unit.h"
#include "video_core/pica/vertex_loader.h"
#include "video_core/shader/shader.h"
#include "video_core/wiiu/diag/reg_census_glue.h"
#include "video_core/wiiu/vsh/parallel_vs.h"
#include "video_core/wiiu/vsh/vertex_workers.h"

namespace Pica::ParallelVs {
namespace {

struct Work {
    u32 index, vertex;
};
std::vector<Work> work;
std::vector<u32> slot_of;
std::vector<AttributeBuffer> outputs;

// The vertices that run the shader (work) and the work slot of each index (slot_of), with the
// upstream draw's circular-replacement vertex cache
void PlanWork(const Draw& d) {
    constexpr std::size_t VERTEX_CACHE_SIZE = 64;
    std::array<bool, VERTEX_CACHE_SIZE> vertex_cache_valid{};
    std::array<u16, VERTEX_CACHE_SIZE> vertex_cache_ids;
    std::array<u32, VERTEX_CACHE_SIZE> cache_slot;
    u32 vertex_cache_pos = 0;
    work.clear();
    slot_of.resize(d.num_vertices);
    for (u32 index = 0; index < d.num_vertices; ++index) {
        const u32 vertex = d.is_indexed ? (d.index_u16 ? static_cast<u16>(d.index_16[index])
                                                       : d.index_8[index])
                                        : (index + d.vertex_offset);
        bool hit = false;
        if (d.is_indexed) {
            for (u32 i = 0; i < VERTEX_CACHE_SIZE; ++i) {
                if (vertex_cache_valid[i] && vertex == vertex_cache_ids[i]) {
                    slot_of[index] = cache_slot[i];
                    hit = true;
                    break;
                }
            }
        }
        if (hit)
            continue;
        slot_of[index] = static_cast<u32>(work.size());
        if (d.is_indexed) {
            cache_slot[vertex_cache_pos] = static_cast<u32>(work.size());
            vertex_cache_valid[vertex_cache_pos] = true;
            vertex_cache_ids[vertex_cache_pos] = static_cast<u16>(vertex);
            vertex_cache_pos = (vertex_cache_pos + 1) % VERTEX_CACHE_SIZE;
        }
        work.push_back({index, vertex});
    }
}

} // namespace

bool Applies(u32 num_vertices, bool debugging, bool geometry_shader) {
    return VertexWorkers::Count() > 1 && num_vertices >= 64 && !debugging && !geometry_shader;
}

void Run(const Draw& d) {
    {
        const RegCensus::Nested census(RegCensus::kParPlan, d.num_vertices); // Wii U diag regcensus
        PlanWork(d);
        outputs.resize(work.size());
    }
    {
        // (regcensus: words = the vertices shaded, after the vertex cache)
        const RegCensus::Nested census(RegCensus::kParRun, static_cast<u32>(work.size()));
        VertexWorkers::Run(static_cast<u32>(work.size()), [&](u32, u32 begin, u32 end) {
            ShaderUnit unit;
            for (u32 i = begin; i < end; ++i) {
                AttributeBuffer input;
                d.loader.LoadVertex(d.base_address, work[i].index, work[i].vertex, input,
                                    d.input_default_attributes);
                unit.LoadInput(d.vs, input);
                d.engine.Run(d.setup, unit);
                unit.WriteOutput(d.vs, outputs[i]);
            }
        });
    }
    const RegCensus::Nested census(RegCensus::kParSubmit, d.num_vertices); // Wii U diag regcensus
    for (u32 index = 0; index < d.num_vertices; ++index)
        d.geometry_pipeline.SubmitVertex(outputs[slot_of[index]]);
}

} // namespace Pica::ParallelVs
