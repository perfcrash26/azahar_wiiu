// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Compiling one region: the hot PC's straight-line ARM instructions through the translator, the
// region's prologue / exits / epilogue, then its slot and links (regions/linking.cpp)

#include <algorithm>
#include <cstdint>
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/arm/dyncom/arm_dyncom_thumb.h"
#include "core/arm/dyncom/guest_hooks.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/diag/hooks.h"
#include "core/arm/dyncom/jit_ppc/dyncom_bridge.h"
#include "core/arm/dyncom/jit_ppc/emitter/code_memory.h"
#include "core/arm/dyncom/jit_ppc/regions/region_code.h"
#include "core/arm/dyncom/jit_ppc/translate/compiler.h"
#include "core/memory.h"
#if defined(__WIIU__)
#include <coreinit/time.h>
#endif

namespace ArmJitPPC {

namespace {

// Compile time for the ledger
struct CompileTimer {
#if defined(__WIIU__)
    // OS system time (64-bit, same 62.15625 MHz): Cemu's mftb gave nonsense here
    const OSTime t0 = OSGetSystemTime();
    ~CompileTimer() {
        g_stats.compile_calls++;
        const OSTime dt = OSGetSystemTime() - t0;
        if (dt > 0 && dt < 0x40000000)
            g_stats.compile_ticks += static_cast<u64>(dt);
    }
#endif
};

// jithoist: guest registers this region reads before writing, in first-use order, from a plain
// decode of its straight-line ARM instructions (an extra or missed register only changes where
// the load sits: the cache stays exact either way)
u32 HoistOrder(Memory::MemorySystem& memory, u32 start, u8 (&order)[16]) {
    u32 count = 0;
    u32 seen = 1u << 15, written = 0;
    const auto read = [&](u32 r) {
        if (!((seen | written) >> r & 1)) {
            seen |= 1u << r;
            order[count++] = static_cast<u8>(r);
        }
    };
    u32 scan = start;
    for (u32 k = 0; k < Jit::MaxRegionInstrs; k++, scan += 4) {
        const u32 i = memory.Read32(scan);
        if ((i >> 28) == 0xF)
            break;
        const bool always = (i >> 28) == 0xE;
        const u32 rn = (i >> 16) & 15, rd = (i >> 12) & 15, rs = (i >> 8) & 15, rm = i & 15;
        const u32 top = (i >> 25) & 7;
        if ((i & 0x0FFFFFF0) == 0x012FFF10) { // BX / BLX register
            read(rm);
            break;
        }
        if (top == 5) // B / BL
            break;
        if (top <= 1 && (i & 0x0E000090) == 0x00000090 && ((i >> 5) & 3) == 0 && top == 0) {
            // multiply family: Rm, Rs, accumulator (bits 12-15); result in bits 16-19
            read(rm), read(rs), read(rd);
            if (always)
                written |= 1u << rn;
        } else if (top <= 1) { // data processing (immediate or register operand)
            const u32 op = (i >> 21) & 15;
            if (op != 13 && op != 15)
                read(rn);
            if (top == 0) {
                read(rm);
                if (i & 0x10)
                    read(rs);
            }
            if (rd == 15 && !(op >= 8 && op <= 11))
                break;
            if (always && !(op >= 8 && op <= 11))
                written |= 1u << rd;
        } else if (top == 2 || top == 3) { // load / store single
            read(rn);
            if (top == 3)
                read(rm);
            if (!(i & (1u << 20)))
                read(rd);
            else if (rd == 15)
                break;
            else if (always)
                written |= 1u << rd;
        } else if (top == 4) { // LDM / STM
            read(rn);
            if (!(i & (1u << 20)))
                for (u32 r = 0; r < 15; r++)
                    if (i >> r & 1)
                        read(r);
            if ((i & (1u << 20)) && (i >> 15 & 1))
                break;
        } else if (top == 6) { // VLDR / VSTR / VLDM / VSTM base
            read(rn);
        } else if (top == 7 && (i & 0x0F000000) == 0x0F000000) { // SVC
            break;
        }
        if (((scan + 4) & 0xfff) == 0 || count >= 15)
            break;
    }
    return count;
}

struct Translated {
    u32 n = 0;
    bool ended = false; // the last instruction left the region (a branch)
    u32 next = 0;       // the PC after the last instruction (the exit when not ended)
};

/// The region's ARM instructions from slot.pc until a branch, an unsupported instruction (its
/// key in slot.stop), a page end or a size cap.
Translated TranslateInstrs(ARMul_State& cpu, Jit::Slot& slot, Compiler& compiler, Emitter& e,
                           const u32* code_next) {
    Translated t;
    u32 pc = slot.pc;
    u32 pad_words = 0; // jitpad words in this region (not counted toward the cold-region size)
    while (t.n < Jit::MaxRegionInstrs) {
        // a guest hook's PC is never inside a region: exit to it (unlinked, so DISPATCH calls the hook)
        if (AzaharGuestHooks::g_table.count != 0 && t.n != 0 && AzaharGuestHooks::Find(pc) >= 0)
            [[unlikely]] break;
        const u32 inst = cpu.memory.Read32(pc);
        compiler.cur_index = t.n;
        Result r = compiler.Instr(inst, pc);
        u32 offset = 0;
        if (r == Result::Unsupported && Compiler::ViaDyncom(inst) &&
            JitTranslateOne(&cpu, pc, &offset)) {
            compiler.RunViaDyncom(pc, offset, inst);
            r = Result::Next;
            g_stats.via_dyncom++;
        }
        if (r == Result::Unsupported) {
            const u32 key = (Bits(inst, 20, 27) << 2) | (Bit(inst, 7) << 1) | Bit(inst, 4);
            slot.stop = static_cast<u16>(key ? key : 1);
            g_stats.stop_example[slot.stop] = inst;
            break;
        }
        t.n++;
        pc += 4;
        if (r == Result::Ended) {
            t.ended = true;
            break;
        }
        if (g_pad) [[unlikely]] {
            // code-size sensitivity (jitpad): extra words after the instruction; with jitpadskip a
            // branch over them, so they add code size but almost nothing executed
            if (g_pad_skip)
                e.Emit((18u << 26) | ((4u * (g_pad + 1)) & 0x03fffffcu)); // b past the pad
            for (u32 k = 0; k < g_pad; k++)
                e.Emit(0x60000000u); // nop
            pad_words += g_pad + (g_pad_skip ? 1 : 0);
        }
        if ((pc & 0xfff) == 0)
            break;
        if (g_cold && e.Ptr() - code_next - static_cast<std::ptrdiff_t>(pad_words) >=
                          static_cast<std::ptrdiff_t>(Compiler::ColdRegionWords))
            break;
    }
    t.next = pc;
    return t;
}

/// jitthumb: the region's Thumb instructions from slot.pc & ~1, as TranslateInstrs (a 16-bit
/// instruction each; BL / BLX prefix and suffix are two)
Translated TranslateThumb(ARMul_State& cpu, Jit::Slot& slot, Compiler& compiler, Emitter& e,
                          const u32* code_next) {
    Translated t;
    u32 pc = slot.pc & ~1u;
    compiler.bl_prefix_pc = 0; // a BL suffix at the region start reads LR (its prefix ran earlier)
    while (t.n < Jit::MaxRegionInstrs) {
        const u32 word = cpu.memory.Read32(pc & ~3u);
        compiler.cur_index = t.n;
        u32 arm = 0;
        Result r = compiler.ThumbInstr(word, pc, arm);
        u32 offset = 0;
        if (r == Result::Unsupported && g_thumb_one && arm && Compiler::ViaDyncom(arm) &&
            JitTranslateOne(&cpu, pc, &offset)) {
            compiler.RunViaDyncom(pc, offset, arm);
            r = Result::Next;
            g_stats.via_dyncom++;
        }
        if (r == Result::Unsupported) {
            // stop key: the ARM equivalent's, or for Thumb-only forms the top bits | 0x300
            const u32 th = GetThumbInstruction(word, pc);
            const u32 key = arm ? (Bits(arm, 20, 27) << 2) | (Bit(arm, 7) << 1) | Bit(arm, 4)
                                : 0x300 | (th >> 8);
            slot.stop = static_cast<u16>(key ? key : 1);
            g_stats.stop_example[slot.stop] = arm ? arm : th;
            break;
        }
        t.n++;
        pc += 2;
        if (r == Result::Ended) {
            t.ended = true;
            break;
        }
        if ((pc & 0xfff) == 0)
            break;
        if (g_cold && e.Ptr() - code_next >= static_cast<std::ptrdiff_t>(Compiler::ColdRegionWords))
            break;
    }
    t.next = pc;
    return t;
}

} // namespace

/// Whether slot.pc can be compiled now (false: not, and the slot says why, or the code area was
/// full and has been flushed)
bool Jit::CanCompile(Slot& slot) {
#if defined(__WIIU__)
    if (g_vfp_relaxed) {
        // vfprelaxed: the host FPU flushes denormals (FPSCR[NI]) when the guest's FPSCR.FZ is set
        // (RunFast), as ARM's flush-to-zero; checked on every compile (this thread runs the code)
        const u32 fpscr = cpu.VFP[VFP_FPSCR];
        static u32 logged = ~0u;
        if (fpscr != logged && logged == ~0u) {
            logged = fpscr;
            LOG_INFO(Core_ARM11, "vfprelaxed: guest FPSCR {:08x} (FZ {} DN {}), host NI {}", fpscr,
                     (fpscr >> 24) & 1, (fpscr >> 25) & 1, g_vfp_relaxed_ni ? "follows FZ" : "off");
        }
        if (g_vfp_relaxed_ni) {
            if (fpscr & (1u << 24))
                asm volatile("mtfsb1 29");
            else
                asm volatile("mtfsb0 29");
        }
    }
#endif
    // A key's Thumb bit must be the CPU's state (the hook looks up pc | T); Thumb only with jitthumb
    const bool thumb = slot.pc & 1;
    // a guest hook's PC: never compiled, so links never reach it and the dispatcher returns to DISPATCH
    if (!code_start || thumb != static_cast<bool>(cpu.TFlag) || (thumb && !g_thumb) ||
        cpu.InBigEndianMode() || (!thumb && AzaharGuestHooks::IsHooked(slot.pc))) {
        slot.state = 2;
        return false;
    }
    if (static_cast<std::size_t>(code_end - code_next) < MaxRegionInstrs * InstrReserveWords) {
        const u32 key = slot.pc;
        Flush();
        slots[SlotIndex(key)].pc = key;
        return false;
    }
    return true;
}

const Jit::Slot* Jit::Compile(Slot& slot) {
    CompileTimer compile_timer;
    if (!CanCompile(slot))
        return nullptr;
    static const Offsets offsets = MakeOffsets(cpu);
    const auto pages = static_cast<u32>(reinterpret_cast<std::uintptr_t>(
        cpu.memory.GetCurrentPageTable()->GetPointerArray().data()));

    const bool thumb = slot.pc & 1;
    CodeMemory::BeginWrite();
    Emitter e(code_next);
    Compiler compiler(e, offsets);
    compiler.dispatcher = dispatcher;
    compiler.thumb = thumb;
    compiler.Prologue(pages);
    RegionCode rc;
    rc.code = code_next;
    rc.pc = slot.pc;
    rc.body = e.Ptr();
    e.ADDI(BUDGET, BUDGET, 0); // -n, patched below
    if (g_hoist && compiler.caching && !thumb) { // HoistOrder decodes ARM words
        u8 order[16];
        const u32 count = HoistOrder(cpu.memory, slot.pc, order);
        compiler.Preload(order, count);
    }
    const Translated t = thumb ? TranslateThumb(cpu, slot, compiler, e, code_next)
                               : TranslateInstrs(cpu, slot, compiler, e, code_next);
    const u32 n = t.n;
    if (n == 0) {
        // Back to execute mode: left writable, the next jump into JIT code faults (on the console,
        // a whole-system freeze; found with gdb 2026-11-16)
        CodeMemory::EndWrite(code_next, 0);
        slot.state = 2;
        g_stats.failed++;
        return nullptr;
    }
    rc.n = n;
    rc.tail = e.Ptr();
    if (!t.ended)
        compiler.ExitTo(t.next);
    compiler.Epilogue();
    compiler.EmitCold();
    Emitter(rc.body).ADDI(BUDGET, BUDGET, -static_cast<s32>(n));
    for (const auto& [at, ran] : compiler.budget_fixups) // jitsb: taken exits give back the rest
        Emitter(at).ADDI(BUDGET, BUDGET, static_cast<s32>(n - ran));
    for (const auto& [at, upto] : compiler.svc_fixups) // jitsvc: run so far = BUDGET0 - BUDGET - n + upto
        Emitter(at).ADDI(R4, R4, static_cast<s32>(upto) - static_cast<s32>(n));
    // The flush below must cover every word written (a short flush leaves stale instructions on
    // the console, which Cemu cannot show)
    ASSERT_MSG(e.Ptr() == code_next + e.Size() / 4, "JIT: flush range does not end at the emit pointer");
    CodeMemory::EndWrite(code_next, e.Size());
    rc.end = e.Ptr();

    DumpRegion(cpu.memory, slot.pc, n, rc.code, rc.body, rc.tail, rc.end);
    slot.code = reinterpret_cast<RegionFn>(code_next);
    slot.body = rc.body;
    slot.n = static_cast<u8>(n);
    slot.state = 1;
    code_next = e.Ptr();
    g_stats.compiled++;
    g_stats.code_bytes += e.Size();
    g_stats.tier1_code += e.Size();
    g_stats.tier1_instrs += n;
    g_stats.thumb_compiled += thumb;
    if (g_stats.compiled <= 64 || (g_stats.compiled & 0x3ff) == 0)
        Trace("[azahar jit] compile #%u pc=%08x n=%u code=%p words=%u switches=%u",
              static_cast<unsigned>(g_stats.compiled), static_cast<unsigned>(slot.pc),
              static_cast<unsigned>(n), reinterpret_cast<void*>(slot.code),
              static_cast<unsigned>(e.Size() / 4), CodeMemory::Switches());
    LinkExits(slot, compiler.links);
    return &slot;
}

} // namespace ArmJitPPC
