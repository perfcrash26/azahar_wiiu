// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The PICA shader interpreter on pre-decoded instructions (InterpreterEngine, Wii U). Each program
// (keyed by its code and swizzle hashes, like the x64 JIT's cache) is decoded once: register kinds
// and indexes, swizzle selectors, negates and write masks. Run follows the upstream RunInterpreter
// step for step (same f24 operations in the same order, same flow-control and stack rules),
// without nihstro decoding per instruction per vertex or heap-allocated stacks.

#pragma once

#include <memory>
#include <unordered_map>
#include "common/common_types.h"

namespace Pica {
struct ShaderSetup;
struct ShaderUnit;
} // namespace Pica

namespace Pica::Shader {

/// Default on; battery key fastvs=0 / env CITRA_FASTVS=0 runs the per-instruction-decode interpreter
extern bool g_decoded_interpreter;

namespace Decoded {

struct Program;

/// The decoded programs of one engine. Never freed: the vertex and geometry setups share the
/// engine and keep pointers (a program is ~50 bytes per instruction; games have tens to hundreds)
class Cache {
public:
    Cache();
    ~Cache();
    /// SetupBatch: setup.cached_shader = the program for its code and swizzle, or nullptr when
    /// the decoded interpreter is off (entry point and code fixups already set)
    void Setup(ShaderSetup& setup);

private:
    std::unordered_map<u64, std::unique_ptr<Program>> programs;
};

/// Runs setup.cached_shader (set by Cache::Setup) from setup.entry_point
void Run(const ShaderSetup& setup, ShaderUnit& state);

} // namespace Decoded
} // namespace Pica::Shader
