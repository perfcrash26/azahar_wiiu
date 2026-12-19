// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of pixel/standin.cpp's state decoding: random PICA registers -> FSConfig -> Fill().
// A C++ copy of the general shader (it sees only the decoded block and the uniforms) and a
// reference that reads the PICA registers (written from the rules in glsl_fs_shader_gen.cpp, sharing
// no code with Fill) shade the same random pixels; colour, alpha, discard and fog must match to 1e-5.
// Textures are random colours, the LUT a random table, so a wrong source, offset, input or scale
// shows up. Also: Unsupported() must name every configuration with a feature the shader lacks.
// Planted bugs (a decoder that gets one field wrong) must all be caught.
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).
// Result line: result standin configs=N pixels=P bad=B uncovered=U cover_bad=C mutants_caught=M/T

#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <vector>
#include "video_core/renderer_gx2/pixel/standin.h"
#include "video_core/shader/generator/pica_fs_config.h"
#include "video_core/shader/generator/shader_uniforms.h"

using namespace GX2::Standin;
using Pica::Shader::FSConfig;
using Pica::Shader::Generator::FSUniformData;
using Regs = Pica::RegsInternal;

namespace {

std::mt19937 rng{20261216};
u32 R(u32 n) {
    return rng() % n;
}
float F(float lo, float hi) {
    return lo + (hi - lo) * (rng() & 0xFFFFFF) / 16777215.0f;
}

struct V3 {
    float v[3];
    float& operator[](int i) { return v[i]; }
    float operator[](int i) const { return v[i]; }
};
struct V4 {
    float v[4];
    float& operator[](int i) { return v[i]; }
    float operator[](int i) const { return v[i]; }
};
V3 operator+(V3 a, V3 b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
V3 operator-(V3 a, V3 b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
V3 operator*(V3 a, V3 b) { return {a[0] * b[0], a[1] * b[1], a[2] * b[2]}; }
V3 operator*(V3 a, float s) { return {a[0] * s, a[1] * s, a[2] * s}; }
float Dot(V3 a, V3 b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
V3 Norm(V3 a) { return a * (1.0f / std::sqrt(Dot(a, a))); }
float Cl(float x, float lo = 0.0f, float hi = 1.0f) { return std::min(std::max(x, lo), hi); }
float Byte(float x) { return std::round(x * 255.0f) / 255.0f; }

// One pixel's inputs: what the rasterizer, the textures and the LUT give both sides
struct Pixel {
    V4 primary, tex[3];
    V3 normal, tangent, view; // already rotated (bump maps are checked through the block fields)
    float x, y, z, inv_w;
};
std::vector<std::pair<float, float>> lut; // value, difference

struct Out {
    bool discard = false;
    V4 color{};
    float depth = 0;
    u32 bump = 0; // bump mode | selector << 2 | renorm << 4 as each side understood it
};

float LutAt(int offset, int index, float delta) {
    const auto& e = lut[(offset + index) & 4095];
    return e.first + e.second * delta;
}
float LutUnsigned(int offset, float pos) {
    const int i = static_cast<int>(Cl(std::floor(pos * 256.0f), 0.0f, 255.0f));
    return LutAt(offset, i, pos * 256.0f - i);
}
float LutSigned(int offset, float pos) {
    const int i = static_cast<int>(Cl(std::floor(pos * 128.0f), -128.0f, 127.0f));
    return LutAt(offset, i < 0 ? i + 256 : i, pos * 128.0f - i);
}

// ---- the general shader, C++ copy of the GLSL in pixel/standin.cpp ----
Out General(const u32* words, const FSUniformData& u, const Pixel& p, int variant) {
    const s32* w = reinterpret_cast<const s32*>(words);
    const auto f = [&](int i) { float x; std::memcpy(&x, &words[i], 4); return x; };
    Out out;
    out.discard |= w[0] == 0;
    if (w[1]) {
        const bool inside = p.x >= u.scissor_x1 && p.y >= u.scissor_y1 && p.x < u.scissor_x2 &&
                            p.y < u.scissor_y2;
        out.discard |= w[1] == 1 ? inside : !inside;
    }
    float depth = (-2.0f * p.z + 1.0f) * u.depth_scale + u.depth_offset;
    if (w[2])
        depth /= p.inv_w;
    V4 t[3]{};
    for (int i = 0; i < 3; i++)
        if (w[6] >> i & 1)
            t[i] = p.tex[i];
    V4 pfc{}, sfc{};
    if (variant & 1) {
        out.bump = w[12] | (w[12] ? w[13] << 2 | (w[12] == 1 ? w[14] << 4 : 0) : 0);
        V3 diff{}, spec{};
        float diff_a = 1, spec_a = 1, clamp_hl = 1, geo = 1;
        for (int i = 0; i < w[7] && i < 2; i++) {
            const int l = 16 + kStages * kStageVec4 * 4 + i * kLightVec4 * 4;
            const auto vec = [&](int k) { return V3{f(l + k), f(l + k + 1), f(l + k + 2)}; };
            const V3 raw = w[l] ? vec(44) : vec(44) + p.view;
            const float dist = std::sqrt(Dot(raw, raw));
            const V3 lv = Norm(raw), hv = Norm(p.view) + lv, sd = vec(48);
            const auto value = [&](int off, int code, float scale) {
                float x = 0;
                switch (code & 7) {
                case 0: x = Dot(p.normal, Norm(hv)); break;
                case 1: x = Dot(Norm(p.view), Norm(hv)); break;
                case 2: x = Dot(p.normal, Norm(p.view)); break;
                case 3: x = Dot(lv, p.normal); break;
                case 4: x = Dot(lv, sd); break;
                case 5: x = Dot(Norm(hv) - p.normal * Dot(p.normal, Norm(hv)), p.tangent); break;
                }
                const int m = code >> 3;
                return scale * (m == 0 ? LutSigned(off, x)
                                       : LutUnsigned(off, m == 1 ? std::max(x, 0.0f) : std::abs(x)));
            };
            const float ln = Dot(lv, p.normal);
            const float dp = w[l + 1] ? std::abs(ln) : std::max(ln, 0.0f);
            if (w[15])
                clamp_hl = dp > 0 ? 1.0f : 0.0f;
            const float spot = w[l + 6] >= 0 ? value(w[l + 6], w[l + 14], f(l + 22)) : 1.0f;
            const float att = w[l + 11] >= 0
                                  ? LutUnsigned(w[l + 11], Cl(f(l + 52) * dist + f(l + 53)))
                                  : 1.0f;
            if (w[l + 2]) {
                geo = Dot(hv, hv);
                geo = geo == 0 ? 0 : std::min(dp / geo, 1.0f);
            }
            V3 s0 = vec(28) * (w[l + 4] >= 0 ? value(w[l + 4], w[l + 12], f(l + 20)) : 1.0f);
            if (w[l + 2] & 1)
                s0 = s0 * geo;
            V3 refl;
            refl[0] = w[l + 8] >= 0 ? value(w[l + 8], w[l + 16], f(l + 24)) : 1.0f;
            refl[1] = w[l + 9] >= 0 ? value(w[l + 9], w[l + 17], f(l + 25)) : refl[0];
            refl[2] = w[l + 10] >= 0 ? value(w[l + 10], w[l + 18], f(l + 26)) : refl[0];
            V3 s1 = refl * vec(32) * (w[l + 5] >= 0 ? value(w[l + 5], w[l + 13], f(l + 21)) : 1.0f);
            if (w[l + 2] & 2)
                s1 = s1 * geo;
            if (w[l + 3]) {
                const float fr = value(w[l + 7], w[l + 15], f(l + 23));
                if (w[l + 3] & 1)
                    diff_a = fr;
                if (w[l + 3] & 2)
                    spec_a = fr;
            }
            diff = diff + (vec(36) * dp + vec(40)) * (att * spot);
            spec = spec + (s0 + s1) * (clamp_hl * att * spot);
        }
        for (int c = 0; c < 3; c++) {
            pfc[c] = Cl(diff[c] + u.lighting_global_ambient[c]);
            sfc[c] = Cl(spec[c]);
        }
        pfc[3] = Cl(diff_a);
        sfc[3] = Cl(spec_a);
    }
    V4 rpc, prev{}, cbuf{}, next;
    for (int c = 0; c < 4; c++) {
        rpc[c] = Byte(p.primary[c]);
        next[c] = u.tev_combiner_buffer_color[c];
    }
    for (int i = 0; i < (variant / 2 + 1) * 2; i++) {
        const s32* s = w + 16 + i * kStageVec4 * 4;
        V4 kc;
        for (int c = 0; c < 4; c++)
            kc[c] = u.const_color[i][c];
        const auto src = [&](int code) -> V4 {
            switch (code) {
            case 0: return rpc;
            case 1: return pfc;
            case 2: return sfc;
            case 3: case 4: case 5: return t[code - 3];
            case 7: return cbuf;
            case 8: return kc;
            case 9: return prev;
            }
            return {};
        };
        if (!(s[3] & 1)) {
            V3 c[3];
            float a[3];
            for (int k = 0; k < 3; k++) {
                const V4 v = src(s[k]);
                const int sel = s[8 + k] >> 1;
                for (int j = 0; j < 3; j++) {
                    const float x = sel == 0 ? v[j] : sel == 1 ? v[3] : sel == 5 ? 0.0f : v[sel - 2];
                    c[k][j] = s[8 + k] & 1 ? 1.0f - x : x;
                }
                const float x = src(s[4 + k])[s[12 + k] >> 1];
                a[k] = s[12 + k] & 1 ? 1.0f - x : x;
            }
            const auto op = [](int o, float x, float y, float z) {
                switch (o) {
                case 0: return x;
                case 1: return x * y;
                case 2: return x + y;
                case 3: return x + y - 0.5f;
                case 4: return y * (1 - z) + x * z;
                case 5: return x - y;
                case 8: return x * y + z;
                case 9: return std::min(x + y, 1.0f) * z;
                }
                return 0.0f;
            };
            V4 o;
            for (int j = 0; j < 3; j++)
                o[j] = s[16] == 6 ? 4.0f * ((c[0][0] - .5f) * (c[1][0] - .5f) + (c[0][1] - .5f) * (c[1][1] - .5f) +
                                            (c[0][2] - .5f) * (c[1][2] - .5f))
                                  : op(s[16], c[0][j], c[1][j], c[2][j]);
            for (int j = 0; j < 3; j++)
                o[j] = Byte(Cl(o[j]));
            o[3] = s[17] == 11 ? o[0] : Byte(Cl(op(s[17], a[0], a[1], a[2])));
            for (int j = 0; j < 4; j++)
                prev[j] = Cl(o[j] * static_cast<float>(j == 3 ? s[19] : s[18]));
        }
        cbuf = next;
        if (s[3] & 2)
            next[0] = prev[0], next[1] = prev[1], next[2] = prev[2];
        if (s[3] & 4)
            next[3] = prev[3];
    }
    if (w[0] >= 2) {
        const int a = static_cast<int>(prev[3] * 255.0f), r = u.alphatest_ref;
        out.discard |= w[0] == 2 ? a != r : w[0] == 3 ? a == r : w[0] == 4 ? a >= r : w[0] == 5 ? a > r
                     : w[0] == 6 ? a <= r : a < r;
    }
    if (w[3]) {
        const float idx = w[4] ? (1.0f - depth) * 128.0f : depth * 128.0f;
        const float i = Cl(std::floor(idx), 0, 127);
        const float k = Cl(LutAt(u.fog_lut_offset, static_cast<int>(i), idx - i));
        for (int c = 0; c < 3; c++)
            prev[c] = u.fog_color[c] * (1 - k) + prev[c] * k;
    }
    for (int c = 0; c < 4; c++)
        out.color[c] = Byte(prev[c]);
    out.depth = depth;
    return out;
}

// ---- the reference: PICA registers, no FSConfig ----
Out Reference(const Regs& regs, const FSUniformData& u, const Pixel& p) {
    Out out;
    using CF = Pica::FramebufferRegs::CompareFunc;
    const auto& at = regs.framebuffer.output_merger.alpha_test;
    const CF func = at.enable ? at.func.Value() : CF::Always;
    const auto mode = regs.rasterizer.scissor_test.mode.Value();
    const bool inside = p.x >= u.scissor_x1 && p.y >= u.scissor_y1 && p.x < u.scissor_x2 &&
                        p.y < u.scissor_y2;
    if (mode == Pica::RasterizerRegs::ScissorMode::Include)
        out.discard |= !inside;
    else if (mode != Pica::RasterizerRegs::ScissorMode::Disabled)
        out.discard |= inside;
    out.depth = (-2.0f * p.z + 1.0f) * u.depth_scale + u.depth_offset;
    if (regs.rasterizer.depthmap_enable == Pica::RasterizerRegs::DepthBuffering::WBuffering)
        out.depth /= p.inv_w;

    const auto& L = regs.lighting;
    V4 pfc{}, sfc{};
    if (!L.disable) {
        using LR = Pica::LightingRegs;
        const auto& c0 = L.config0;
        if (c0.bump_mode != LR::LightingBumpMode::None)
            out.bump = static_cast<u32>(c0.bump_mode.Value()) | c0.bump_selector << 2 |
                       (c0.bump_mode == LR::LightingBumpMode::NormalMap ? (c0.disable_bump_renorm ? 0 : 1) << 4 : 0);
        const u32 cfg = static_cast<u32>(c0.config.Value()); // 0-6 as the registers, 8 = configuration 7
        // Which tables each lighting configuration reads (3dbrew, GPUREG_LIGHTING_CONFIG0)
        const bool has_d0 = cfg != 1, has_d1 = cfg != 0 && cfg != 1 && cfg != 5,
                   has_sp = cfg != 2 && cfg != 3, has_fr = cfg != 0 && cfg != 2 && cfg != 4,
                   has_rr = cfg != 3, has_rgb = cfg == 4 || cfg == 5 || cfg == 8;
        const u32 count = L.max_light_index + 1;
        V3 diff{}, spec{};
        float diff_a = 1, spec_a = 1, clamp_hl = 1, geo = 1;
        for (u32 i = 0; i < count; i++) {
            const u32 n = regs.reg_array[0x1D9] >> (4 * i) & 7;
            const auto& lc = L.light[n].config;
            const auto& src = u.light_src[n];
            const auto vec = [](const Common::Vec3f& v) { return V3{v.x, v.y, v.z}; };
            const V3 raw = lc.directional ? vec(src.position) : vec(src.position) + p.view;
            const V3 lv = Norm(raw), hv = Norm(p.view) + lv;
            const auto table = [&](u32 id, auto type, bool abs, float scale) {
                float x = 0;
                using In = LR::LightingLutInput;
                switch (type) {
                case In::NH: x = Dot(p.normal, Norm(hv)); break;
                case In::VH: x = Dot(Norm(p.view), Norm(hv)); break;
                case In::NV: x = Dot(p.normal, Norm(p.view)); break;
                case In::LN: x = Dot(lv, p.normal); break;
                case In::SP: x = Dot(lv, vec(src.spot_direction)); break;
                case In::CP: x = cfg == 8 ? Dot(Norm(hv) - p.normal * Dot(p.normal, Norm(hv)), p.tangent) : 0; break;
                default: break;
                }
                // The generator takes two-sidedness from light slot n, not this light (kept as is)
                const bool two = n < count && L.light[regs.reg_array[0x1D9] >> (4 * n) & 7].config.two_sided_diffuse;
                const int off = u.lighting_lut_offset[id / 4][id % 4];
                return scale * (abs ? LutUnsigned(off, two ? std::abs(x) : std::max(x, 0.0f)) : LutSigned(off, x));
            };
            const auto scale = [&](auto s) { return L.lut_scale.GetScale(s); };
            const float ln = Dot(lv, p.normal);
            const float dp = lc.two_sided_diffuse ? std::abs(ln) : std::max(ln, 0.0f);
            if (c0.clamp_highlights)
                clamp_hl = dp > 0 ? 1.0f : 0.0f;
            const float spot = has_sp && !L.IsSpotAttenDisabled(n)
                                   ? table(8 + n, L.lut_input.sp.Value(), !L.abs_lut_input.disable_sp, scale(L.lut_scale.sp))
                                   : 1.0f;
            const int doff = u.lighting_lut_offset[(16 + n) / 4][(16 + n) % 4];
            const float att = L.IsDistAttenDisabled(n)
                                  ? 1.0f
                                  : LutUnsigned(doff, Cl(src.dist_atten_scale * std::sqrt(Dot(raw, raw)) + src.dist_atten_bias));
            if (lc.geometric_factor_0 || lc.geometric_factor_1) {
                geo = Dot(hv, hv);
                geo = geo == 0 ? 0 : std::min(dp / geo, 1.0f);
            }
            const auto& dis = L.config1;
            float d0 = 1, d1 = 1;
            V3 refl{1, 1, 1};
            if (has_d0 && !dis.disable_lut_d0)
                d0 = table(0, L.lut_input.d0.Value(), !L.abs_lut_input.disable_d0, scale(L.lut_scale.d0));
            if (has_d1 && !dis.disable_lut_d1)
                d1 = table(1, L.lut_input.d1.Value(), !L.abs_lut_input.disable_d1, scale(L.lut_scale.d1));
            if (has_rr && !dis.disable_lut_rr)
                refl[0] = table(6, L.lut_input.rr.Value(), !L.abs_lut_input.disable_rr, scale(L.lut_scale.rr));
            refl[1] = refl[2] = refl[0];
            if (has_rgb && !dis.disable_lut_rg)
                refl[1] = table(5, L.lut_input.rg.Value(), !L.abs_lut_input.disable_rg, scale(L.lut_scale.rg));
            if (has_rgb && !dis.disable_lut_rb)
                refl[2] = table(4, L.lut_input.rb.Value(), !L.abs_lut_input.disable_rb, scale(L.lut_scale.rb));
            if (i + 1 == count && has_fr && !dis.disable_lut_fr) {
                const float fr = table(3, L.lut_input.fr.Value(), !L.abs_lut_input.disable_fr, scale(L.lut_scale.fr));
                if (c0.enable_primary_alpha)
                    diff_a = fr;
                if (c0.enable_secondary_alpha)
                    spec_a = fr;
            }
            const V3 s0 = vec(src.specular_0) * (d0 * (lc.geometric_factor_0 ? geo : 1.0f));
            const V3 s1 = refl * vec(src.specular_1) * (d1 * (lc.geometric_factor_1 ? geo : 1.0f));
            diff = diff + (vec(src.diffuse) * dp + vec(src.ambient)) * (att * spot);
            spec = spec + (s0 + s1) * (clamp_hl * att * spot);
        }
        for (int c = 0; c < 3; c++) {
            pfc[c] = Cl(diff[c] + u.lighting_global_ambient[c]);
            sfc[c] = Cl(spec[c]);
        }
        pfc[3] = Cl(diff_a);
        sfc[3] = Cl(spec_a);
    }

    static constexpr u32 stage_reg[6] = {0xC0, 0xC8, 0xD0, 0xD8, 0xF0, 0xF8};
    V4 prev{}, cbuf{}, next;
    for (int c = 0; c < 4; c++)
        next[c] = u.tev_combiner_buffer_color[c];
    for (u32 i = 0; i < 6; i++) {
        // Raw stage words: sources, operands, combiners, (constant), scales
        const u32 src = regs.reg_array[stage_reg[i]], mod = regs.reg_array[stage_reg[i] + 1],
                  ops = regs.reg_array[stage_reg[i] + 2], scl = regs.reg_array[stage_reg[i] + 4];
        const bool dot3a = (ops & 15) == 7;
        const u32 third_c = src >> 8 & 15, third_a = src >> 24 & 15;
        const auto value = [&](u32 s, u32 third) -> V4 {
            if (i == 0 && s == 15)
                s = third; // the first stage has no previous: source 3
            V4 v{};
            switch (s) {
            case 0: for (int c = 0; c < 4; c++) v[c] = Byte(p.primary[c]); break;
            case 1: v = pfc; break;
            case 2: v = sfc; break;
            case 3: if (regs.texturing.texture0.type.Value() != Pica::TexturingRegs::TextureConfig::Disabled) v = p.tex[0]; break;
            case 4: v = p.tex[1]; break;
            case 5: v = p.tex[2]; break;
            case 13: v = cbuf; break;
            case 14: for (int c = 0; c < 4; c++) v[c] = u.const_color[i][c]; break;
            case 15: v = prev; break;
            }
            return v;
        };
        V3 c[3];
        float a[3];
        for (int k = 0; k < 3; k++) {
            const V4 v = value(src >> (4 * k) & 15, third_c);
            const u32 m = mod >> (4 * k) & 15;
            for (int j = 0; j < 3; j++) {
                const float x = m < 2 ? v[j] : m < 4 ? v[3] : m == 4 || m == 5 ? v[0] : m == 8 || m == 9 ? v[1]
                              : m == 12 || m == 13 ? v[2] : 0.0f;
                c[k][j] = m & 1 && !(m == 7 || m == 11 || m == 15) ? 1.0f - x : x;
            }
            const V4 va = value(src >> (16 + 4 * k) & 15, third_a);
            const u32 ma = mod >> (12 + 4 * k) & 7;
            static constexpr int channel[4] = {3, 0, 1, 2};
            a[k] = ma & 1 ? 1.0f - va[channel[ma >> 1]] : va[channel[ma >> 1]];
        }
        const auto combine = [](u32 o, float x, float y, float z) {
            return o == 0 ? x : o == 1 ? x * y : o == 2 ? x + y : o == 3 ? x + y - 0.5f : o == 4 ? x * z + y * (1 - z)
                 : o == 5 ? x - y : o == 8 ? x * y + z : o == 9 ? std::min(x + y, 1.0f) * z : 0.0f;
        };
        const u32 oc = ops & 15, oa = ops >> 16 & 15;
        V4 o;
        for (int j = 0; j < 3; j++)
            o[j] = oc == 6 || oc == 7 ? 4.0f * ((c[0][0] - .5f) * (c[1][0] - .5f) + (c[0][1] - .5f) * (c[1][1] - .5f) +
                                                (c[0][2] - .5f) * (c[1][2] - .5f))
                                      : combine(oc, c[0][j], c[1][j], c[2][j]);
        for (int j = 0; j < 3; j++)
            o[j] = Byte(Cl(o[j]));
        o[3] = dot3a ? o[0] : Byte(Cl(combine(oa, a[0], a[1], a[2])));
        const auto mul = [](u32 s) { return s < 3 ? static_cast<float>(1u << s) : 1.0f; };
        for (int j = 0; j < 4; j++)
            o[j] = Cl(o[j] * mul(j == 3 ? scl >> 16 & 3 : scl & 3));
        // A stage that hands the previous colour on unchanged is skipped by the generator, also as
        // stage 0 (where "previous" would have been source 3): colour stays 0
        const bool pass = (src & 0xF) == 15 && (src >> 16 & 15) == 15 && (mod & 15) == 0 && (mod >> 12 & 7) == 0 &&
                          oc == 0 && oa == 0 && mul(scl & 3) == 1 && mul(scl >> 16 & 3) == 1;
        if (!pass)
            prev = o;
        cbuf = next;
        const u32 update = regs.reg_array[0xE0] >> 8; // rgb 4 bits, alpha 4 bits: stages 0-3
        if (i < 4 && update >> i & 1)
            next[0] = prev[0], next[1] = prev[1], next[2] = prev[2];
        if (i < 4 && update >> (4 + i) & 1)
            next[3] = prev[3];
    }
    const int av = static_cast<int>(prev[3] * 255.0f), r = u.alphatest_ref;
    switch (func) {
    case CF::Never: out.discard = true; break;
    case CF::Always: break;
    case CF::Equal: out.discard |= av != r; break;
    case CF::NotEqual: out.discard |= av == r; break;
    case CF::LessThan: out.discard |= av >= r; break;
    case CF::LessThanOrEqual: out.discard |= av > r; break;
    case CF::GreaterThan: out.discard |= av <= r; break;
    case CF::GreaterThanOrEqual: out.discard |= av < r; break;
    }
    if (regs.texturing.fog_mode == Pica::TexturingRegs::FogMode::Fog) {
        const float idx = regs.texturing.fog_flip ? (1.0f - out.depth) * 128.0f : out.depth * 128.0f;
        const float i = Cl(std::floor(idx), 0, 127);
        const float k = Cl(LutAt(u.fog_lut_offset, static_cast<int>(i), idx - i));
        for (int c = 0; c < 3; c++)
            prev[c] = prev[c] * k + u.fog_color[c] * (1 - k);
    }
    for (int c = 0; c < 4; c++)
        out.color[c] = Byte(prev[c]);
    return out;
}

void RandomRegs(Regs& regs) {
    std::memset(regs.reg_array.data(), 0, sizeof(regs.reg_array));
    auto& a = regs.reg_array;
    const bool wild = R(20) == 0; // now and then features the shader lacks
    regs.framebuffer.output_merger.alpha_test.enable.Assign(R(2));
    a[0x104] = (a[0x104] & 1) | R(8) << 4 | R(256) << 8;
    regs.framebuffer.output_merger.alphablend_enable.Assign(wild || R(2));
    if (wild)
        a[0x101] = R(5) | R(5) << 8 | 0x11110000;
    a[0x65] = R(4);               // scissor mode
    a[0x6D] = R(2);               // W buffer off / on
    regs.texturing.texture0.type.Assign(static_cast<Pica::TexturingRegs::TextureConfig::TextureType>(
        wild ? R(6) : R(6) ? 0 : 5));
    a[0x80] = R(1u << 14);
    for (const u32 t : {0x83u, 0x93u, 0x9Bu})
        a[t] = (a[t] & 0x70000000) | R(8) << 12 | R(8) << 8;
    static constexpr u32 stage_reg[6] = {0xC0, 0xC8, 0xD0, 0xD8, 0xF0, 0xF8};
    static constexpr u32 sources[] = {0, 1, 2, 3, 4, 5, 13, 14, 15, 15, 14, 3};
    static constexpr u32 operations[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 1, 4};
    const u32 active = R(7);
    for (u32 i = 0; i < 6; i++) {
        u32 *s = &a[stage_reg[i]];
        if (i >= active || R(8) == 0) { // pass-through
            s[0] = 0x0F0F0F0F & (R(2) ? ~0u : 0x000F000F), s[1] = s[2] = s[4] = 0;
            s[0] |= 0x000F000F;
            continue;
        }
        const auto src = [&] { return wild && R(4) == 0 ? 6u : sources[R(std::size(sources))]; };
        s[0] = src() | src() << 4 | src() << 8 | src() << 16 | src() << 20 | src() << 24;
        const auto cm = [&] { static constexpr u32 m[] = {0, 1, 2, 3, 4, 5, 8, 9, 12, 13}; return m[R(10)]; };
        s[1] = cm() | cm() << 4 | cm() << 8 | R(8) << 12 | R(8) << 16 | R(8) << 20;
        u32 ao = operations[R(std::size(operations))];
        if (ao == 6 || ao == 7)
            ao = 0;
        s[2] = operations[R(std::size(operations))] | ao << 16;
        s[4] = R(3) | R(3) << 16;
    }
    a[0xE0] = (wild && R(3) == 0 ? 7 : R(2) ? 5 : 0) | R(256) << 8 | R(2) << 16;
    if (R(3) == 0) {
        a[0x18F] = 1; // lighting off
        return;
    }
    a[0x1C2] = wild ? R(4) : R(2); // lights - 1
    static constexpr u32 configs[] = {0, 1, 2, 3, 4, 5, 6, 8};
    a[0x1C3] = (wild && R(4) == 0) | R(4) << 2 | configs[R(8)] << 4 | (R(2) ? 0 : R(3) << 28) | R(3) << 22 |
               R(2) << 27 | R(2) << 30;
    a[0x1C4] = rng();
    a[0x1D0] = rng() & 0x02222222;
    const auto in = [] { return R(6); };
    a[0x1D1] = in() | in() << 4 | in() << 8 | in() << 12 | in() << 16 | in() << 20 | in() << 24;
    const auto sc = [] { static constexpr u32 s[] = {0, 1, 2, 3, 6, 7}; return s[R(6)]; };
    a[0x1D2] = sc() | sc() << 4 | sc() << 8 | sc() << 12 | sc() << 16 | sc() << 20 | sc() << 24;
    for (u32 i = 0; i < 8; i++) {
        a[0x1D9] |= ((R(4) ? i : R(8)) & 7) << (4 * i);
        a[0x140 + 16 * i + 9] = R(16);
    }
}

// Does the configuration use something the general shader lacks? From the registers
bool NeedsMore(const Regs& regs, bool* sure) {
    *sure = true;
    const auto& om = regs.framebuffer.output_merger;
    if (regs.framebuffer.IsShadowRendering() || regs.texturing.fog_mode == Pica::TexturingRegs::FogMode::Gas)
        return true;
    const auto minmax = [](auto eq) { return static_cast<u32>(eq) >= 3; };
    if (om.alphablend_enable && (minmax(om.alpha_blending.blend_equation_rgb.Value()) ||
                                 minmax(om.alpha_blending.blend_equation_a.Value())))
        return true;
    if (!regs.lighting.disable && (regs.lighting.config0.enable_shadow || regs.lighting.max_light_index + 1 > 2))
        return true;
    *sure = false; // texture 0 of another type and proctex depend on whether a stage reads them
    return false;
}

FSUniformData RandomUniforms() {
    FSUniformData u;
    std::memset(static_cast<void*>(&u), 0, sizeof(u));
    u.alphatest_ref = R(256);
    u.depth_scale = F(-1, 1), u.depth_offset = F(0, 1);
    u.scissor_x1 = R(200), u.scissor_y1 = R(120), u.scissor_x2 = u.scissor_x1 + R(200), u.scissor_y2 = u.scissor_y1 + R(120);
    for (u32 i = 0; i < 24; i++)
        u.lighting_lut_offset[i / 4][i % 4] = static_cast<int>(i * 128 + 5 * i); // distinct
    u.fog_lut_offset = 3500;
    const auto v3 = [](auto& v, float lo, float hi) { v.x = F(lo, hi), v.y = F(lo, hi), v.z = F(lo, hi); };
    v3(u.fog_color, 0, 1);
    v3(u.lighting_global_ambient, 0, .2f);
    for (auto& l : u.light_src) {
        v3(l.specular_0, 0, .6f), v3(l.specular_1, 0, .6f), v3(l.diffuse, 0, .6f), v3(l.ambient, 0, .2f);
        v3(l.position, -2, 2), v3(l.spot_direction, -1, 1);
        l.dist_atten_bias = F(0, .5f), l.dist_atten_scale = F(0, .5f);
    }
    for (auto& c : u.const_color)
        c.x = F(0, 1), c.y = F(0, 1), c.z = F(0, 1), c.w = F(0, 1);
    auto& b = u.tev_combiner_buffer_color;
    b.x = F(0, 1), b.y = F(0, 1), b.z = F(0, 1), b.w = F(0, 1);
    return u;
}

Pixel RandomPixel() {
    Pixel p;
    const auto color = [](V4& v) { for (float& x : v.v) x = R(256) / 255.0f; };
    color(p.primary);
    for (auto& t : p.tex)
        color(t);
    const auto dir = [] { return Norm({F(-1, 1), F(-1, 1), F(.1f, 1)}); };
    p.normal = dir(), p.tangent = dir(), p.view = dir() * F(.5f, 3);
    p.x = F(0, 400), p.y = F(0, 240), p.z = F(0, 1), p.inv_w = F(.2f, 2);
    return p;
}

using Mutant = std::function<void(const FSConfig&, const FSUniformData&, u32*)>;
struct Result {
    u64 configs = 0, pixels = 0, bad = 0, uncovered = 0, cover_bad = 0;
};

Result Run(u32 configs, const Mutant& mutant, bool report) {
    Result r;
    auto regs = std::make_unique<Regs>();
    lut.resize(4096);
    for (auto& [v, d] : lut)
        v = F(0, 1), d = F(-.1f, .1f);
    for (u32 n = 0; n < configs; n++) {
        RandomRegs(*regs);
        const FSConfig config{*regs};
        bool sure;
        const bool more = NeedsMore(*regs, &sure);
        if (const char* why = Unsupported(config)) {
            r.uncovered++;
            if (!more && std::strncmp(why, "tex0", 4) != 0 && std::strcmp(why, "proctex") != 0)
                r.cover_bad++;
            continue;
        }
        if (more && sure) {
            r.cover_bad++;
            continue;
        }
        r.configs++;
        const FSUniformData u = RandomUniforms();
        u32 words[kBlockWords];
        Fill(config, &u, words);
        if (mutant)
            mutant(config, u, words);
        const int variant = Pick(config);
        for (u32 k = 0; k < 8; k++) {
            const Pixel p = RandomPixel();
            const Out g = General(words, u, p, variant), ref = Reference(*regs, u, p);
            r.pixels++;
            bool same = g.discard == ref.discard && std::abs(g.depth - ref.depth) <= 1e-5f * (1 + std::abs(ref.depth)) &&
                        g.bump == ref.bump;
            for (int c = 0; c < 4 && !ref.discard; c++)
                same &= std::abs(g.color[c] - ref.color[c]) <= 1.01f / 255.0f; // (rounding at .5)
            if (!same && report && r.bad < 5)
                std::printf("bad config %u variant %d lights %d stages %d: %.3f %.3f %.3f %.3f d%d / %.3f %.3f %.3f %.3f d%d bump %x/%x\n",
                            n, variant, Lights(config), ActiveStages(config), g.color[0], g.color[1], g.color[2],
                            g.color[3], g.discard, ref.color[0], ref.color[1], ref.color[2], ref.color[3], ref.discard,
                            g.bump, ref.bump);
            r.bad += !same;
        }
    }
    return r;
}

constexpr int Stage(int i) { return 16 + i * kStageVec4 * 4; }
constexpr int Light(int i) { return 16 + kStages * kStageVec4 * 4 + i * kLightVec4 * 4; }

} // namespace

static int Run(int argc, char** argv) {
    const u32 configs = argc > 1 ? std::atoi(argv[1]) : 200000;
    const Result r = Run(configs, {}, true);
    const std::pair<const char*, Mutant> mutants[] = {
        {"stage 0 previous not source 3", [](const FSConfig& c, const FSUniformData&, u32* w) {
             if (static_cast<u32>(Pica::TexturingRegs::TevStageConfig(c.texture.tev_stages[0]).color_source1.Value()) == 15)
                 w[Stage(0)] = 9; }},
        {"alpha sources from the colour sources", [](auto&, auto&, u32* w) { for (int i = 0; i < 6; i++) w[Stage(i) + 5] = w[Stage(i) + 1]; }},
        {"alpha modifier without invert", [](auto&, auto&, u32* w) { for (int i = 0; i < 6; i++) w[Stage(i) + 13] &= ~1u; }},
        {"combiner buffer: rgb and alpha masks swapped", [](auto&, auto&, u32* w) { for (int i = 0; i < 6; i++) { u32& f = w[Stage(i) + 3]; f = (f & 1) | (f & 2) << 1 | (f & 4) >> 1; } }},
        {"scale 4 as 2", [](auto&, auto&, u32* w) { for (int i = 0; i < 6; i++) if (w[Stage(i) + 18] == 4) w[Stage(i) + 18] = 2; }},
        {"Dot3_RGBA alpha from the alpha combiner", [](auto&, auto&, u32* w) { for (int i = 0; i < 6; i++) if (w[Stage(i) + 17] == 11) w[Stage(i) + 17] = 0; }},
        {"alpha test < as <=", [](auto&, auto&, u32* w) { if (w[0] == 4) w[0] = 5; }},
        {"scissor exclude as include", [](auto&, auto&, u32* w) { if (w[1] == 1) w[1] = 2; }},
        {"fog flip lost", [](auto&, auto&, u32* w) { w[4] = 0; }},
        {"W buffering lost", [](auto&, auto&, u32* w) { w[2] = 0; }},
        {"light uniforms by slot, not light number", [](const FSConfig& c, const FSUniformData& u, u32* w) { if (Lights(c)) std::memcpy(&w[Light(0) + 36], &u.light_src[0].diffuse, 12); }},
        {"spot table of light 0 for every light", [](auto& c, const FSUniformData& u, u32* w) { for (int i = 0; i < Lights(c); i++) if (static_cast<s32>(w[Light(i) + 6]) >= 0) w[Light(i) + 6] = u.lighting_lut_offset[2][0]; }},
        {"reflection green / blue tables swapped", [](auto& c, auto&, u32* w) { for (int i = 0; i < Lights(c); i++) std::swap(w[Light(i) + 9], w[Light(i) + 10]); }},
        {"two-sided table input as one-sided", [](auto& c, auto&, u32* w) { for (int i = 0; i < Lights(c); i++) for (int k = 12; k < 19; k++) if (w[Light(i) + k] >> 3 == 2) w[Light(i) + k] -= 8; }},
        {"fresnel from the first light", [](const FSConfig& c, auto&, u32* w) { if (Lights(c) == 2) std::swap(w[Light(0) + 3], w[Light(1) + 3]); }},
        {"geometric factor 1 as 0", [](auto& c, auto&, u32* w) { for (int i = 0; i < Lights(c); i++) if (w[Light(i) + 2] == 2) w[Light(i) + 2] = 1; }},
        {"table scale of d1 from d0", [](auto& c, auto&, u32* w) { for (int i = 0; i < Lights(c); i++) w[Light(i) + 21] = w[Light(i) + 20]; }},
        {"bump renormalisation inverted", [](auto&, auto&, u32* w) { w[14] ^= 1; }},
        {"disabled texture 0 still sampled", [](const FSConfig& c, auto&, u32* w) { if (c.texture.texture0_type == Pica::TexturingRegs::TextureConfig::Disabled) { w[6] |= 1; for (int i = 0; i < 6; i++) for (int k = 0; k < 7; k++) if (k != 3 && w[Stage(i) + k] == 6) w[Stage(i) + k] = 3; } }},
    };
    int caught = 0;
    for (const auto& [name, mutant] : mutants) {
        const u64 bad = Run(std::min(configs, 20000u), mutant, false).bad;
        caught += bad != 0;
        std::printf("mutant %-48s %s (%llu pixels)\n", name, bad ? "caught" : "MISSED", static_cast<unsigned long long>(bad));
    }
    std::printf("result standin configs=%llu pixels=%llu bad=%llu uncovered=%llu cover_bad=%llu mutants_caught=%d/%zu\n",
                static_cast<unsigned long long>(r.configs), static_cast<unsigned long long>(r.pixels),
                static_cast<unsigned long long>(r.bad), static_cast<unsigned long long>(r.uncovered),
                static_cast<unsigned long long>(r.cover_bad), caught, std::size(mutants));
    return r.bad || r.cover_bad || caught != static_cast<int>(std::size(mutants));
}

TEST_CASE("gx2 stand-in: decoded state shades as the PICA rules, mutants caught", "[gx2][standin]") {
    char name[] = "standin", configs[] = "200000";
    char* argv[] = {name, configs};
    REQUIRE(Run(2, argv) == 0);
}
