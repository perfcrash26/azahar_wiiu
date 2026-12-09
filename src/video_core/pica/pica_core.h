// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once
#include <deque>

#include <bit>
#include <vector>
#include "common/common_types.h"
#include "common/swap.h"
#include "core/hle/service/gsp/gsp_interrupt.h"
#include <array>
#include <utility>
#include "video_core/pica/dirty_regs.h"
#include "video_core/pica/geometry_pipeline.h"
#include "video_core/pica/packed_attribute.h"
#include "video_core/pica/primitive_assembly.h"
#include "video_core/pica/regs_external.h"
#include "video_core/pica/regs_internal.h"
#include "video_core/pica/regs_lcd.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/pica/shader_unit.h"

namespace Memory {
class MemorySystem;
}

namespace VideoCore {
class RasterizerInterface;
}

namespace Pica {

/// listrep=1 (gate 2): repeated command lists and their GPU-thread time
void SetListRep(bool on);

// Debug (GX2 HWVS line): draws the PICA side kept off the hardware vertex path, and their vertices
extern u64 not_accelerated, not_accelerated_vertices;

class DebugContext;
class ShaderEngine;

/// predictirq check: the GPU thread's PicaCore counts behind its last P3D (written there only)
inline u64 g_last_irq_counts = 0;

class DelayGenerator {
private:
    // A GPU is a very complex system, the timings resulting from
    // a 3D draw depend on many factors, including triangle counts,
    // texture sizes and format, shader complexity, cache
    // and memory layout, etc. At this point in time, we don't
    // have enough information nor implemented hw emulation
    // capabilities to achieve a proper timing estimate.
    //
    // Instead, we will try to measure how complex a scene is based
    // on the amount of geometry that is drawn, the amount of GPU
    // commands and the shader complexity. We will ignore all
    // the other factors for now.

    // Using Mario Kart 7 as the reference, it is understood that on
    // average the console can handle around 20k triangles per frame.
    // This game uses standard GPU features, with no fancy stuff,
    // so we can consider it an average. To prevent hurting performance,
    // we will also assume the GPU is twice as powerful. Afterall we only
    // want timing accuracy to fix bugs at this point.
    // This average already takes into account shader complexity averages.
    static constexpr float nanoseconds_per_triangle = 800.f / 2;

    // Of the total amount of submitted triangles, many of them will be culled.
    // This heavily depends on the specific scene, so we will assume 35% of the
    // triangles being culled. Furthermore, the culled triangles will take way less
    // processing time as they will skip most of the pipeline processing, so we
    // can assume that a culled triangle will only take about 20% of the time.
    static constexpr float culled_triangle_threshold = 0.35f; // 35%
    static constexpr float culled_triangle_time_cost = 0.20f; // 20%

    // We will assume that each command will take around 6 cycles @ 268MHz
    // There are no real measurements to support this claim, but it sounds
    // reasonable. TODO: Measure on real HW.
    static constexpr float nanoseconds_per_command = 22.4f;

public:
    inline void AddCommands(size_t commands) {
        command_count += commands;
    }

    inline void AddVertices(size_t vertices, PipelineRegs::TriangleTopology topology) {
        size_t triangles{};
        if (topology == PipelineRegs::TriangleTopology::Fan ||
            topology == PipelineRegs::TriangleTopology::Strip) {
            triangles = (vertices >= 3) ? (vertices - 2) : 1;
        } else {
            // Geometry shaders produce more vertices per given vertex,
            // but they are not that relevant for timing emulation.
            triangles = vertices / 3;
        }

        triangle_count += triangles;
    }

    /// predictirq check: commands << 32 | triangles behind this generator's last delay
    u64 last_counts = 0;

