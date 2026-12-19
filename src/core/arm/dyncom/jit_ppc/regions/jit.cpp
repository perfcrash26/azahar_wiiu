// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// One JIT per emulated core: its slice of the code memory, its slot table, flushes

#include <algorithm>
#include <cstdint>
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/diag/hooks.h"
#include "core/arm/dyncom/jit_ppc/emitter/code_memory.h"
#include "core/arm/dyncom/jit_ppc/fastmem/sites.h"
#include "core/arm/dyncom/jit_ppc/translate/abi.h"
#if defined(__WIIU__)
#include <coreinit/codegen.h>
#include <coreinit/core.h>
#endif

namespace ArmJitPPC {

Jit::Jit(ARMul_State& cpu_) : cpu(cpu_), slots(SlotCount) {
    DupAttach(this);
    const std::size_t slice_bytes = (CodeMemory::Capacity() / SliceCores) & ~std::size_t{4095};
    code_start = static_cast<u32*>(CodeMemory::Alloc(slice_bytes, "ARM JIT core slice"));
    code_next = code_start;
    code_end = code_start ? code_start + slice_bytes / 4 : nullptr;
    if (code_start)
        SiteRegisterSlice(code_start, code_end);
    EmitDispatcher();
    code_empty = code_next;
#if defined(__WIIU__)
    if (g_fptest) {
        static bool done = false; // once per launch (the first core's JIT)
        if (!done) {
            done = true;
            RunFpExactTest(cpu);
        }
    }
#endif
}

Jit::~Jit() {
    DupDetach(this);
    CodeMemory::Free(code_start);
}

void Jit::FastmemRecompile() {
    // Patch the queued hot sites in this JIT's slice (each JIT runs this per epoch; entries of
    // the other slice wait for its JIT). No flush: the rest of the code stays.
    fm_epoch_seen = g_fm_epoch;
    PatchHotSites(static_cast<u32>(reinterpret_cast<std::uintptr_t>(code_start)),
                  static_cast<u32>(reinterpret_cast<std::uintptr_t>(code_end)));
}

void Jit::Flush() {
#if defined(__WIIU__)
    // The code area may only be written from the codegen core: elsewhere, leave it to the
    // emulation thread (RunPendingFlush before its next run)
    if (OSGetCoreId() != OSGetCodegenCore()) {
        flush_pending = true;
        return;
    }
#endif
    flush_pending = false;
    if (code_next == code_empty && pending.empty()) {
        // nothing compiled since the last flush: the slots hold only counters and
        // not-compilable marks, no code to drop (8 MB of slots not refilled)
        g_stats.flush_skips++;
        return;
    }
    pending.clear();
    std::fill(slots.begin(), slots.end(), Slot{});
    SiteClear(code_start); // this JIT's fastmem sites point into the code being dropped
    code_next = code_start;
    EmitDispatcher();
    code_empty = code_next;
    g_stats.flushes++;
}

} // namespace ArmJitPPC
