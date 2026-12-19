// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// vspath=gx2: the direct compiler (vs_direct.h); a program it does not cover falls back to GLSL

#include "video_core/renderer_gx2/vertex/gx2_direct/vs_direct.h"
#include "video_core/renderer_gx2/vertex/vertex_path.h"

namespace GX2::Vertex {
namespace {

class Gx2Direct final : public VertexPath {
public:
    Path Kind() const override {
        return Path::Gx2;
    }
    Stage Prepare(const GpuProgram* program) override {
        Stage stage;
        stage.path = Path::Gx2;
        stage.shader = VsDirect::Get(program->hash, *program->state, *program->extra, *program->setup);
        if (!stage.shader)
            stage.why = Fallback::NotCovered;
        return stage;
    }
};

} // namespace

VertexPath& Gx2DirectPath() {
    static Gx2Direct path;
    return path;
}

} // namespace GX2::Vertex
