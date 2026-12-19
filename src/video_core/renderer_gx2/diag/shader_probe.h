// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

namespace Pica {
struct RegsInternal;
}

namespace GX2 {

// Feeds the fragment shader the hardware renderers would use for the current PICA state through
// CafeGLSL, once per distinct state. Enabled by fs:/vol/content/shaderprobe or
// sd:/citra/shaderprobe; results go to sd:/citra/shaders/.
void ShaderProbe(const Pica::RegsInternal& regs);

} // namespace GX2