    u64 CalculateAndResetDelay() {
        last_counts = (static_cast<u64>(command_count) << 32) | static_cast<u32>(triangle_count);
        float result = command_count * nanoseconds_per_command;

        result += (1.f - culled_triangle_threshold) * triangle_count * nanoseconds_per_triangle;
        result += culled_triangle_threshold * triangle_count *
                  (nanoseconds_per_triangle * culled_triangle_time_cost);

        triangle_count = 0;
        command_count = 0;

        return static_cast<u64>(result);
    }

private:
    size_t triangle_count{};
    size_t command_count{};

    friend class boost::serialization::access;
    template <class Archive>
    void serialize(Archive& ar, const u32 file_version) {
        ar & triangle_count;
        ar & command_count;
    }
};

class PicaCore {
public:
    explicit PicaCore(Memory::MemorySystem& memory, std::shared_ptr<DebugContext> debug_context_);
    ~PicaCore();

    /// Wii U frameskip (P5): the renderer sets this for a frame that won't be shown. Its draws
    /// still count for GPU timing but run no vertex shader and reach no rasterizer.
    bool skip_draws = false;
    /// The game frame most recently swapped to the top screen was skipped (show the last drawn one)
    bool shown_frame_skipped = false;
    /// Draw 1 of every frameskip + 1 game frames (0 = all); counted at top-screen buffer swaps
    u32 frameskip = 0;
    u32 game_frames = 0;
    /// Battery fast-forward (ffwd=N): no draws at all (set at frame boundaries, in command order)
    bool ffwd = false;

    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    /// D6 (battery key d6=1): this instance only decodes command lists (on the decode thread):
    /// draws and the special register writes go to the draw thread's instance as packets
    /// (GpuThread::D6*), with the register words changed since the last packet (dirty_regs)
    bool d6_decode = false;
    /// D6, the draw thread's instance: applies a packet
    void D6ApplyReg(u32 id, u32 value) {
        const u32 old = regs.internal.reg_array[id];
        regs.internal.reg_array[id] = value;
        if (value != old && InFsMemo(id))
            fs_memo_dirty = true;
        dirty_regs.Set(id);
    }
    void D6RunSpecial(u32 id, u32 value) {
        bool stop = false;
        HandleSpecialReg(id, value, stop);
    }
    void D6RunSpecialBatch(u32 id, const u32* values, u32 count) {
        HandleSpecialRegBatch(id, values, count);
    }
    void D6RunDraw(bool is_indexed) {
        DrawArrays(is_indexed);
    }
    /// D6 stage 2: float uniforms and the lighting LUTs are written on the decode instance only;
    /// their effects (the changed values) reach the draw thread's instance as packets
    static constexpr bool D6Effect(u32 id) {
        return (id >= PICA_REG_INDEX(vs.uniform_setup.set_value[0]) &&
                id <= PICA_REG_INDEX(vs.uniform_setup.set_value[7])) ||
               (id >= PICA_REG_INDEX(gs.uniform_setup.set_value[0]) &&
                id <= PICA_REG_INDEX(gs.uniform_setup.set_value[7])) ||
               (id >= PICA_REG_INDEX(lighting.lut_data[0]) &&
                id <= PICA_REG_INDEX(lighting.lut_data[7]));
    }
    /// decode instance: GS uniforms copied from VS ones (no dirty flags in the original path)
    std::array<u64, 2> d6_gs_mirror{};
    /// which: 0 VS (sets f_dirty / uniforms_dirty), 1 GS written, 2 GS mirrored (value only)
    void D6ApplyUniform(u32 which, u32 index, const void* value);
    void D6ApplyLut(u32 table, const u32* words);

    void SetInterruptHandler(Service::GSP::InterruptHandler& signal_interrupt);

    void ProcessCmdList(PAddr list, u32 size, bool ignore_list);

private:
    void InitializeRegs();

    void HandleSpecialRegBatch(u32 id, const u32* values, u32 count);

    void HandleSpecialReg(u32 id, u32 value, bool& stop_requested);

    void WriteInternalRegBatch(u32 id, const u32* values, u32 count, u32 mask,
                               bool& stop_requested);

