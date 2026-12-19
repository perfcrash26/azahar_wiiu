// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// vspath key and its aliases hwvs / gx2_vsdirect (renderer_gx2/vertex/path_keys.h): without vspath
// the switches are exactly what keys.cpp computed before vspath existed, for every combination.
#include <map>
#include <string>
#include <catch2/catch_test_macros.hpp>
#include "video_core/renderer_gx2/vertex/path_keys.h"

using GX2::Vertex::EffectivePath;
using GX2::Vertex::Path;
using GX2::Vertex::PathChoice;
using GX2::Vertex::ResolvePath;

namespace {

struct MapKeys : Common::FeatureKeys {
    std::map<std::string, std::string> values;
    std::string Get(const char* key, const char* def = "") const override {
        const auto it = values.find(key);
        return it == values.end() ? def : it->second;
    }
};

// keys.cpp before vspath: SetHardwareVertexShaders(gx2 && hwvs), VsDirect::g_on = psshare && gx2_vsdirect
PathChoice Before(const Common::FeatureKeys& k, bool gx2, bool psshare) {
    return {gx2 && k.On("hwvs", true), psshare && k.On("gx2_vsdirect", true)};
}

// "" = key not set
const char* const kAlias[] = {"", "0", "1", "false", "yes"};

} // namespace

TEST_CASE("vspath unset or unknown: the old keys decide as before", "[gx2][vspath]") {
    for (const char* vspath : {"", "GX2", "direct", "hw"})
        for (const char* hwvs : kAlias)
            for (const char* direct : kAlias)
                for (const bool gx2 : {false, true})
                    for (const bool psshare : {false, true}) {
                        MapKeys k;
                        if (*vspath)
                            k.values["vspath"] = vspath;
                        if (*hwvs)
                            k.values["hwvs"] = hwvs;
                        if (*direct)
                            k.values["gx2_vsdirect"] = direct;
                        const PathChoice got = ResolvePath(k, gx2, psshare);
                        const PathChoice want = Before(k, gx2, psshare);
                        INFO("vspath=" << vspath << " hwvs=" << hwvs << " gx2_vsdirect=" << direct
                                       << " gx2=" << gx2 << " psshare=" << psshare);
                        CHECK(got.hardware == want.hardware);
                        CHECK(got.direct == want.direct);
                    }
}

TEST_CASE("vspath default is the direct GX2 path", "[gx2][vspath]") {
    MapKeys k;
    CHECK(EffectivePath(ResolvePath(k, true, true)) == Path::Gx2);
    CHECK(EffectivePath(ResolvePath(k, true, false)) == Path::Glsl); // no psshare: no direct compiler
    CHECK(EffectivePath(ResolvePath(k, false, true)) == Path::Cpu);  // not the GX2 renderer
}

TEST_CASE("vspath=gx2|glsl|cpu wins over the aliases", "[gx2][vspath]") {
    const std::pair<const char*, Path> cases[] = {
        {"gx2", Path::Gx2}, {"glsl", Path::Glsl}, {"cpu", Path::Cpu}};
    for (const auto& [value, path] : cases)
        for (const char* hwvs : kAlias)
            for (const char* direct : kAlias) {
                MapKeys k;
                k.values["vspath"] = value;
                if (*hwvs)
                    k.values["hwvs"] = hwvs;
                if (*direct)
                    k.values["gx2_vsdirect"] = direct;
                INFO("vspath=" << value << " hwvs=" << hwvs << " gx2_vsdirect=" << direct);
                CHECK(EffectivePath(ResolvePath(k, true, true)) == path);
                // gx2 needs psshare; the CPU path needs the GX2 renderer for nothing
                CHECK(EffectivePath(ResolvePath(k, true, false)) ==
                      (path == Path::Gx2 ? Path::Glsl : path));
                CHECK(EffectivePath(ResolvePath(k, false, true)) == Path::Cpu);
            }
}

TEST_CASE("vspath=cpu leaves gx2_vsdirect's switch as hwvs=0 does", "[gx2][vspath]") {
    for (const char* direct : kAlias) {
        MapKeys a, b;
        a.values["vspath"] = "cpu";
        b.values["hwvs"] = "0";
        if (*direct)
            a.values["gx2_vsdirect"] = b.values["gx2_vsdirect"] = direct;
        for (const bool psshare : {false, true}) {
            CHECK(ResolvePath(a, true, psshare).direct == ResolvePath(b, true, psshare).direct);
            CHECK(ResolvePath(a, true, psshare).hardware == ResolvePath(b, true, psshare).hardware);
        }
    }
}
