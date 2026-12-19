// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// vspath=cpu (and every draw the GPU paths leave): PicaCore shades the vertices, the rasterizer
// streams them (core/rasterizer.cpp, DrawTriangles) through a pass-through vertex shader

#include "video_core/renderer_gx2/core/util.h"
#include "video_core/renderer_gx2/vertex/vertex_path.h"
#include "video_core/shader/generator/glsl_shader_gen.h"

namespace GX2::Vertex {
namespace {

class Cpu final : public VertexPath {
public:
    Path Kind() const override {
        return Path::Cpu;
    }
    Stage Prepare(const GpuProgram*) override {
        Stage stage;
        stage.path = Path::Cpu;
        stage.glsl = CpuPassThroughGlsl();
        return stage;
    }
};

} // namespace

const std::string& CpuPassThroughGlsl() {
    static const std::string source =
        std::string{GLSL_PREAMBLE} +
        Pica::Shader::Generator::GLSL::GenerateTrivialVertexShader(false, false);
    return source;
}

VertexPath& CpuPath() {
    static Cpu path;
    return path;
}

} // namespace GX2::Vertex