    void WriteInternalRegSequential(u32 id, const u32* __restrict values, u32 count, u32 mask,
                                    bool& stop_requested);

    void WriteInternalReg(u32 id, u32 value, u32 mask, bool& stop_requested);

    void SubmitImmediate(u32 data);

    void DrawImmediate();

    void DrawArrays(bool is_indexed);

    void LoadVertices(bool is_indexed);

public:
    union Regs {
        static constexpr std::size_t NUM_REGS = 0x732;

        struct {
            u32 hardware_id;
            INSERT_PADDING_WORDS(0x3);
            MemoryFillConfig memory_fill_config[2];
            u32 vram_bank_control;
            u32 gpu_busy;
            INSERT_PADDING_WORDS(0x22);
            u32 backlight_control;
            INSERT_PADDING_WORDS(0xCF);
            FramebufferConfig framebuffer_config[2];
            INSERT_PADDING_WORDS(0x180);
            DisplayTransferConfig display_transfer_config;
            INSERT_PADDING_WORDS(0xF5);
            RegsInternal internal;
        };
        std::array<u32, NUM_REGS> reg_array;
    };
    static_assert(sizeof(Regs) == Regs::NUM_REGS * sizeof(u32));

    struct CommandList {
        PAddr addr;
        const u32* head;
        u32 current_index;
        u32 length;
        std::vector<u32> swapped;

        void Reset(PAddr addr, const u8* head, u32 size) {
            this->addr = addr;
            this->head = reinterpret_cast<const u32*>(head);
            this->length = size / sizeof(u32);
            current_index = 0;
            if constexpr (std::endian::native == std::endian::big) {
                // Command lists are little-endian guest memory; process a byteswapped copy
                swapped.resize(length);
                for (u32 i = 0; i < length; i++) {
                    swapped[i] = Common::swap32(this->head[i]);
                }
                this->head = swapped.data();
            }
        }

    private:
        friend class boost::serialization::access;
        template <class Archive>
        void serialize(Archive& ar, const u32 file_version);
    };

    struct ImmediateModeState {
        AttributeBuffer input_vertex{};
        u32 current_attribute{};
        bool reset_geometry_pipeline{true};
        PackedAttribute queue;

        void Reset() {
            current_attribute = 0;
            reset_geometry_pipeline = true;
            queue.Reset();
        }

    private:
        friend class boost::serialization::access;
        template <class Archive>
        void serialize(Archive& ar, const u32 file_version) {
            ar & input_vertex;
            ar & current_attribute;
            ar & reset_geometry_pipeline;
            ar & queue;
        }
    };

    struct ProcTex {
        static constexpr u8 TableAllDirty = 0xFF;

        union ValueEntry {
            u32 raw;

            // LUT value, encoded as 12-bit fixed point, with 12 fraction bits
            BitField<0, 12, u32> value; // 0.0.12 fixed point

            // Difference between two entry values. Used for efficient interpolation.
            // 0.0.12 fixed point with two's complement. The range is [-0.5, 0.5).
            // Note: the type of this is different from the one of lighting LUT
            BitField<12, 12, s32> difference;

            f32 ToFloat() const {
                return static_cast<f32>(value) / 4095.f;
            }

            f32 DiffToFloat() const {
                return static_cast<f32>(difference) / 4095.f;
            }
        };

        union ColorEntry {
            u32 raw;
            BitField<0, 8, u32> r;
            BitField<8, 8, u32> g;
            BitField<16, 8, u32> b;
            BitField<24, 8, u32> a;

            Common::Vec4<u8> ToVector() const {
                return {static_cast<u8>(r), static_cast<u8>(g), static_cast<u8>(b),
                        static_cast<u8>(a)};
            }
        };

        union ColorDifferenceEntry {
            u32 raw;
            BitField<0, 8, s32> r; // half of the difference between two ColorEntry
            BitField<8, 8, s32> g;
            BitField<16, 8, s32> b;
            BitField<24, 8, s32> a;

