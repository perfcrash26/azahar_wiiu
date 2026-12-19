// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include "common/common_types.h"

namespace Memory {
struct PageTable;
}

/// C4 fastmem (battery key fastmem=1, console only): a 1 GB virtual window that aliases guest
/// VA 0-0x3FFFFFFF onto FCRAM in 128 KB blocks (OSMapMemory's granularity). A block is mapped
/// only when all its mapped pages are plain FCRAM where an aligned block puts them (holes allowed:
/// the fmlayout stack); anything special (rasterizer-cached, guarded, watchpoints, other buffers)
/// leaves the block unmapped, so JIT accesses there fault and take the checked path. Kept in step
/// with the current page table by Touch/Rebuild from every page-table pointer writer.
namespace Fastmem {

/// Window base for the JIT, 0 while fastmem is off
extern u32 g_base;

/// fmdebug=1: unhandled exceptions park the thread (instead of halting the app) and the watchdog
/// reports faults and the last unknown fault every 2 s
extern bool g_debug;
// fmsticky (2026-12-08 core-0 stall hunt): a block unmapped at runtime (a page in it became cached/guarded)
// stays unmapped - its accesses take the slow path - instead of being remapped: no runtime map churn
extern bool g_sticky;

/// Set up the window over `fcram` (must be 128 KB-aligned, physically contiguous). Returns false
/// (fastmem stays off) on any failure, including the alias self-check (Cemu has no aliasing).
bool Init(u8* fcram, u32 fcram_size);

/// Init, then the fault handler (resumes JIT window accesses at their slow stubs) and a self-test
/// (an unmapped window read through a known site must reach its stub). False: fastmem stays off.
bool Start(u8* fcram, u32 fcram_size, bool debug);

/// The self-test alone (fmdebug: also on the emulation thread); true when the handler works
bool SelfTest(const char* where);

/// The current page table changed: remap every block (skipped when it is the same table, unless
/// `force`: after a state load the same table holds new contents)
void Rebuild(const Memory::PageTable* table, bool force = false);

/// A page of `table` changed (pointer or type): re-evaluate its block if `table` is the current one
void Touch(const Memory::PageTable* table, u32 vpage);

/// Counters for the UDP report: blocks mapped now, map/unmap calls so far
void Stats(u32& mapped, u32& maps, u32& unmaps);

} // namespace Fastmem
