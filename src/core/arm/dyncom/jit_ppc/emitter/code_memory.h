// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Executable memory for the ARM JIT.
// - Wii U: the codegen area (one per app, executable only on the codegen core). It is either
//   writable or executable, switched with OSSwitchSecCodeGenMode (the nullDC port's scheme).
// - PowerPC Linux (qemu test bed): an mmap'd RWX block.

#pragma once

#include <cstddef>
#include <cstdint>

namespace ArmJitPPC::CodeMemory {

/// Hands out size bytes (32-byte aligned) of executable memory, or nullptr when there is no room.
void* Alloc(std::size_t size, const char* who);
/// Returns a block from Alloc. When every block is back the whole area is free again (a state
/// load destroys the CPU cores and makes new ones).
void Free(void* p);
/// Size of the whole area in bytes (0 when there is none).
std::size_t Capacity();
/// Must be called before writing code.
void BeginWrite();
/// Makes [addr, addr + size) executable: data cache flush, back to execute mode, i-cache invalidate.
void EndWrite(const void* addr, std::size_t size);
/// True between BeginWrite and EndWrite: generated code must not run then (on the Wii U the area
/// is not executable and the jump faults)
bool Writable();
/// Codegen mode switches so far (OSSwitchSecCodeGenMode calls).
unsigned Switches();
/// The core generated code may run on (-1: any).
int ExecCore();

} // namespace ArmJitPPC::CodeMemory