            Common::Vec4<s32> ToVector() const {
                return Common::Vec4<s32>{r, g, b, a} * 2;
            }
        };

        std::array<ValueEntry, 128> noise_table;
        std::array<ValueEntry, 128> color_map_table;
        std::array<ValueEntry, 128> alpha_map_table;
        std::array<ColorEntry, 256> color_table;
        std::array<ColorDifferenceEntry, 256> color_diff_table;
        union {
            u8 table_dirty = TableAllDirty;
            BitField<0, 1, u8> noise_lut_dirty;
            BitField<2, 1, u8> color_map_dirty;
            BitField<3, 1, u8> alpha_map_dirty;
            BitField<4, 1, u8> lut_dirty;
            BitField<5, 1, u8> diff_lut_dirty;
        };

    private:
        friend class boost::serialization::access;
        template <class Archive>
        void serialize(Archive& ar, const u32 file_version) {
            ar& boost::serialization::make_binary_object(this, sizeof(ProcTex));
            if (Archive::is_loading::value) {
                table_dirty = TableAllDirty;
            }
        }
    };

    struct Lighting {
        static constexpr u32 LutAllDirty = 0xFFFFFF;

        union LutEntry {
            // Used for raw access
            u32 raw;

            // LUT value, encoded as 12-bit fixed point, with 12 fraction bits
            BitField<0, 12, u32> value; // 0.0.12 fixed point

            // Used for efficient interpolation.
            BitField<12, 11, u32> difference; // 0.0.11 fixed point
            BitField<23, 1, u32> neg_difference;

            f32 ToFloat() const {
                return static_cast<f32>(value) / 4095.f;
            }

            f32 DiffToFloat() const {
                const f32 diff = static_cast<f32>(difference) / 2047.f;
                return neg_difference ? -diff : diff;
            }

            template <class Archive>
            void serialize(Archive& ar, const u32 file_version) {
                ar & raw;
            }
        };

        std::array<std::array<LutEntry, 256>, 24> luts;
        u32 lut_dirty = LutAllDirty;

    private:
        friend class boost::serialization::access;
        template <class Archive>
        void serialize(Archive& ar, const u32 file_version) {
            ar& boost::serialization::make_binary_object(this, sizeof(Lighting));
            if (Archive::is_loading::value) {
                lut_dirty = LutAllDirty;
            }
        }
    };

    struct Fog {
        union LutEntry {
            // Used for raw access
            u32 raw;

            BitField<0, 13, s32> difference; // 1.1.11 fixed point
            BitField<13, 11, u32> value;     // 0.0.11 fixed point

            f32 ToFloat() const {
                return static_cast<f32>(value) / 2047.0f;
            }

            f32 DiffToFloat() const {
                return static_cast<f32>(difference) / 2047.0f;
            }
        };

        std::array<LutEntry, 128> lut;
        bool lut_dirty = true;

    private:
        friend class boost::serialization::access;
        template <class Archive>
        void serialize(Archive& ar, const u32 file_version) {
            ar& boost::serialization::make_binary_object(this, sizeof(Fog));
            if (Archive::is_loading::value) {
                lut_dirty = true;
            }
        }
    };

