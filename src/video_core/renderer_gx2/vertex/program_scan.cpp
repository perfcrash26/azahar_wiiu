// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <unordered_map>
#include <nihstro/shader_bytecode.h>
#include "common/logging/log.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/renderer_gx2/vertex/program_scan.h"

namespace GX2::Vertex {

bool UsesAddressRegisters(Pica::ShaderSetup& setup) {
    static std::unordered_map<u64, bool> cache;
    const u64 hash = setup.GetProgramCodeHash();
    if (const auto it = cache.find(hash); it != cache.end())
        return it->second;
    bool uses = false;
    for (const u32 word : setup.GetProgramCode()) {
        const nihstro::Instruction instr{word};
        const auto op = instr.opcode.Value().EffectiveOpCode();
        if (op == nihstro::OpCode::Id::MOVA || op == nihstro::OpCode::Id::LOOP) {
            uses = true;
            break;
        }
    }
    cache.emplace(hash, uses);
    return uses;
}

// In program order (two passes for loops): a temporary is marked when written from such a read or
// a marked temporary, and cleared when written from anything else.
bool UsesNestedIndexing(Pica::ShaderSetup& setup) {
    static std::unordered_map<u64, bool> cache;
    const u64 hash = setup.GetProgramCodeHash();
    if (const auto it = cache.find(hash); it != cache.end())
        return it->second;
    using nihstro::Instruction;
    using nihstro::OpCode;
    using nihstro::RegisterType;
    const auto& code = setup.GetProgramCode();
    const u32 size = std::min<u32>(setup.GetBiggestProgramSize(), static_cast<u32>(code.size()));
    u32 tainted = 0; // temporaries 0-15
    const auto src_tainted = [&](nihstro::SourceRegister src, u32 address_index) {
        if (src.GetRegisterType() == RegisterType::FloatUniform)
            return address_index != 0;
        return src.GetRegisterType() == RegisterType::Temporary &&
               (tainted >> (src.GetIndex() & 15)) & 1;
    };
    bool nested = false;
    for (int pass = 0; pass < 2 && !nested; pass++) {
        for (u32 pc = 0; pc < size; pc++) {
            const Instruction instr{code[pc]};
            const auto info = instr.opcode.Value().GetInfo();
            const auto op = instr.opcode.Value().EffectiveOpCode();
            bool from = false;
            nihstro::DestRegister dest;
            if (info.type == OpCode::Type::Arithmetic) {
                const bool inv = 0 != (info.subtype & OpCode::Info::SrcInversed);
                from = src_tainted(instr.common.GetSrc1(inv), !inv * instr.common.address_register_index) ||
                       ((info.subtype & OpCode::Info::Src2) &&
                        src_tainted(instr.common.GetSrc2(inv), inv * instr.common.address_register_index));
                if (op == OpCode::Id::MOVA) {
                    nested |= from;
                    continue;
                }
                dest = instr.common.dest.Value();
            } else if (info.type == OpCode::Type::MultiplyAdd &&
                       (op == OpCode::Id::MAD || op == OpCode::Id::MADI)) {
                const bool inv = op == OpCode::Id::MADI;
                from = src_tainted(instr.mad.GetSrc1(inv), 0) ||
                       src_tainted(instr.mad.GetSrc2(inv), !inv * instr.mad.address_register_index) ||
                       src_tainted(instr.mad.GetSrc3(inv), inv * instr.mad.address_register_index);
                dest = instr.mad.dest.Value();
            } else {
                continue;
            }
            if (dest.GetRegisterType() == RegisterType::Temporary) {
                const u32 bit = 1u << (dest.GetIndex() & 15);
                tainted = from ? (tainted | bit) : (tainted & ~bit);
            }
        }
    }
    cache.emplace(hash, nested);
    LOG_INFO(Render, "HWNEST prog={:016x} nested indexing {}", hash, nested ? "yes" : "no");
    return nested;
}

} // namespace GX2::Vertex
