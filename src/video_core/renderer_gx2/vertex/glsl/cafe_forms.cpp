// Copyright Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <nihstro/shader_bytecode.h>
#include "video_core/renderer_gx2/vertex/glsl/cafe_forms.h"

namespace GX2::Vertex::Glsl {

using nihstro::Instruction;
using nihstro::OpCode;

CafeForms g_forms;

bool FlatLabels(const Pica::ProgramCode& code, u32 begin, u32 end, const std::set<u32>& labels,
                std::set<u32>& out) {
    std::set<u32> top_level;
    std::set<u32> starts{begin};
    for (u32 offset = begin; offset < end;) {
        top_level.insert(offset);
        const Instruction instr = {code[offset]};
        switch (instr.opcode.Value()) {
        case OpCode::Id::JMPC:
        case OpCode::Id::JMPU: {
            const u32 dest = instr.flow_control.dest_offset;
            if (dest <= offset || dest > end)
                return false;
            starts.insert(offset + 1);
            ++offset;
            break;
        }
        case OpCode::Id::IFU:
        case OpCode::Id::IFC:
            offset = instr.flow_control.dest_offset + instr.flow_control.num_instructions;
            break;
        case OpCode::Id::LOOP:
            offset = instr.flow_control.dest_offset + 1;
            break;
        default:
            ++offset;
            break;
        }
    }
    for (u32 label : labels) {
        if (label != end && !top_level.contains(label))
            return false;
        starts.insert(label);
    }
    for (u32 start : starts) {
        if (start != end && !top_level.contains(start))
            return false;
    }
    out = std::move(starts);
    return true;
}

bool StraightLine(const Pica::ProgramCode& code, u32 begin, u32 end, u32& ops, u32 depth) {
    if (depth > 8) {
        return false;
    }
    for (u32 offset = begin; offset < end;) {
        if (offset >= code.size()) {
            return false;
        }
        const Instruction instr = {code[offset]};
        const auto type = instr.opcode.Value().GetInfo().type;
        if (type == OpCode::Type::Arithmetic || type == OpCode::Type::MultiplyAdd) {
            ++offset;
            ++ops;
            continue;
        }
        switch (instr.opcode.Value()) {
        case OpCode::Id::NOP:
            ++offset;
            break;
        case OpCode::Id::IFC:
        case OpCode::Id::IFU: {
            const u32 else_offset = instr.flow_control.dest_offset;
            const u32 endif_offset = else_offset + instr.flow_control.num_instructions;
            if (else_offset <= offset || endif_offset > end || endif_offset < else_offset ||
                !StraightLine(code, offset + 1, else_offset, ops, depth + 1) ||
                !StraightLine(code, else_offset, endif_offset, ops, depth + 1)) {
                return false;
            }
            offset = endif_offset;
            break;
        }
        case OpCode::Id::CALL:
        case OpCode::Id::CALLC:
        case OpCode::Id::CALLU: {
            const u32 dest = instr.flow_control.dest_offset;
            if (!StraightLine(code, dest, dest + instr.flow_control.num_instructions, ops,
                              depth + 1)) {
                return false;
            }
            ++offset;
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

std::span<const char* const> NoFmaHelpers() {
    static constexpr const char* lines[] = {
        "float nf_dp4(vec4 a, vec4 b) {",
        "    precise float s = a.x * b.x;",
        "    s = s + a.y * b.y;",
        "    s = s + a.z * b.z;",
        "    s = s + a.w * b.w;",
        "    return s;",
        "}",
        "float nf_dp3(vec4 a, vec4 b) {",
        "    precise float s = a.x * b.x;",
        "    s = s + a.y * b.y;",
        "    s = s + a.z * b.z;",
        "    return s;",
        "}",
        "vec4 nf_mul(vec4 a, vec4 b) {",
        "    precise vec4 p = a * b;",
        "    return p;",
        "}",
        "vec4 nf_mad(vec4 a, vec4 b, vec4 c) {",
        "    precise vec4 p = a * b;",
        "    precise vec4 s = p + c;",
        "    return s;",
        "}\n",
    };
    return lines;
}

} // namespace GX2::Vertex::Glsl