    RegsLcd regs_lcd{};
    Regs regs{};
    DirtyRegs dirty_regs{};
    /// pipedirty (GX2 pipeline memo): set when a write changes a register the fragment config reads
    /// (0x40-0x1FF without the LUT index/data ports), or the register file is reset
    bool fs_memo_dirty = true;
    /// The registers FSConfig reads, as [lo, hi) ranges: 0x40-0x1FF without the LUT index/data
    /// ports (proctex 0xAF-0xB7, fog 0xE6-0xEF, lighting 0x1C5-0x1CF) and without the texture
    /// units' border colour, size, LOD, address, cube addresses and format (0x81-0x82, 0x84-0x8A,
    /// 0x8E, 0x91-0x92, 0x94-0x96, 0x99-0x9A, 0x9C-0x9E): FSConfig reads only their config words
    static constexpr std::pair<u32, u32> FsMemoRanges[] = {
        {0x40, 0x81}, {0x83, 0x84}, {0x8B, 0x8E}, {0x8F, 0x91}, {0x93, 0x94}, {0x97, 0x99},
        {0x9B, 0x9C}, {0x9F, 0xAF}, {0xB8, 0xE6}, {0xF0, 0x1C5}, {0x1D0, 0x200}};
    static constexpr std::array<bool, 0x200> FsMemoTable = [] {
        std::array<bool, 0x200> t{};
        for (const auto& [lo, hi] : FsMemoRanges)
            for (u32 r = lo; r < hi; r++)
                t[r] = true;
        return t;
    }();
    static constexpr bool InFsMemo(u32 r) {
        return r < 0x200 && FsMemoTable[r];
    }
    GeometryShaderUnit gs_unit;
    ShaderSetup vs_setup;
    ShaderSetup gs_setup;
    ProcTex proctex{};
    Lighting lighting{};
    Fog fog{};
    AttributeBuffer input_default_attributes{};
    ImmediateModeState immediate{};

    DelayGenerator delay_generator{};
    /// predictirq: the command list as the emulation thread read it when it was queued (host byte
    /// order), used instead of guest memory the game may have rewritten since
    std::vector<u32> preloaded;
    PAddr preloaded_addr = 0;
    /// predictirq: the lists it jumps to, in jump order, as read when it was queued
    std::deque<std::pair<PAddr, std::vector<u32>>> preloaded_sub;

private:
    friend class boost::serialization::access;
    template <class Archive>
    void serialize(Archive& ar, const u32 file_version) {
        ar & regs_lcd;
        ar & regs.reg_array;
        ar & gs_unit;
        ar & vs_setup;
        ar & gs_setup;
        ar & proctex;
        ar & lighting;
        ar & fog;
        ar & input_default_attributes;
        ar & immediate;
        ar & delay_generator;
        ar & geometry_pipeline;
        ar & primitive_assembler;
        ar & cmd_list;
        if (Archive::is_loading::value) {
            dirty_regs.SetAllDirty();
            fs_memo_dirty = true;
        }
    }

public:
    struct RenderPropertiesGuess {
        u32 vp_height;
        PAddr paddr;
        bool vp_heigh_found = false;
        bool paddr_found = false;
    };

    RenderPropertiesGuess GuessCmdRenderProperties(PAddr list, u32 size);

private:
    Memory::MemorySystem& memory;
    VideoCore::RasterizerInterface* rasterizer;
    std::shared_ptr<DebugContext> debug_context;
    Service::GSP::InterruptHandler signal_interrupt;
    GeometryPipeline geometry_pipeline;
    PrimitiveAssembler primitive_assembler;
    CommandList cmd_list;
    std::unique_ptr<ShaderEngine> shader_engine;
};

#define GPU_REG_INDEX(field_name) (offsetof(Pica::PicaCore::Regs, field_name) / sizeof(u32))

/// D0f (d0=1, 2026-11-29, GPU thread only): command lists (top-level and jumped-to sub-lists) whose
/// words equal a list executed in the previous presented frame, and the draws inside them (and of
/// those, draws whose vertex + index data the CPU did not write: replay candidates)
struct D0fTotals {
    u64 frames = 0, lists = 0, lists_rep = 0, words = 0, words_rep = 0;
    u64 draws = 0, draws_rep = 0, draws_rep_static = 0;
};
extern D0fTotals d0f;
extern bool d0f_draw_static; ///< set by the hardware draw path for the draw just made
void D0fListBegin(const u32* words, u32 count);
void D0fDraw();
void D0fFrame();
void D0fReset();

} // namespace Pica
