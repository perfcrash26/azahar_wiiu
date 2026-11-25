// Copyright 2014-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cmath>
#include <numeric>
#include <boost/circular_buffer.hpp>
#include <boost/container/static_vector.hpp>
#include <nihstro/shader_bytecode.h>
#include <memory>
#include <unordered_map>
#include "common/assert.h"
#include "common/hash.h"
#include "common/wiiu_perf.h"
#include "common/common_types.h"
#include "common/logging/log.h"
#include "common/microprofile.h"
#include "common/vector_math.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/pica/shader_unit.h"
#include "video_core/pica_types.h"
#include "video_core/shader/shader_interpreter.h"

using nihstro::Instruction;
using nihstro::OpCode;
using nihstro::RegisterType;
using nihstro::SourceRegister;
using nihstro::SwizzlePattern;

namespace Pica::Shader {

struct IfStackElement {
    u32 else_address;
    u32 end_address;
};

struct CallStackElement {
    u32 end_address;
    u32 return_address;
};

struct LoopStackElement {
    u32 entry_address;
    u32 end_address;
    u8 loop_downcounter;
    u8 address_increment;
    u8 previous_aL;
};

template <bool Debug>
static void RunInterpreter(const ShaderSetup& setup, ShaderUnit& state,
                           DebugData<Debug>& debug_data, unsigned entry_point) {
    boost::circular_buffer<IfStackElement> if_stack(8);
    boost::circular_buffer<CallStackElement> call_stack(4);
    boost::circular_buffer<LoopStackElement> loop_stack(4);
    u32 program_counter = entry_point;

    const auto do_if = [&](Instruction instr, bool condition) {
        if (condition) {
            if_stack.push_back({
                .else_address = instr.flow_control.dest_offset,
                .end_address = instr.flow_control.dest_offset + instr.flow_control.num_instructions,
            });
        } else {
            program_counter = instr.flow_control.dest_offset - 1;
        }
    };

    const auto do_call = [&](Instruction instr) {
        call_stack.push_back({
            .end_address = instr.flow_control.dest_offset + instr.flow_control.num_instructions,
            .return_address = program_counter + 1,
        });
        program_counter = instr.flow_control.dest_offset - 1;
    };

    const auto do_loop = [&](Instruction instr, const Common::Vec4<u8>& loop_param) {
        const u8 previous_aL = static_cast<u8>(state.address_registers[2]);
        loop_stack.push_back({
            .entry_address = program_counter + 1,
            .end_address = instr.flow_control.dest_offset + 1,
            .loop_downcounter = loop_param.x,
            .address_increment = loop_param.z,
            .previous_aL = previous_aL,
        });
        state.address_registers[2] = loop_param.y;
    };

    auto evaluate_condition = [&state](Instruction::FlowControlType flow_control) {
        using Op = Instruction::FlowControlType::Op;

        bool result_x = flow_control.refx.Value() == state.conditional_code[0];
        bool result_y = flow_control.refy.Value() == state.conditional_code[1];

        switch (flow_control.op) {
        case Op::Or:
            return result_x || result_y;
        case Op::And:
            return result_x && result_y;
        case Op::JustX:
            return result_x;
        case Op::JustY:
            return result_y;
        default:
            UNREACHABLE();
            return false;
        }
    };

    const auto& uniforms = setup.uniforms;
    const auto& swizzle_data = setup.GetSwizzleData();
    const auto& program_code = setup.GetProgramCode();

    // Constants for handling invalid inputs
    static f24 dummy_vec4_float24_zeros[4] = {f24::Zero(), f24::Zero(), f24::Zero(), f24::Zero()};
    static f24 dummy_vec4_float24_ones[4] = {f24::One(), f24::One(), f24::One(), f24::One()};

    u32 iteration = 0;
    bool should_stop = false;
    while (!should_stop) {
        bool is_break = false;
        const u32 old_program_counter = program_counter;

        // Always treat the last instruction of the program code as an
        // end instruction. This fixes some games such as Thunder Blade
        // or After Burner II which have malformed geo shaders without an
        // end instruction crashing the emulator due to the program counter
        // growing uncontrollably.
        // TODO(PabloMK7): Find how real HW reacts to this, most likely the
        // program counter wraps around after reaching the last instruction,
        // but more testing is needed.
        Instruction instr{};
        if (program_counter < MAX_PROGRAM_CODE_LENGTH - 1) {
            instr.hex = program_code[program_counter];
        } else {
            instr.opcode.Assign(OpCode::Id::END);
        }

        const SwizzlePattern swizzle = {swizzle_data[instr.common.operand_desc_id]};

        Record<DebugDataRecord::CUR_INSTR>(debug_data, iteration, program_counter);
        if (iteration > 0)
            Record<DebugDataRecord::NEXT_INSTR>(debug_data, iteration - 1, program_counter);

        debug_data.max_offset = std::max<u32>(debug_data.max_offset, 1 + program_counter);

        auto LookupSourceRegister = [&](const SourceRegister& source_reg,
                                        int address_register_index) -> const f24* {
            int index = source_reg.GetIndex();
            switch (source_reg.GetRegisterType()) {
            case RegisterType::Input:
                return &state.input[index].x;

            case RegisterType::Temporary:
                return &state.temporary[index].x;

            case RegisterType::FloatUniform:
                if (address_register_index != 0) {
                    int offset = state.address_registers[address_register_index - 1];
                    if (offset < std::numeric_limits<s8>::min() ||
                        offset > std::numeric_limits<s8>::max()) [[unlikely]] {
                        offset = 0;
                    }
                    index = (index + offset) & 0x7F;
                    // If the index is above 96, the result is all one.
                    if (index >= 96) [[unlikely]] {
                        return dummy_vec4_float24_ones;
                    }
                }
                return &uniforms.f[index].x;

            default:
                return dummy_vec4_float24_zeros;
            }
        };

        switch (instr.opcode.Value().GetInfo().type) {
        case OpCode::Type::Arithmetic: {
            const bool is_inverted =
                (0 != (instr.opcode.Value().GetInfo().subtype & OpCode::Info::SrcInversed));

            const f24* src1_ =
                LookupSourceRegister(instr.common.GetSrc1(is_inverted),
                                     !is_inverted * instr.common.address_register_index);
            const f24* src2_ =
                LookupSourceRegister(instr.common.GetSrc2(is_inverted),
                                     is_inverted * instr.common.address_register_index);

            const bool negate_src1 = swizzle.negate_src1.Value() != 0;
            const bool negate_src2 = swizzle.negate_src2.Value() != 0;

            f24 src1[4] = {
                src1_[(int)swizzle.src1_selector_0.Value()],
                src1_[(int)swizzle.src1_selector_1.Value()],
                src1_[(int)swizzle.src1_selector_2.Value()],
                src1_[(int)swizzle.src1_selector_3.Value()],
            };
            if (negate_src1) {
                src1[0] = -src1[0];
                src1[1] = -src1[1];
                src1[2] = -src1[2];
                src1[3] = -src1[3];
            }
            f24 src2[4] = {
                src2_[(int)swizzle.src2_selector_0.Value()],
                src2_[(int)swizzle.src2_selector_1.Value()],
                src2_[(int)swizzle.src2_selector_2.Value()],
                src2_[(int)swizzle.src2_selector_3.Value()],
            };
            if (negate_src2) {
                src2[0] = -src2[0];
                src2[1] = -src2[1];
                src2[2] = -src2[2];
                src2[3] = -src2[3];
            }

            f24* dest =
                (instr.common.dest.Value() < 0x10)
                    ? &state.output[state.output_bank][instr.common.dest.Value().GetIndex()][0]
                : (instr.common.dest.Value() < 0x20)
                    ? &state.temporary[instr.common.dest.Value().GetIndex()][0]
                    : dummy_vec4_float24_zeros;

            debug_data.max_opdesc_id =
                std::max<u32>(debug_data.max_opdesc_id, 1 + instr.common.operand_desc_id);

            switch (instr.opcode.Value().EffectiveOpCode()) {
            case OpCode::Id::ADD: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = src1[i] + src2[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::MUL: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = src1[i] * src2[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::FLR:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = f24::FromFloat32(std::floor(src1[i].ToFloat32()));
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;

            case OpCode::Id::MAX:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    // NOTE: Exact form required to match NaN semantics to hardware:
                    //   max(0, NaN) -> NaN
                    //   max(NaN, 0) -> 0
                    dest[i] = (src1[i] > src2[i]) ? src1[i] : src2[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;

            case OpCode::Id::MIN:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    // NOTE: Exact form required to match NaN semantics to hardware:
                    //   min(0, NaN) -> NaN
                    //   min(NaN, 0) -> 0
                    dest[i] = (src1[i] < src2[i]) ? src1[i] : src2[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;

            case OpCode::Id::DP3:
            case OpCode::Id::DP4:
            case OpCode::Id::DPH:
            case OpCode::Id::DPHI: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);

                OpCode::Id opcode = instr.opcode.Value().EffectiveOpCode();
                if (opcode == OpCode::Id::DPH || opcode == OpCode::Id::DPHI)
                    src1[3] = f24::One();

                int num_components = (opcode == OpCode::Id::DP3) ? 3 : 4;
                f24 dot = std::inner_product(src1, src1 + num_components, src2, f24::Zero());

                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = dot;
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            // Reciprocal
            case OpCode::Id::RCP: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                f24 rcp_res = f24::FromFloat32(1.0f / src1[0].ToFloat32());
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = rcp_res;
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            // Reciprocal Square Root
            case OpCode::Id::RSQ: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                f24 rsq_res = f24::FromFloat32(1.0f / std::sqrt(src1[0].ToFloat32()));
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = rsq_res;
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::MOVA: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                for (int i = 0; i < 2; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    // TODO: Figure out how the rounding is done on hardware
                    state.address_registers[i] = static_cast<s32>(src1[i].ToFloat32());
                }
                Record<DebugDataRecord::ADDR_REG_OUT>(debug_data, iteration,
                                                      state.address_registers);
                break;
            }

            case OpCode::Id::MOV: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = src1[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::SGE:
            case OpCode::Id::SGEI:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = (src1[i] >= src2[i]) ? f24::One() : f24::Zero();
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;

            case OpCode::Id::SLT:
            case OpCode::Id::SLTI:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = (src1[i] < src2[i]) ? f24::One() : f24::Zero();
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;

            case OpCode::Id::CMP:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                for (int i = 0; i < 2; ++i) {
                    // TODO: Can you restrict to one compare via dest masking?

                    auto compare_op = instr.common.compare_op;
                    auto op = (i == 0) ? compare_op.x.Value() : compare_op.y.Value();

                    switch (op) {
                    case Instruction::Common::CompareOpType::Equal:
                        state.conditional_code[i] = (src1[i] == src2[i]);
                        break;

                    case Instruction::Common::CompareOpType::NotEqual:
                        state.conditional_code[i] = (src1[i] != src2[i]);
                        break;

                    case Instruction::Common::CompareOpType::LessThan:
                        state.conditional_code[i] = (src1[i] < src2[i]);
                        break;

                    case Instruction::Common::CompareOpType::LessEqual:
                        state.conditional_code[i] = (src1[i] <= src2[i]);
                        break;

                    case Instruction::Common::CompareOpType::GreaterThan:
                        state.conditional_code[i] = (src1[i] > src2[i]);
                        break;

                    case Instruction::Common::CompareOpType::GreaterEqual:
                        state.conditional_code[i] = (src1[i] >= src2[i]);
                        break;

                    default:
                        LOG_ERROR(HW_GPU, "Unknown compare mode {:x}", static_cast<int>(op));
                        break;
                    }
                }
                Record<DebugDataRecord::CMP_RESULT>(debug_data, iteration, state.conditional_code);
                break;

            case OpCode::Id::EX2: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);

                // EX2 only takes first component exp2 and writes it to all dest components
                f24 ex2_res = f24::FromFloat32(std::exp2(src1[0].ToFloat32()));
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = ex2_res;
                }

                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::LG2: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);

                // LG2 only takes the first component log2 and writes it to all dest components
                f24 lg2_res = f24::FromFloat32(std::log2(src1[0].ToFloat32()));
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = lg2_res;
                }

                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            default:
                LOG_ERROR(HW_GPU, "Unhandled arithmetic instruction: 0x{:02x} ({}): 0x{:08x}",
                          (int)instr.opcode.Value().EffectiveOpCode(),
                          instr.opcode.Value().GetInfo().name, instr.hex);
                DEBUG_ASSERT(false);
                break;
            }

            break;
        }

        case OpCode::Type::MultiplyAdd: {
            if ((instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MAD) ||
                (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MADI)) {
                const SwizzlePattern& mad_swizzle = *reinterpret_cast<const SwizzlePattern*>(
                    &swizzle_data[instr.mad.operand_desc_id]);

                bool is_inverted = (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MADI);

                const f24* src1_ = LookupSourceRegister(instr.mad.GetSrc1(is_inverted), 0);
                const f24* src2_ =
                    LookupSourceRegister(instr.mad.GetSrc2(is_inverted),
                                         !is_inverted * instr.mad.address_register_index);
                const f24* src3_ = LookupSourceRegister(
                    instr.mad.GetSrc3(is_inverted), is_inverted * instr.mad.address_register_index);

                const bool negate_src1 = mad_swizzle.negate_src1.Value() != 0;
                const bool negate_src2 = mad_swizzle.negate_src2.Value() != 0;
                const bool negate_src3 = mad_swizzle.negate_src3.Value() != 0;

                f24 src1[4] = {
                    src1_[(int)mad_swizzle.src1_selector_0.Value()],
                    src1_[(int)mad_swizzle.src1_selector_1.Value()],
                    src1_[(int)mad_swizzle.src1_selector_2.Value()],
                    src1_[(int)mad_swizzle.src1_selector_3.Value()],
                };
                if (negate_src1) {
                    src1[0] = -src1[0];
                    src1[1] = -src1[1];
                    src1[2] = -src1[2];
                    src1[3] = -src1[3];
                }
                f24 src2[4] = {
                    src2_[(int)mad_swizzle.src2_selector_0.Value()],
                    src2_[(int)mad_swizzle.src2_selector_1.Value()],
                    src2_[(int)mad_swizzle.src2_selector_2.Value()],
                    src2_[(int)mad_swizzle.src2_selector_3.Value()],
                };
                if (negate_src2) {
                    src2[0] = -src2[0];
                    src2[1] = -src2[1];
                    src2[2] = -src2[2];
                    src2[3] = -src2[3];
                }
                f24 src3[4] = {
                    src3_[(int)mad_swizzle.src3_selector_0.Value()],
                    src3_[(int)mad_swizzle.src3_selector_1.Value()],
                    src3_[(int)mad_swizzle.src3_selector_2.Value()],
                    src3_[(int)mad_swizzle.src3_selector_3.Value()],
                };
                if (negate_src3) {
                    src3[0] = -src3[0];
                    src3[1] = -src3[1];
                    src3[2] = -src3[2];
                    src3[3] = -src3[3];
                }

                f24* dest =
                    (instr.mad.dest.Value() < 0x10)
                        ? &state.output[state.output_bank][instr.mad.dest.Value().GetIndex()][0]
                    : (instr.mad.dest.Value() < 0x20)
                        ? &state.temporary[instr.mad.dest.Value().GetIndex()][0]
                        : dummy_vec4_float24_zeros;

                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::SRC3>(debug_data, iteration, src3);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!mad_swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = src1[i] * src2[i] + src3[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
            } else {
                LOG_ERROR(HW_GPU, "Unhandled multiply-add instruction: 0x{:02x} ({}): 0x{:08x}",
                          (int)instr.opcode.Value().EffectiveOpCode(),
                          instr.opcode.Value().GetInfo().name, instr.hex);
            }
            break;
        }

        default: {
            // Handle each instruction on its own
            switch (instr.opcode.Value()) {
            case OpCode::Id::END:
                should_stop = true;
                break;

            case OpCode::Id::JMPC:
                Record<DebugDataRecord::COND_CMP_IN>(debug_data, iteration, state.conditional_code);
                if (evaluate_condition(instr.flow_control)) {
                    program_counter = instr.flow_control.dest_offset - 1;
                }
                break;

            case OpCode::Id::JMPU:
                Record<DebugDataRecord::COND_BOOL_IN>(
                    debug_data, iteration, uniforms.b[instr.flow_control.bool_uniform_id]);

                if (uniforms.b[instr.flow_control.bool_uniform_id] ==
                    !(instr.flow_control.num_instructions & 1)) {
                    program_counter = instr.flow_control.dest_offset - 1;
                }
                break;

            case OpCode::Id::CALL:
                do_call(instr);
                break;

            case OpCode::Id::CALLU:
                Record<DebugDataRecord::COND_BOOL_IN>(
                    debug_data, iteration, uniforms.b[instr.flow_control.bool_uniform_id]);
                if (uniforms.b[instr.flow_control.bool_uniform_id]) {
                    do_call(instr);
                }
                break;

            case OpCode::Id::CALLC:
                Record<DebugDataRecord::COND_CMP_IN>(debug_data, iteration, state.conditional_code);
                if (evaluate_condition(instr.flow_control)) {
                    do_call(instr);
                }
                break;

            case OpCode::Id::NOP:
                break;

            case OpCode::Id::IFU: {
                Record<DebugDataRecord::COND_BOOL_IN>(
                    debug_data, iteration, uniforms.b[instr.flow_control.bool_uniform_id]);
                const bool cond = uniforms.b[instr.flow_control.bool_uniform_id];
                do_if(instr, cond);
                break;
            }

            case OpCode::Id::IFC: {
                // TODO: Do we need to consider swizzlers here?
                Record<DebugDataRecord::COND_CMP_IN>(debug_data, iteration, state.conditional_code);
                const bool cond = evaluate_condition(instr.flow_control);
                do_if(instr, cond);
                break;
            }

            case OpCode::Id::LOOP: {
                const Common::Vec4<u8>& loop_param = uniforms.i[instr.flow_control.int_uniform_id];
                state.address_registers[2] = loop_param.y;

                Record<DebugDataRecord::LOOP_INT_IN>(debug_data, iteration, loop_param);
                do_loop(instr, loop_param);
                Record<DebugDataRecord::ADDR_REG_OUT>(debug_data, iteration,
                                                      state.address_registers);
                break;
            }

            case OpCode::Id::BREAK: {
                is_break = true;
                Record<DebugDataRecord::ADDR_REG_OUT>(debug_data, iteration,
                                                      state.address_registers);
                break;
            }

            case OpCode::Id::BREAKC: {
                Record<DebugDataRecord::COND_CMP_IN>(debug_data, iteration, state.conditional_code);
                if (evaluate_condition(instr.flow_control)) {
                    is_break = true;
                }
                Record<DebugDataRecord::ADDR_REG_OUT>(debug_data, iteration,
                                                      state.address_registers);
                break;
            }

            case OpCode::Id::EMIT: {
                auto* emitter = state.emitter_ptr;
                ASSERT_MSG(emitter, "execute EMIT on VS");
                emitter->Emit(state.output[state.output_bank]);
                state.output_bank = !state.output_bank;
                break;
            }

            case OpCode::Id::SETEMIT: {
                auto* emitter = state.emitter_ptr;
                ASSERT_MSG(emitter, "execute SETEMIT on VS");
                emitter->emit_state.vertex_id = instr.setemit.vertex_id;
                emitter->emit_state.prim_emit = instr.setemit.prim_emit != 0;
                emitter->emit_state.winding = instr.setemit.winding != 0;
                break;
            }

            default:
                LOG_ERROR(HW_GPU, "Unhandled instruction: 0x{:02x} ({}): 0x{:08x}",
                          (int)instr.opcode.Value().EffectiveOpCode(),
                          instr.opcode.Value().GetInfo().name, instr.hex);
                break;
            }

            break;
        }
        }

        ++program_counter;
        ++iteration;

        // Stacks are checked in the order CALL -> IF -> LOOP. The CALL stack
        // can be popped multiple times per instruction. A JMP at the end of a
        // scope is never taken, this is why we compare against
        // old_program_counter + 1 here.
        u32 next_program_counter = old_program_counter + 1;
        for (u32 i = 0; i < 4; i++) {
            if (call_stack.empty() || call_stack.back().end_address != next_program_counter)
                break;
            // Hardware bug: when popping four CALL scopes at once, the last
            // one doesn't update the program counter
            if (i < 3) {
                program_counter = call_stack.back().return_address;
                next_program_counter = program_counter;
            }
            call_stack.pop_back();
        }

        // The other two stacks can only pop one entry per instruction. They
        // are checked against the original program counter before any CALL
        // scopes were closed and they overwrite any previous program counter
        // updates.
        if (!if_stack.empty() && if_stack.back().else_address == old_program_counter + 1) {
            program_counter = if_stack.back().end_address;
            if_stack.pop_back();
        }

        if (!loop_stack.empty() &&
            (loop_stack.back().end_address == old_program_counter + 1 || is_break)) {
            auto& loop = loop_stack.back();
            state.address_registers[2] += loop.address_increment;
            if (!is_break && loop.loop_downcounter--) {
                program_counter = loop.entry_address;
            } else {
                program_counter = loop.end_address;
                // Only restore previous value if there is a surrounding LOOP scope.
                if (loop_stack.size() > 1)
                    state.address_registers[2] = loop.previous_aL;
                loop_stack.pop_back();
            }
        }
    }
}

// ---- Wii U: the same interpreter on pre-decoded instructions ----
// Each program (keyed by its code and swizzle hashes, like the x64 JIT's cache) is decoded once:
// register kinds and indexes, swizzle selectors, negates and write masks. RunDecoded follows
// RunInterpreter step for step (same f24 operations in the same order, same flow-control and stack
// rules), without nihstro decoding per instruction per vertex or heap-allocated stacks.

bool g_decoded_interpreter = true;

namespace {

enum : u8 { KindArith, KindMad, KindOther };
enum : u8 { SrcInput, SrcTemp, SrcUniform };
enum : u8 { DestOutput, DestTemp, DestDummy };

struct DecodedSrc {
    u8 kind, index, addr, neg;
    u8 sel[4];
};

struct DecodedInstr {
    Instruction instr;
    u8 kind;
    OpCode::Id op; // EffectiveOpCode for arithmetic / MAD
    u8 dest_kind, dest_index;
    u8 mask; // bit i: component i written
    DecodedSrc src[3];
};

DecodedSrc DecodeSrc(const SourceRegister& reg, int addr, bool neg, const SwizzlePattern& sw, int which) {
    DecodedSrc s{};
    const RegisterType type = reg.GetRegisterType();
    s.kind = type == RegisterType::Input ? SrcInput : type == RegisterType::Temporary ? SrcTemp : SrcUniform;
    s.index = static_cast<u8>(reg.GetIndex());
    s.addr = static_cast<u8>(addr);
    s.neg = neg;
    if (which == 0) {
        s.sel[0] = (u8)sw.src1_selector_0.Value(); s.sel[1] = (u8)sw.src1_selector_1.Value();
        s.sel[2] = (u8)sw.src1_selector_2.Value(); s.sel[3] = (u8)sw.src1_selector_3.Value();
    } else if (which == 1) {
        s.sel[0] = (u8)sw.src2_selector_0.Value(); s.sel[1] = (u8)sw.src2_selector_1.Value();
        s.sel[2] = (u8)sw.src2_selector_2.Value(); s.sel[3] = (u8)sw.src2_selector_3.Value();
    } else {
        s.sel[0] = (u8)sw.src3_selector_0.Value(); s.sel[1] = (u8)sw.src3_selector_1.Value();
        s.sel[2] = (u8)sw.src3_selector_2.Value(); s.sel[3] = (u8)sw.src3_selector_3.Value();
    }
    return s;
}

template <typename Dest>
void DecodeDest(DecodedInstr& d, Dest dest, const SwizzlePattern& sw) {
    d.dest_kind = dest.Value() < 0x10 ? DestOutput : dest.Value() < 0x20 ? DestTemp : DestDummy;
    d.dest_index = d.dest_kind == DestDummy ? 0 : static_cast<u8>(dest.Value().GetIndex());
    d.mask = 0;
    for (int i = 0; i < 4; i++)
        d.mask |= sw.DestComponentEnabled(i) ? (1u << i) : 0;
}

DecodedInstr Decode(u32 hex, const SwizzleData& swizzle_data) {
    DecodedInstr d{};
    d.instr.hex = hex;
    const Instruction instr = d.instr;
    switch (instr.opcode.Value().GetInfo().type) {
    case OpCode::Type::Arithmetic: {
        d.kind = KindArith;
        d.op = instr.opcode.Value().EffectiveOpCode();
        const SwizzlePattern sw = {swizzle_data[instr.common.operand_desc_id]};
        const bool inv = 0 != (instr.opcode.Value().GetInfo().subtype & OpCode::Info::SrcInversed);
        d.src[0] = DecodeSrc(instr.common.GetSrc1(inv), !inv * instr.common.address_register_index,
                             sw.negate_src1.Value() != 0, sw, 0);
        d.src[1] = DecodeSrc(instr.common.GetSrc2(inv), inv * instr.common.address_register_index,
                             sw.negate_src2.Value() != 0, sw, 1);
        DecodeDest(d, instr.common.dest, sw);
        break;
    }
    case OpCode::Type::MultiplyAdd: {
        d.op = instr.opcode.Value().EffectiveOpCode();
        if (d.op != OpCode::Id::MAD && d.op != OpCode::Id::MADI) {
            d.kind = KindOther;
            break;
        }
        d.kind = KindMad;
        const SwizzlePattern sw = {swizzle_data[instr.mad.operand_desc_id]};
        const bool inv = d.op == OpCode::Id::MADI;
        d.src[0] = DecodeSrc(instr.mad.GetSrc1(inv), 0, sw.negate_src1.Value() != 0, sw, 0);
        d.src[1] = DecodeSrc(instr.mad.GetSrc2(inv), !inv * instr.mad.address_register_index,
                             sw.negate_src2.Value() != 0, sw, 1);
        d.src[2] = DecodeSrc(instr.mad.GetSrc3(inv), inv * instr.mad.address_register_index,
                             sw.negate_src3.Value() != 0, sw, 2);
        DecodeDest(d, instr.mad.dest, sw);
        break;
    }
    default:
        d.kind = KindOther;
        break;
    }
    return d;
}

// boost::circular_buffer semantics (a push to a full buffer drops the oldest entry), no heap
template <typename T, u32 N>
struct Ring {
    T buf[N];
    u32 start = 0, count = 0;
    bool empty() const {
        return count == 0;
    }
    u32 size() const {
        return count;
    }
    T& back() {
        return buf[(start + count - 1) % N];
    }
    void push_back(const T& v) {
        if (count == N) {
            buf[start] = v;
            start = (start + 1) % N;
        } else {
            buf[(start + count) % N] = v;
            count++;
        }
    }
    void pop_back() {
        count--;
    }
};

} // namespace

struct DecodedProgram {
    std::vector<DecodedInstr> code; // program_code[0, biggest_program_size)
    const SwizzleData* swizzle = nullptr;
};

static void RunDecoded(const ShaderSetup& setup, ShaderUnit& state, const DecodedProgram& program,
                       unsigned entry_point) {
    Ring<IfStackElement, 8> if_stack;
    Ring<CallStackElement, 4> call_stack;
    Ring<LoopStackElement, 4> loop_stack;
    u32 program_counter = entry_point;

    const auto do_if = [&](Instruction instr, bool condition) {
        if (condition) {
            if_stack.push_back({
                .else_address = instr.flow_control.dest_offset,
                .end_address = instr.flow_control.dest_offset + instr.flow_control.num_instructions,
            });
        } else {
            program_counter = instr.flow_control.dest_offset - 1;
        }
    };
    const auto do_call = [&](Instruction instr) {
        call_stack.push_back({
            .end_address = instr.flow_control.dest_offset + instr.flow_control.num_instructions,
            .return_address = program_counter + 1,
        });
        program_counter = instr.flow_control.dest_offset - 1;
    };
    const auto do_loop = [&](Instruction instr, const Common::Vec4<u8>& loop_param) {
        const u8 previous_aL = static_cast<u8>(state.address_registers[2]);
        loop_stack.push_back({
            .entry_address = program_counter + 1,
            .end_address = instr.flow_control.dest_offset + 1,
            .loop_downcounter = loop_param.x,
            .address_increment = loop_param.z,
            .previous_aL = previous_aL,
        });
        state.address_registers[2] = loop_param.y;
    };
    auto evaluate_condition = [&state](Instruction::FlowControlType flow_control) {
        using Op = Instruction::FlowControlType::Op;
        bool result_x = flow_control.refx.Value() == state.conditional_code[0];
        bool result_y = flow_control.refy.Value() == state.conditional_code[1];
        switch (flow_control.op) {
        case Op::Or:
            return result_x || result_y;
        case Op::And:
            return result_x && result_y;
        case Op::JustX:
            return result_x;
        case Op::JustY:
            return result_y;
        default:
            UNREACHABLE();
            return false;
        }
    };

    const auto& uniforms = setup.uniforms;
    const auto& program_code = setup.GetProgramCode();
    static f24 dummy_vec4_float24_zeros[4] = {f24::Zero(), f24::Zero(), f24::Zero(), f24::Zero()};
    static f24 dummy_vec4_float24_ones[4] = {f24::One(), f24::One(), f24::One(), f24::One()};

    const auto lookup = [&](const DecodedSrc& s) -> const f24* {
        switch (s.kind) {
        case SrcInput:
            return &state.input[s.index].x;
        case SrcTemp:
            return &state.temporary[s.index].x;
        default: {
            int index = s.index;
            if (s.addr != 0) {
                int offset = state.address_registers[s.addr - 1];
                if (offset < std::numeric_limits<s8>::min() ||
                    offset > std::numeric_limits<s8>::max()) [[unlikely]] {
                    offset = 0;
                }
                index = (index + offset) & 0x7F;
                if (index >= 96) [[unlikely]] {
                    return dummy_vec4_float24_ones;
                }
            }
            return &uniforms.f[index].x;
        }
        }
    };
    const auto fetch = [&](const DecodedSrc& s, f24* out) {
        const f24* r = lookup(s);
        out[0] = r[s.sel[0]];
        out[1] = r[s.sel[1]];
        out[2] = r[s.sel[2]];
        out[3] = r[s.sel[3]];
        if (s.neg) {
            out[0] = -out[0];
            out[1] = -out[1];
            out[2] = -out[2];
            out[3] = -out[3];
        }
    };
    const auto dest_of = [&](const DecodedInstr& d) -> f24* {
        return d.dest_kind == DestOutput ? &state.output[state.output_bank][d.dest_index][0]
               : d.dest_kind == DestTemp ? &state.temporary[d.dest_index][0]
                                         : dummy_vec4_float24_zeros;
    };

    DecodedInstr scratch; // instructions past the decoded range
    bool should_stop = false;
    while (!should_stop) {
        bool is_break = false;
        const u32 old_program_counter = program_counter;

        const DecodedInstr* dp;
        if (program_counter < program.code.size()) [[likely]] {
            dp = &program.code[program_counter];
        } else {
            scratch = program_counter < MAX_PROGRAM_CODE_LENGTH - 1
                          ? Decode(program_code[program_counter], *program.swizzle)
                          : Decode(0, *program.swizzle);
            if (program_counter >= MAX_PROGRAM_CODE_LENGTH - 1) {
                scratch.instr.hex = 0;
                scratch.instr.opcode.Assign(OpCode::Id::END);
                scratch.kind = KindOther;
            }
            dp = &scratch;
        }
        const DecodedInstr& d = *dp;
        const Instruction instr = d.instr;

        if (d.kind == KindArith) {
            f24 src1[4], src2[4];
            fetch(d.src[0], src1);
            fetch(d.src[1], src2);
            f24* dest = dest_of(d);
            const u32 m = d.mask;
            switch (d.op) {
            case OpCode::Id::ADD:
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = src1[i] + src2[i];
                break;
            case OpCode::Id::MUL:
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = src1[i] * src2[i];
                break;
            case OpCode::Id::FLR:
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = f24::FromFloat32(std::floor(src1[i].ToFloat32()));
                break;
            case OpCode::Id::MAX:
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = (src1[i] > src2[i]) ? src1[i] : src2[i];
                break;
            case OpCode::Id::MIN:
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = (src1[i] < src2[i]) ? src1[i] : src2[i];
                break;
            case OpCode::Id::DP3:
            case OpCode::Id::DP4:
            case OpCode::Id::DPH:
            case OpCode::Id::DPHI: {
                if (d.op == OpCode::Id::DPH || d.op == OpCode::Id::DPHI)
                    src1[3] = f24::One();
                const int num_components = (d.op == OpCode::Id::DP3) ? 3 : 4;
                const f24 dot = std::inner_product(src1, src1 + num_components, src2, f24::Zero());
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = dot;
                break;
            }
            case OpCode::Id::RCP: {
                const f24 rcp_res = f24::FromFloat32(1.0f / src1[0].ToFloat32());
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = rcp_res;
                break;
            }
            case OpCode::Id::RSQ: {
                const f24 rsq_res = f24::FromFloat32(1.0f / std::sqrt(src1[0].ToFloat32()));
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = rsq_res;
                break;
            }
            case OpCode::Id::MOVA:
                for (int i = 0; i < 2; ++i)
                    if (m & (1u << i))
                        state.address_registers[i] = static_cast<s32>(src1[i].ToFloat32());
                break;
            case OpCode::Id::MOV:
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = src1[i];
                break;
            case OpCode::Id::SGE:
            case OpCode::Id::SGEI:
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = (src1[i] >= src2[i]) ? f24::One() : f24::Zero();
                break;
            case OpCode::Id::SLT:
            case OpCode::Id::SLTI:
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = (src1[i] < src2[i]) ? f24::One() : f24::Zero();
                break;
            case OpCode::Id::CMP:
                for (int i = 0; i < 2; ++i) {
                    auto compare_op = instr.common.compare_op;
                    auto op = (i == 0) ? compare_op.x.Value() : compare_op.y.Value();
                    switch (op) {
                    case Instruction::Common::CompareOpType::Equal:
                        state.conditional_code[i] = (src1[i] == src2[i]);
                        break;
                    case Instruction::Common::CompareOpType::NotEqual:
                        state.conditional_code[i] = (src1[i] != src2[i]);
                        break;
                    case Instruction::Common::CompareOpType::LessThan:
                        state.conditional_code[i] = (src1[i] < src2[i]);
                        break;
                    case Instruction::Common::CompareOpType::LessEqual:
                        state.conditional_code[i] = (src1[i] <= src2[i]);
                        break;
                    case Instruction::Common::CompareOpType::GreaterThan:
                        state.conditional_code[i] = (src1[i] > src2[i]);
                        break;
                    case Instruction::Common::CompareOpType::GreaterEqual:
                        state.conditional_code[i] = (src1[i] >= src2[i]);
                        break;
                    default:
                        LOG_ERROR(HW_GPU, "Unknown compare mode {:x}", static_cast<int>(op));
                        break;
                    }
                }
                break;
            case OpCode::Id::EX2: {
                const f24 ex2_res = f24::FromFloat32(std::exp2(src1[0].ToFloat32()));
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = ex2_res;
                break;
            }
            case OpCode::Id::LG2: {
                const f24 lg2_res = f24::FromFloat32(std::log2(src1[0].ToFloat32()));
                for (int i = 0; i < 4; ++i)
                    if (m & (1u << i))
                        dest[i] = lg2_res;
                break;
            }
            default:
                LOG_ERROR(HW_GPU, "Unhandled arithmetic instruction: 0x{:02x} ({}): 0x{:08x}",
                          (int)instr.opcode.Value().EffectiveOpCode(),
                          instr.opcode.Value().GetInfo().name, instr.hex);
                DEBUG_ASSERT(false);
                break;
            }
        } else if (d.kind == KindMad) {
            f24 src1[4], src2[4], src3[4];
            fetch(d.src[0], src1);
            fetch(d.src[1], src2);
            fetch(d.src[2], src3);
            f24* dest = dest_of(d);
            for (int i = 0; i < 4; ++i)
                if (d.mask & (1u << i))
                    dest[i] = src1[i] * src2[i] + src3[i];
        } else if (instr.opcode.Value().GetInfo().type == OpCode::Type::MultiplyAdd) {
            LOG_ERROR(HW_GPU, "Unhandled multiply-add instruction: 0x{:02x} ({}): 0x{:08x}",
                      (int)instr.opcode.Value().EffectiveOpCode(),
                      instr.opcode.Value().GetInfo().name, instr.hex);
        } else {
            switch (instr.opcode.Value()) {
            case OpCode::Id::END:
                should_stop = true;
                break;
            case OpCode::Id::JMPC:
                if (evaluate_condition(instr.flow_control))
                    program_counter = instr.flow_control.dest_offset - 1;
                break;
            case OpCode::Id::JMPU:
                if (uniforms.b[instr.flow_control.bool_uniform_id] ==
                    !(instr.flow_control.num_instructions & 1)) {
                    program_counter = instr.flow_control.dest_offset - 1;
                }
                break;
            case OpCode::Id::CALL:
                do_call(instr);
                break;
            case OpCode::Id::CALLU:
                if (uniforms.b[instr.flow_control.bool_uniform_id])
                    do_call(instr);
                break;
            case OpCode::Id::CALLC:
                if (evaluate_condition(instr.flow_control))
                    do_call(instr);
                break;
            case OpCode::Id::NOP:
                break;
            case OpCode::Id::IFU:
                do_if(instr, uniforms.b[instr.flow_control.bool_uniform_id]);
                break;
            case OpCode::Id::IFC:
                do_if(instr, evaluate_condition(instr.flow_control));
                break;
            case OpCode::Id::LOOP: {
                const Common::Vec4<u8>& loop_param = uniforms.i[instr.flow_control.int_uniform_id];
                state.address_registers[2] = loop_param.y;
                do_loop(instr, loop_param);
                break;
            }
            case OpCode::Id::BREAK:
                is_break = true;
                break;
            case OpCode::Id::BREAKC:
                if (evaluate_condition(instr.flow_control))
                    is_break = true;
                break;
            case OpCode::Id::EMIT: {
                auto* emitter = state.emitter_ptr;
                ASSERT_MSG(emitter, "execute EMIT on VS");
                emitter->Emit(state.output[state.output_bank]);
                state.output_bank = !state.output_bank;
                break;
            }
            case OpCode::Id::SETEMIT: {
                auto* emitter = state.emitter_ptr;
                ASSERT_MSG(emitter, "execute SETEMIT on VS");
                emitter->emit_state.vertex_id = instr.setemit.vertex_id;
                emitter->emit_state.prim_emit = instr.setemit.prim_emit != 0;
                emitter->emit_state.winding = instr.setemit.winding != 0;
                break;
            }
            default:
                LOG_ERROR(HW_GPU, "Unhandled instruction: 0x{:02x} ({}): 0x{:08x}",
                          (int)instr.opcode.Value().EffectiveOpCode(),
                          instr.opcode.Value().GetInfo().name, instr.hex);
                break;
            }
        }

        ++program_counter;

        u32 next_program_counter = old_program_counter + 1;
        for (u32 i = 0; i < 4; i++) {
            if (call_stack.empty() || call_stack.back().end_address != next_program_counter)
                break;
            if (i < 3) {
                program_counter = call_stack.back().return_address;
                next_program_counter = program_counter;
            }
            call_stack.pop_back();
        }
        if (!if_stack.empty() && if_stack.back().else_address == old_program_counter + 1) {
            program_counter = if_stack.back().end_address;
            if_stack.pop_back();
        }
        if (!loop_stack.empty() &&
            (loop_stack.back().end_address == old_program_counter + 1 || is_break)) {
            auto& loop = loop_stack.back();
            state.address_registers[2] += loop.address_increment;
            if (!is_break && loop.loop_downcounter--) {
                program_counter = loop.entry_address;
            } else {
                program_counter = loop.end_address;
                if (loop_stack.size() > 1)
                    state.address_registers[2] = loop.previous_aL;
                loop_stack.pop_back();
            }
        }
    }
}

InterpreterEngine::InterpreterEngine() = default;
InterpreterEngine::~InterpreterEngine() = default;

void InterpreterEngine::SetupBatch(ShaderSetup& setup, unsigned int entry_point) {
    ASSERT(entry_point < MAX_PROGRAM_CODE_LENGTH);
    setup.DoProgramCodeFixup();
    setup.entry_point = entry_point;
    if (!g_decoded_interpreter) {
        setup.cached_shader = nullptr;
        return;
    }
    const u64 key = Common::HashCombine(setup.GetProgramCodeHash(), setup.GetSwizzleDataHash());
    auto it = decoded.find(key);
    if (it == decoded.end()) {
        // Never freed: the vertex and geometry setups share this engine and keep pointers
        // (a program is ~50 bytes per instruction; games have tens to hundreds of programs)
        if (decoded.size() == 1024)
            LOG_WARNING(HW_GPU, "Decoded shader cache: {} programs", decoded.size());
        auto program = std::make_unique<DecodedProgram>();
        const u32 size = std::min<u32>(setup.GetBiggestProgramSize(), MAX_PROGRAM_CODE_LENGTH - 1);
        program->code.reserve(size);
        for (u32 pc = 0; pc < size; pc++)
            program->code.push_back(Decode(setup.GetProgramCode()[pc], setup.GetSwizzleData()));
        it = decoded.emplace(key, std::move(program)).first;
    }
    it->second->swizzle = &setup.GetSwizzleData();
    setup.cached_shader = it->second.get();
}

MICROPROFILE_DEFINE(GPU_Shader, "GPU", "Shader", MP_RGB(50, 50, 240));

void InterpreterEngine::Run(const ShaderSetup& setup, ShaderUnit& state) const {
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::VertexShader);

    MICROPROFILE_SCOPE(GPU_Shader);

    if (setup.cached_shader) [[likely]] {
        RunDecoded(setup, state, *static_cast<const DecodedProgram*>(setup.cached_shader),
                   setup.entry_point);
        return;
    }
    DebugData<false> dummy_debug_data;
    RunInterpreter(setup, state, dummy_debug_data, setup.entry_point);
}

DebugData<true> InterpreterEngine::ProduceDebugInfo(const ShaderSetup& setup,
                                                    const AttributeBuffer& input,
                                                    const ShaderRegs& config) const {
    ShaderUnit state;
    DebugData<true> debug_data;

    // Setup input register table
    state.input.fill(Common::Vec4<f24>::AssignToAll(f24::Zero()));
    state.LoadInput(config, input);
    RunInterpreter(setup, state, debug_data, setup.entry_point);
    return debug_data;
}

} // namespace Pica::Shader
