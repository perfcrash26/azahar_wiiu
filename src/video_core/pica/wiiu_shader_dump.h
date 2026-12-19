// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

namespace Pica {
struct RegsInternal;
}

namespace Pica::WiiUShaderDump {

#ifdef __WIIU__
/// Writes the GLSL fragment shader for the current PICA state to the SD card, once per state.
/// Only active when sd:/citra/shaders/ exists. Used to check generated shaders against CafeGLSL.
void OnDraw(const RegsInternal& regs);
#else
inline void OnDraw(const RegsInternal&) {}
#endif

} // namespace Pica::WiiUShaderDump
