// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// D6 (battery key d6=1): the PicaCore side of the decode / draw thread split. The decode instance
// forwards draws and special register writes to the draw thread's instance as packets
// (GpuThread::D6*), which applies them here.

#include <cstring>
#include "video_core/pica/pica_core.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"

namespace Pica {

namespace {

/// D6 stage 2: float uniforms and the lighting LUTs are written on the decode instance only;
/// their effects (the changed values) reach the draw thread's instance as packets
constexpr bool D6Effect(u32 id) {
    return (id >= PICA_REG_INDEX(vs.uniform_setup.set_value[0]) &&
            id <= PICA_REG_INDEX(vs.uniform_setup.set_value[7])) ||
           (id >= PICA_REG_INDEX(gs.uniform_setup.set_value[0]) &&
            id <= PICA_REG_INDEX(gs.uniform_setup.set_value[7])) ||
           (id >= PICA_REG_INDEX(lighting.lut_data[0]) &&
            id <= PICA_REG_INDEX(lighting.lut_data[7]));
}

} // namespace

// ---- decode instance ----

bool PicaCore::D6ForwardBatch(u32 id, const u32* values, u32 count) {
    if (D6Effect(id)) {
        dirty_regs.Set(PICA_REG_INDEX(vs.uniform_setup));
        dirty_regs.Set(PICA_REG_INDEX(gs.uniform_setup));
        dirty_regs.Set(PICA_REG_INDEX(lighting.lut_config));
        return false;
    }
    VideoCore::GpuThread::D6SpecialBatch(*this, id, values, count);
    // immediate-mode vertices: the draw thread's instance only
    return id == PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[0]) ||
           id == PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[1]) ||
           id == PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[2]);
}

void PicaCore::D6Forward(u32 id, u32 value) {
    if (D6Effect(id)) {
        // their index registers advance in the handlers: send them as words
        dirty_regs.Set(PICA_REG_INDEX(vs.uniform_setup));
        dirty_regs.Set(PICA_REG_INDEX(gs.uniform_setup));
        dirty_regs.Set(PICA_REG_INDEX(lighting.lut_config));
        return;
    }
    // everything but IRQ requests, command-buffer jumps and draws also runs on the draw
    // thread's instance, from the same register state (sent first)
    if (id != PICA_REG_INDEX(irq_request) &&
        id != PICA_REG_INDEX(pipeline.command_buffer.trigger[0]) &&
        id != PICA_REG_INDEX(pipeline.command_buffer.trigger[1]) &&
        id != PICA_REG_INDEX(pipeline.trigger_draw) &&
        id != PICA_REG_INDEX(pipeline.trigger_draw_indexed))
        VideoCore::GpuThread::D6Special(*this, id, value);
}

void PicaCore::D6Draw(bool is_indexed) {
    // the draw runs on the draw thread; its vertices count here (P3D delay)
    delay_generator.AddVertices(regs.internal.pipeline.num_vertices,
                                regs.internal.pipeline.triangle_topology);
    VideoCore::GpuThread::D6Draw(*this, is_indexed);
}

// ---- draw thread's instance ----

void PicaCore::D6RunSpecial(u32 id, u32 value) {
    bool stop = false;
    HandleSpecialReg(id, value, stop);
}

void PicaCore::D6RunSpecialBatch(u32 id, const u32* values, u32 count) {
    HandleSpecialRegBatch(id, values, count);
}

void PicaCore::D6RunDraw(bool is_indexed) {
    DrawArrays(is_indexed);
}

// which: 0 VS (sets f_dirty / uniforms_dirty), 1 GS written, 2 GS mirrored (value only)
void PicaCore::D6ApplyUniform(u32 which, u32 index, const void* value) {
    auto& setup = which == 0 ? vs_setup : gs_setup;
    std::memcpy(&setup.uniforms.f[index], value, sizeof(setup.uniforms.f[index]));
    if (which < 2) {
        setup.uniforms_dirty = true;
        setup.f_dirty[index >> 6] |= u64{1} << (index & 63);
    }
}

void PicaCore::D6ApplyLut(u32 table, const u32* words) {
    for (u32 i = 0; i < lighting.luts[table].size(); i++)
        lighting.luts[table][i].raw = words[i];
    lighting.lut_dirty |= 1u << table;
}

} // namespace Pica
