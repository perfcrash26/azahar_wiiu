// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// vspath=glsl: the shader generator's GLSL for the PICA program, compiled by CafeGLSL with the
// pixel shader (shared per stage with gx2_psshare)

#include "video_core/renderer_gx2/vertex/vertex_path.h"

namespace GX2::Vertex {
namespace {

class Glsl final : public VertexPath {
public:
    Path Kind() const override {
        return Path::Glsl;
    }
    Stage Prepare(const GpuProgram* program) override {
        Stage stage;
        stage.path = Path::Glsl;
        stage.glsl = program->Generate();
        if (stage.glsl.empty())
            stage.why = Fallback::NoGlsl;
        return stage;
    }
};

} // namespace

VertexPath& GlslPath() {
    static Glsl path;
    return path;
}

} // namespace GX2::Vertex
