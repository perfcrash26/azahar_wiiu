// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Which of the three vertex paths the keys select (pure: no GX2, host-tested in
// wiiu/tests/host/gx2/vspath_keys_test.cpp).
//   vspath=gx2   PICA vertex programs compiled straight to GX2 microcode (default; what the direct
//                compiler does not cover takes the GLSL path)
//   vspath=glsl  PICA vertex programs through the GLSL generator and CafeGLSL
//   vspath=cpu   vertices shaded on the CPU (PICA interpreter / JIT)
// The older keys stay as aliases, read only when vspath is not set (an unknown vspath value counts
// as not set): hwvs=0 is the CPU path whatever gx2_vsdirect says; else gx2_vsdirect=0 is GLSL.
// The direct compiler needs gx2_psshare (shared shaders): without it gx2 becomes glsl.

#include <string>
#include "common/feature_keys.h"

namespace GX2::Vertex {

enum class Path : unsigned char { Gx2, Glsl, Cpu };

/// The switches the keys resolve to: `hardware` = vertex shaders on the GPU (else CPU), `direct` =
/// the direct GX2 compiler where it covers a program (read only while `hardware`)
struct PathChoice {
    bool hardware;
    bool direct;
};

inline const char* PathName(Path path) {
    return path == Path::Gx2 ? "gx2" : path == Path::Glsl ? "glsl" : "cpu";
}

/// Parses a vspath value; false: not one of gx2 / glsl / cpu
inline bool ParsePath(const std::string& value, Path* path) {
    for (const Path p : {Path::Gx2, Path::Glsl, Path::Cpu}) {
        if (value == PathName(p)) {
            *path = p;
            return true;
        }
    }
    return false;
}

/// `gx2`: the GX2 renderer is selected; `shared_shaders`: gx2_psshare
inline PathChoice ResolvePath(const Common::FeatureKeys& keys, bool gx2, bool shared_shaders) {
    Path path;
    if (ParsePath(keys.Get("vspath"), &path)) {
        // vspath=cpu keeps gx2_vsdirect's value, as hwvs=0 does (only read with hardware shaders)
        const bool direct = path == Path::Cpu ? keys.On("gx2_vsdirect", true) : path == Path::Gx2;
        return {gx2 && path != Path::Cpu, shared_shaders && direct};
    }
    return {gx2 && keys.On("hwvs", true), shared_shaders && keys.On("gx2_vsdirect", true)};
}

/// The path vertices take for a choice
inline Path EffectivePath(PathChoice choice) {
    return !choice.hardware ? Path::Cpu : choice.direct ? Path::Gx2 : Path::Glsl;
}

} // namespace GX2::Vertex
