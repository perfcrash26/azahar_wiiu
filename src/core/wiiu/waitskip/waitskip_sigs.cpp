// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// waitskip signatures: the uMovie player-thread busy-wait loops, from the games' own code (census .code
// images, disassembled). BL offsets masked, everything else exact (field offsets,
// intra-loop branches, the compiled-out nops). Hook = the loop head (the back edge's target).

#include <iterator>
#include "core/wiiu/waitskip/waitskip_rule.h"

namespace AzaharWiiU::WaitSkip {

namespace {

constexpr std::uint32_t X = 0xFFFFFFFFu; // exact
constexpr std::uint32_t BL = 0xFF000000u; // BL, any target

// A: FE Echoes 0x2047c8 (thread 18, 5,565 iterations per frame, ~600 instructions each):
//   push {r4,lr}; mov r4,r0
//   L: add r0,r4,#32; bl <event wait>; ldrb r0,[r4,#16]; cmp r0,#1; beq out
//      mov r0,r4; bl <player Update>; nop; nop; b L
//   out: pop {r4,pc}
constexpr SigWord kLoopA[] = {
    {0xE92D4010, X}, {0xE1A04000, X}, {0xE2840020, X}, {0xEB000000, BL}, {0xE5D40010, X},
    {0xE3500001, X}, {0x0A000004, X}, {0xE1A00004, X}, {0xEB000000, BL},
    {0xE320F000, X}, {0xE320F000, X}, {0xEAFFFFF5, X}, {0xE8BD8010, X},
};

// B: MH Generations 0x958898 (thread 21, ~23k iterations per frame):
//   push {r4-r8,lr}; mov r4,r0; mov r7,r1; ldrb r0,[r0,#126]; cmp r0,#0; movne r6,#0; movne r5,#1; beq out
//   L: mov r0,r4; bl <Enter>; ldrb r0,[r4,#124]; cmp r0,#0; beq E
//      strb r6,[r4,#124]; mov r0,r4; strb r5,[r4,#125]; bl <Leave>; add r0,r4,#128; nop; bl <...>; nop; nop; b C
//   E: mov r0,r4; bl <Leave>
//   C: ldrb r0,[r4,#126]; cmp r0,#0; beq out; ldr r0,[r4]; mov r1,r7; ldr r2,[r0,#28]; mov r0,r4; blx r2
//      ldrb r0,[r4,#126]; cmp r0,#0; bne L
//   out: pop {r4-r8,pc}
constexpr SigWord kLoopB[] = {
    {0xE92D41F0, X}, {0xE1A04000, X}, {0xE1A07001, X}, {0xE5D0007E, X}, {0xE3500000, X},
    {0x13A06000, X}, {0x13A05001, X}, {0x0A00001B, X},
    {0xE1A00004, X}, {0xEB000000, BL}, {0xE5D4007C, X}, {0xE3500000, X}, {0x0A000009, X},
    {0xE5C4607C, X}, {0xE1A00004, X}, {0xE5C4507D, X}, {0xEB000000, BL}, {0xE2840080, X},
    {0xE320F000, X}, {0xEB000000, BL}, {0xE320F000, X}, {0xE320F000, X}, {0xEA000001, X},
    {0xE1A00004, X}, {0xEB000000, BL},
    {0xE5D4007E, X}, {0xE3500000, X}, {0x0A000007, X}, {0xE5940000, X}, {0xE1A01007, X},
    {0xE590201C, X}, {0xE1A00004, X}, {0xE12FFF32, X}, {0xE5D4007E, X}, {0xE3500000, X},
    {0x1AFFFFE3, X}, {0xE8BD81F0, X},
};

std::uint32_t Word(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
           static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
}

std::uint32_t BlTarget(std::uint32_t at, std::uint32_t w) {
    const std::int32_t off = static_cast<std::int32_t>(w << 8) >> 6; // sign-extended imm24 * 4
    return at + 8 + static_cast<std::uint32_t>(off);
}

} // namespace

const std::vector<Signature>& Signatures() {
    static const std::vector<Signature> sigs = {
        {"umovie-a", kLoopA, static_cast<std::uint32_t>(std::size(kLoopA)), 8, 4096, -1, -1},
        // the two Leave calls (words 16, 24) go to the same function
        {"umovie-b", kLoopB, static_cast<std::uint32_t>(std::size(kLoopB)), 0x20, 4096, 16, 24},
    };
    return sigs;
}

std::vector<Match> FindLoops(const std::uint8_t* code, std::size_t size, std::uint32_t base,
                             const std::vector<Signature>& sigs) {
    std::vector<Match> out;
    for (const Signature& s : sigs) {
        const std::size_t len = static_cast<std::size_t>(s.count) * 4;
        if (s.count == 0 || size < len)
            continue;
        for (std::size_t o = 0; o + len <= size; o += 4) {
            const std::uint8_t* p = code + o;
            if ((Word(p) & s.words[0].mask) != s.words[0].value)
                continue;
            bool ok = true;
            for (std::uint32_t i = 1; i < s.count && ok; i++)
                ok = (Word(p + 4 * i) & s.words[i].mask) == s.words[i].value;
            if (!ok)
                continue;
            const std::uint32_t at = base + static_cast<std::uint32_t>(o);
            if (s.same_bl_a >= 0) {
                const std::uint32_t a = static_cast<std::uint32_t>(s.same_bl_a) * 4;
                const std::uint32_t b = static_cast<std::uint32_t>(s.same_bl_b) * 4;
                if (BlTarget(at + a, Word(p + a)) != BlTarget(at + b, Word(p + b)))
                    continue;
            }
            out.push_back({&s, at, at + s.head});
        }
    }
    return out;
}

} // namespace AzaharWiiU::WaitSkip
