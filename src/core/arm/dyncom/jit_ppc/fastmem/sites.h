// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Fastmem sites: each JIT access through the fastmem window (a "site") and the slow stub that
// redoes it with the checked path. The DSI handler (fastmem/fault_handler.cpp) resumes a faulting
// site at its stub; sites that keep faulting are queued, and the emulation thread patches them
// into branches to their stubs (PatchHotSites) and compiles their guest PCs with the checked path.

#pragma once

#include "common/common_types.h"

namespace ArmJitPPC {

/// A JIT's code slice: its sites go into its own table (a flush clears only those)
void SiteRegisterSlice(const u32* lo, const u32* hi);
/// Room left in the table for code at `addr` (a fuller table: the JIT emits checked accesses)
bool SiteRoom(const u32* addr);
/// Registers the slow stub of a site (guest pc: for the checked path once it is hot)
void SiteAdd(const u32* site, const u32* stub, u32 pc);
/// The slow stub for a faulting window access (0 = not a JIT site); counts faults toward hot
u32 SiteFind(u32 pc);
/// A JIT's flush: only its own slice's sites
void SiteClear(const u32* code_start);
/// Fastmem may be used for an access at guest pc compiled at `at` (window on, PC not on the checked
/// path, room in the site table)
bool FastmemSiteOk(u32 pc, const u32* at);
/// pc is on the checked path (a fastmem site there faulted fmhot times)
bool NoFastHas(u32 pc);
/// Guest PCs on the checked path
u32 NoFastCount();
/// Patches the queued hot sites inside [lo, hi) into branches to their stubs (the others wait
/// for their own JIT)
void PatchHotSites(u32 lo, u32 hi);

/// Bumped by the DSI handler when hot sites wait to be patched
extern volatile u32 g_fm_epoch;
/// Counters: sites registered, faults handled, faults at no known site, sites patched
extern u32 g_site_count, g_fm_faults, g_fm_unknown, g_fm_flushes;
/// Time base ticks one fastmem fault costs (self-test; 0 = not measured)
extern u32 g_fm_fault_ticks;

} // namespace ArmJitPPC
