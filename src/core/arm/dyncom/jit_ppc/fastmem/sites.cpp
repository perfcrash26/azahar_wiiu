// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdint>
#include <cstring>
#include <unordered_set>
#include "core/arm/dyncom/jit_ppc/diag/jit_diag.h"
#include "core/arm/dyncom/jit_ppc/emitter/code_memory.h"
#include "core/arm/dyncom/jit_ppc/fastmem/fastmem.h"
#include "core/arm/dyncom/jit_ppc/fastmem/sites.h"
#include "core/arm/dyncom/jit_ppc/options.h"

namespace ArmJitPPC {

// C4 fastmem: each JIT access through the window (a "site") and the slow stub that redoes it with
// the checked path; the DSI handler (fault in the window) resumes there. Open addressing, keys =
// site addresses (0 = empty); written by the compiling (emulation) thread, read by the handler on
// the same thread. Cleared with the code cache.
// One table per JIT code slice (the emulated cores each have a JIT and a slice): a JIT's flush
// clears only its own sites (a shared table lost the other JIT's live sites -> unknown faults, p87).
// Sites outside every slice (the init self-test probe) go into a small fixed list.
constexpr u32 SiteBits = 17, SiteCount = 1u << SiteBits, MaxSlices = 2, MiscSites = 8;
struct SiteTable {
    u32 lo = 0, hi = 0, count = 0;
    u32 key[SiteCount], stub[SiteCount], pc[SiteCount];
    u16 hits[SiteCount];
};
SiteTable g_sites[MaxSlices];
u32 g_misc_key[MiscSites], g_misc_stub[MiscSites];
u32 g_site_count = 0;
u32 g_fm_faults = 0, g_fm_unknown = 0;
// F6: sites that keep faulting (blocks that stay unmapped: rasterizer-cached, VRAM, other buffers)
// go to the checked path. The DSI handler queues the site after g_fm_hot faults; the emulation
// thread (RunPendingFlush) rewrites that one instruction into a branch to the site's slow stub
// (the stub redoes the access with the checked path and continues after the site, as after a
// fault) and remembers the guest PC (g_nofast: later compiles use the checked path there).
u16 g_fm_hot = 16; // fmhot=N (2026-12-08 core-0 stalls): faults before a site goes to the checked path
constexpr u32 NoFastQueue = 4096;
struct HotSite {
    u32 site, stub, pc;
};
HotSite g_nofast_queue[NoFastQueue];
u32 g_nofast_queued = 0;
volatile u32 g_fm_epoch = 0;
u32 g_fm_flushes = 0;
u32 g_fm_fault_ticks = 0;
std::unordered_set<u32> g_nofast; // guest PCs compiled with the checked path
SiteTable* SiteTableFor(u32 addr) {
    for (auto& t : g_sites)
        if (t.hi && addr >= t.lo && addr < t.hi)
            return &t;
    return nullptr;
}
void SiteRegisterSlice(const u32* lo, const u32* hi) {
    for (auto& t : g_sites)
        if (!t.hi) {
            t.lo = static_cast<u32>(reinterpret_cast<std::uintptr_t>(lo));
            t.hi = static_cast<u32>(reinterpret_cast<std::uintptr_t>(hi));
            return;
        }
}
// Room left in the table for code at `addr` (a fuller table: the JIT emits checked accesses)
bool SiteRoom(const u32* addr) {
    const SiteTable* t = SiteTableFor(static_cast<u32>(reinterpret_cast<std::uintptr_t>(addr)));
    return t && t->count < SiteCount * 7 / 10;
}
void SiteAdd(const u32* site, const u32* stub, u32 pc) {
    const u32 k = static_cast<u32>(reinterpret_cast<std::uintptr_t>(site));
    const u32 v = static_cast<u32>(reinterpret_cast<std::uintptr_t>(stub));
    SiteTable* t = SiteTableFor(k);
    if (!t) {
        for (u32 i = 0; i < MiscSites; i++)
            if (g_misc_key[i] == k || !g_misc_key[i]) {
                g_misc_stub[i] = v;
                g_misc_key[i] = k;
                return;
            }
        return;
    }
    for (u32 h = (k >> 2) & (SiteCount - 1), n = 0; n < SiteCount; n++, h = (h + 1) & (SiteCount - 1)) {
        if (t->key[h] == k || !t->key[h]) {
            t->stub[h] = v;
            t->pc[h] = pc;
            t->hits[h] = 0;
            if (!t->key[h]) {
                t->key[h] = k;
                t->count++;
                g_site_count++;
            }
            return;
        }
    }
}
u32 SiteFind(u32 pc) {
    SiteTable* t = SiteTableFor(pc);
    if (!t) {
        for (u32 i = 0; i < MiscSites; i++)
            if (g_misc_key[i] == pc)
                return g_misc_stub[i];
        return 0;
    }
    for (u32 h = (pc >> 2) & (SiteCount - 1), n = 0; n < SiteCount; n++, h = (h + 1) & (SiteCount - 1)) {
        if (t->key[h] == pc) {
            // (exception context, on the emulation thread: plain stores)
            if (++t->hits[h] == g_fm_hot && g_nofast_queued < NoFastQueue) {
                g_nofast_queue[g_nofast_queued++] = {pc, t->stub[h], t->pc[h]};
                g_fm_epoch++;
            }
            return t->stub[h];
        }
        if (!t->key[h])
            return 0;
    }
    return 0;
}
bool FastmemSiteOk(u32 pc, const u32* at) {
    return Fastmem::g_base != 0 && !g_nofast.count(pc) && SiteRoom(at);
}
// A JIT's flush: only its own slice's sites
void SiteClear(const u32* code_start) {
    SiteTable* t = SiteTableFor(static_cast<u32>(reinterpret_cast<std::uintptr_t>(code_start)));
    if (!t)
        return;
    std::memset(t->key, 0, sizeof(t->key));
    g_site_count -= t->count;
    t->count = 0;
}

u32 NoFastCount() {
    return static_cast<u32>(g_nofast.size());
}
bool NoFastHas(u32 pc) {
    return g_nofast.count(pc) != 0;
}

void PatchHotSites(u32 lo, u32 hi) {
    bool writing = false;
    u32 kept = 0;
    for (u32 i = 0; i < g_nofast_queued; i++) {
        HotSite& h = g_nofast_queue[i];
        if (h.site < lo || h.site >= hi) {
            g_nofast_queue[kept++] = h;
            continue;
        }
        if (!writing) {
            CodeMemory::BeginWrite();
            writing = true;
        }
        u32* const at = reinterpret_cast<u32*>(static_cast<std::uintptr_t>(h.site));
        const s32 off = static_cast<s32>(h.stub - h.site);
        *at = 0x48000000u | (static_cast<u32>(off) & 0x03FFFFFCu); // b stub
        CodeMemory::EndWrite(at, 4);
        writing = false;
        g_nofast.insert(h.pc);
        g_fm_flushes++; // (now: sites patched)
    }
    g_nofast_queued = kept;
}

} // namespace ArmJitPPC
