// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The general pixel shaders (pixel/standin.h): coverage, variant, the configuration block decoded on
// the CPU, and their GLSL. From gxlab citra-kub guests/3ds/kub/kubcfg.cpp (console run kubcv).
// After any change to the GLSL: regenerate pixel/standin_ps.inc (wiiu/tests/host/tools/standin_gen.cpp).

#include "video_core/renderer_gx2/pixel/standin.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/pica_fs_config.h"
#include "video_core/shader/generator/shader_uniforms.h"

namespace GX2::Standin {

using namespace Pica;
using Pica::Shader::FSConfig;
using TevStage = TexturingRegs::TevStageConfig;
using Src = TevStage::Source;

const Pica::Shader::Profile &GxProfile() {
    static Pica::Shader::Profile p = [] {
        Pica::Shader::Profile q{};
        q.has_minus_one_to_one_range = 1;
        q.has_logic_op = 1;
        q.has_lut_textures_2d = 1;
        q.use_hardware_texture_lod = 1;
        return q;
    }();
    return p;
}

namespace {

FSConfig Applied(const FSConfig &c) {
    FSConfig a = c;
    a.ApplyProfile(GxProfile());
    return a;
}

bool PassThrough(const TevStage &s) {  // glsl_fs_shader_gen.cpp IsPassThroughTevStage
    return s.color_op == TevStage::Operation::Replace && s.alpha_op == TevStage::Operation::Replace &&
           s.color_source1 == Src::Previous && s.alpha_source1 == Src::Previous &&
           s.color_modifier1 == TevStage::ColorModifier::SourceColor && s.alpha_modifier1 == TevStage::AlphaModifier::SourceAlpha &&
           s.GetColorMultiplier() == 1 && s.GetAlphaMultiplier() == 1;
}

int Active(const FSConfig &c) {
    int n = 0;
    for (int i = 0; i < kStages; i++)
        if (!PassThrough(c.texture.tev_stages[i])) n = i + 1;
    return n;
}

// the 6 sources of a stage after the stage-0 "Previous -> source 3" rule (AppendColorModifier / AppendAlphaModifier)
void StageSources(const TevStage &s, int index, Src out[6]) {
    const Src c[3] = {s.color_source1, s.color_source2, s.color_source3}, a[3] = {s.alpha_source1, s.alpha_source2, s.alpha_source3};
    for (int k = 0; k < 3; k++) {
        out[k] = index == 0 && c[k] == Src::Previous ? s.color_source3.Value() : c[k];
        out[3 + k] = index == 0 && a[k] == Src::Previous ? s.alpha_source3.Value() : a[k];
    }
}

bool LightingOn(const FSConfig &c) { return c.lighting.enable != 0; }

// texture units 0-3 a config reads (TEV sources of the active stages, bump map)
uint32_t UnitsRead(const FSConfig &c) {
    uint32_t m = 0;
    const int n = Active(c);
    for (int i = 0; i < n; i++) {
        const TevStage s = c.texture.tev_stages[i];
        if (PassThrough(s)) continue;
        Src src[6];
        StageSources(s, i, src);
        const bool dot3a = s.color_op == TevStage::Operation::Dot3_RGBA;
        for (int k = 0; k < (dot3a ? 3 : 6); k++) {
            const uint32_t v = (uint32_t)src[k];
            if (v >= 3 && v <= 6) m |= 1u << (v - 3);
        }
    }
    if (LightingOn(c) && c.lighting.bump_mode != LightingRegs::LightingBumpMode::None) m |= 1u << c.lighting.bump_selector;
    return m;
}

int SrcCode(Src s, const FSConfig &c) {  // 0 rpc, 1 pfc, 2 sfc, 3-5 tex0-2, 6 zero, 7 combiner buffer, 8 const, 9 previous
    switch (s) {
    case Src::PrimaryColor: return 0;
    case Src::PrimaryFragmentColor: return 1;
    case Src::SecondaryFragmentColor: return 2;
    case Src::Texture0: return c.texture.texture0_type == TexturingRegs::TextureConfig::Disabled ? 6 : 3;
    case Src::Texture1: return 4;
    case Src::Texture2: return 5;
    case Src::PreviousBuffer: return 7;
    case Src::Constant: return 8;
    case Src::Previous: return 9;
    default: return 6;  // Texture3 (proctex off: vec4(0)), unknown: vec4(0)
    }
}
int CModCode(TevStage::ColorModifier m) {  // sel * 2 + invert; sel 0 rgb, 1 aaa, 2 rrr, 3 ggg, 4 bbb, 5 zero
    const uint32_t v = (uint32_t)m;
    switch (v) {
    case 0: case 1: return 0 * 2 + (v & 1);
    case 2: case 3: return 1 * 2 + (v & 1);
    case 4: case 5: return 2 * 2 + (v & 1);
    case 8: case 9: return 3 * 2 + (v & 1);
    case 12: case 13: return 4 * 2 + (v & 1);
    default: return 5 * 2;
    }
}
int AModCode(TevStage::AlphaModifier m) {  // channel * 2 + invert; channel 0 r, 1 g, 2 b, 3 a
    const uint32_t v = (uint32_t)m;
    static const int ch[4] = {3, 0, 1, 2};  // SourceAlpha, SourceRed, SourceGreen, SourceBlue
    return ch[(v >> 1) & 3] * 2 + (v & 1);
}
int COpCode(TevStage::Operation o) {
    const uint32_t v = (uint32_t)o;
    return v == 7 ? 6 : v <= 9 ? (int)v : 10;
}
int AOpCode(TevStage::Operation alphaOp, TevStage::Operation colorOp) {
    if (colorOp == TevStage::Operation::Dot3_RGBA) return 11;  // alpha = colour output .r
    const uint32_t v = (uint32_t)alphaOp;
    return (v == 6 || v == 7 || v > 9) ? 10 : (int)v;
}

int LutCode(LightingRegs::LightingLutInput type, bool abs, bool twoSided, const FSConfig &c) {
    int t = (int)type;
    if (t == 5 && c.lighting.config != LightingRegs::LightingConfig::Config7) t = 6;
    if (t > 6) t = 6;
    return t | (abs ? (twoSided ? 2 : 1) : 0) << 3;
}

void PutF(uint32_t *w, float f) { memcpy(w, &f, 4); }

}  // namespace

int ActiveStages(const FSConfig &c) { return Active(c); }
int Lights(const FSConfig &c) { return LightingOn(c) ? (int)c.lighting.src_num.Value() : 0; }

const char *Unsupported(const FSConfig &c0) {
    FSConfig c = Applied(c0);
    if (c.framebuffer.shadow_rendering) return "shadow_rendering";
    if (c.texture.fog_mode == TexturingRegs::FogMode::Gas) return "gas";
    if (c.framebuffer.requested_rgb_blend.RequiresMinMaxEmulation() || c.framebuffer.requested_alpha_blend.RequiresMinMaxEmulation())
        return "blend_minmax";
    const auto lo = c.framebuffer.logic_op.Value();
    if (lo == FramebufferRegs::LogicOp::Clear || lo == FramebufferRegs::LogicOp::Set || lo == FramebufferRegs::LogicOp::CopyInverted)
        return "logic_op";
    const uint32_t units = UnitsRead(c);
    const auto t0 = c.texture.texture0_type.Value();
    if ((units & 1) && t0 != TexturingRegs::TextureConfig::Texture2D && t0 != TexturingRegs::TextureConfig::Disabled)
        return t0 == TexturingRegs::TextureConfig::TextureCube ? "tex0_cube" : t0 == TexturingRegs::TextureConfig::Projection2D ? "tex0_proj" : "tex0_shadow";
    if ((units & 8) && c.proctex.enable) return "proctex";
    if (LightingOn(c)) {
        if (c.lighting.enable_shadow) return "light_shadow";
        if (c.lighting.src_num > kLights) return "lights>2";
    }
    return nullptr;
}

int Pick(const FSConfig &c) {
    const int n = Active(c);
    return (n <= 2 ? 0 : n <= 4 ? 2 : 4) + (LightingOn(c) ? 1 : 0);
}

void Fill(const FSConfig &c0, const void *fsUniformData, uint32_t out[kBlockWords]) {
    const FSConfig c = Applied(c0);
    const auto &fs = *static_cast<const Pica::Shader::Generator::FSUniformData *>(fsUniformData);
    memset(out, 0, sizeof(uint32_t) * kBlockWords);
    int32_t *w = reinterpret_cast<int32_t *>(out);
    // 0 k_misc: alpha func, scissor (0 off, 1 exclude, 2 include), W buffering, fog on
    w[0] = (int)c.framebuffer.alpha_test_func.Value();
    const uint32_t sm = (uint32_t)c.framebuffer.scissor_test_mode.Value();
    w[1] = sm == 0 ? 0 : sm == 3 ? 2 : 1;
    w[2] = c.framebuffer.depthmap_enable == RasterizerRegs::DepthBuffering::WBuffering;
    w[3] = c.texture.fog_mode == TexturingRegs::FogMode::Fog;
    // 1 k_misc2: fog flip, tex2 uses coord1, units sampled (bits 0-2), lights
    const uint32_t units = UnitsRead(c);
    const bool t0on = c.texture.texture0_type == TexturingRegs::TextureConfig::Texture2D;
    w[4] = c.texture.fog_flip;
    w[5] = c.texture.texture2_use_coord1;
    w[6] = (int)(units & (t0on ? 7u : 6u));
    w[7] = Lights(c);
    // 2 k_border: border s | t << 1 per unit
    for (int u = 0; u < 3; u++) w[8 + u] = c.texture.texture_border_color[u].enable_s | c.texture.texture_border_color[u].enable_t << 1;
    // 3 k_lit: bump mode, bump selector, renorm, clamp highlights
    if (LightingOn(c)) {
        w[12] = (int)c.lighting.bump_mode.Value();
        w[13] = (int)c.lighting.bump_selector.Value();
        w[14] = c.lighting.bump_renorm;
        w[15] = c.lighting.clamp_highlights;
    }
    // stages
    for (int i = 0; i < kStages; i++) {
        int32_t *s = w + 16 + i * kStageVec4 * 4;
        const TevStage st = c.texture.tev_stages[i];
        Src src[6];
        StageSources(st, i, src);
        for (int k = 0; k < 3; k++) {
            s[k] = SrcCode(src[k], c);
            s[4 + k] = SrcCode(src[3 + k], c);
        }
        s[3] = (PassThrough(st) || i >= Active(c) ? 1 : 0) | (c.TevStageUpdatesCombinerBufferColor(i) ? 2 : 0) |
               (c.TevStageUpdatesCombinerBufferAlpha(i) ? 4 : 0);
        s[8] = CModCode(st.color_modifier1);
        s[9] = CModCode(st.color_modifier2);
        s[10] = CModCode(st.color_modifier3);
        s[12] = AModCode(st.alpha_modifier1);
        s[13] = AModCode(st.alpha_modifier2);
        s[14] = AModCode(st.alpha_modifier3);
        s[16] = COpCode(st.color_op);
        s[17] = AOpCode(st.alpha_op, st.color_op);
        s[18] = (int)st.GetColorMultiplier();
        s[19] = (int)st.GetAlphaMultiplier();
    }
    // lights
    if (!LightingOn(c)) return;
    const auto &L = c.lighting;
    using LS = LightingRegs::LightingSampler;
    auto ok = [&](LS s) { return LightingRegs::IsLightingSamplerSupported(L.config, s); };
    auto off = [&](uint32_t sampler) { return fs.lighting_lut_offset[sampler / 4][sampler % 4]; };
    for (int i = 0; i < (int)L.src_num && i < kLights; i++) {
        int32_t *l = w + 16 + kStages * kStageVec4 * 4 + i * kLightVec4 * 4;
        uint32_t *lu = reinterpret_cast<uint32_t *>(l);
        const auto &lc = L.lights[i];
        const uint32_t num = lc.num;
        const bool two = L.lights[num].two_sided_diffuse;  // get_lut_value indexes lights[] by the light number
        const auto &src = fs.light_src[num];
        l[0] = lc.directional;
        l[1] = lc.two_sided_diffuse;
        l[2] = lc.geometric_factor_0 | lc.geometric_factor_1 << 1;
        l[3] = (i == (int)L.src_num - 1 && L.lut_fr.enable && ok(LS::Fresnel)) ? (L.enable_primary_alpha | L.enable_secondary_alpha << 1) : 0;
        // off0 d0 d1 sp fr, off1 rr rg rb da
        l[4] = L.lut_d0.enable && ok(LS::Distribution0) ? off(0) : -1;
        l[5] = L.lut_d1.enable && ok(LS::Distribution1) ? off(1) : -1;
        l[6] = lc.spot_atten_enable && ok(LS::SpotlightAttenuation) ? off(8 + num) : -1;
        l[7] = off(3);
        l[8] = L.lut_rr.enable && ok(LS::ReflectRed) ? off(6) : -1;
        l[9] = L.lut_rg.enable && ok(LS::ReflectGreen) ? off(5) : -1;
        l[10] = L.lut_rb.enable && ok(LS::ReflectBlue) ? off(4) : -1;
        l[11] = lc.dist_atten_enable ? off(16 + num) : -1;
        l[12] = LutCode(L.lut_d0.type, L.lut_d0.abs_input, two, c);
        l[13] = LutCode(L.lut_d1.type, L.lut_d1.abs_input, two, c);
        l[14] = LutCode(L.lut_sp.type, L.lut_sp.abs_input, two, c);
        l[15] = LutCode(L.lut_fr.type, L.lut_fr.abs_input, two, c);
        l[16] = LutCode(L.lut_rr.type, L.lut_rr.abs_input, two, c);
        l[17] = LutCode(L.lut_rg.type, L.lut_rg.abs_input, two, c);
        l[18] = LutCode(L.lut_rb.type, L.lut_rb.abs_input, two, c);
        PutF(lu + 20, L.lut_d0.GetScale());
        PutF(lu + 21, L.lut_d1.GetScale());
        PutF(lu + 22, L.lut_sp.GetScale());
        PutF(lu + 23, L.lut_fr.GetScale());
        PutF(lu + 24, L.lut_rr.GetScale());
        PutF(lu + 25, L.lut_rg.GetScale());
        PutF(lu + 26, L.lut_rb.GetScale());
        const Common::Vec3f *v[6] = {&src.specular_0, &src.specular_1, &src.diffuse, &src.ambient, &src.position, &src.spot_direction};
        for (int k = 0; k < 6; k++)
            for (int j = 0; j < 3; j++) PutF(lu + 28 + 4 * k + j, (*v[k])[j]);
        PutF(lu + 52, src.dist_atten_scale);
        PutF(lu + 53, src.dist_atten_bias);
    }
}

namespace {

const char *kUberHeader = R"(
in vec4 primary_color;
in vec2 texcoord0;
in vec2 texcoord1;
in vec2 texcoord2;
in float texcoord0_w;
in vec4 normquat;
in vec3 view;
layout (location = 0) out vec4 color;

#define NUM_TEV_STAGES 6
#define NUM_LIGHTS 8
#define NUM_LIGHTING_SAMPLERS 24
struct LightSrc {
    vec3 specular_0;
    vec3 specular_1;
    vec3 diffuse;
    vec3 ambient;
    vec3 position;
    vec3 spot_direction;
    float dist_atten_bias;
    float dist_atten_scale;
};
layout (binding = 2, std140) uniform fs_data {
    int framebuffer_scale;
    int alphatest_ref;
    float depth_scale;
    float depth_offset;
    float shadow_bias_constant;
    float shadow_bias_linear;
    int scissor_x1;
    int scissor_y1;
    int scissor_x2;
    int scissor_y2;
    int fog_lut_offset;
    int proctex_noise_lut_offset;
    int proctex_color_map_offset;
    int proctex_alpha_map_offset;
    int proctex_lut_offset;
    int proctex_diff_lut_offset;
    float proctex_bias;
    int shadow_texture_bias;
    ivec4 lighting_lut_offset[NUM_LIGHTING_SAMPLERS / 4];
    vec3 fog_color;
    vec2 proctex_noise_f;
    vec2 proctex_noise_a;
    vec2 proctex_noise_p;
    vec3 lighting_global_ambient;
    LightSrc light_src[NUM_LIGHTS];
    vec4 const_color[NUM_TEV_STAGES];
    vec4 tev_combiner_buffer_color;
    vec3 tex_lod_bias;
    vec4 tex_border_color[3];
    vec4 blend_color;
};
// the fixed-function state decoded on the CPU (Fill)
struct KubStage { ivec4 csrc; ivec4 asrc; ivec4 cmod; ivec4 amod; ivec4 op; };
struct KubLight { ivec4 f; ivec4 off0; ivec4 off1; ivec4 in0; ivec4 in1; vec4 sc0; vec4 sc1;
                  vec4 spec0; vec4 spec1; vec4 diffuse; vec4 ambient; vec4 position; vec4 spot; vec4 atten; };
layout (binding = 3, std140) uniform kub_cfg {
    ivec4 k_misc;
    ivec4 k_misc2;
    ivec4 k_border;
    ivec4 k_lit;
    KubStage k_st[6];
    KubLight k_l[2];
};
layout(binding = 3) uniform sampler2D texture_buffer_lut_lf;
#define lut_fetch(lut, i) texelFetch(lut, ivec2((i) & 1023, (i) >> 10), 0)
layout(binding = 0) uniform sampler2D tex0;
layout(binding = 1) uniform sampler2D tex1;
layout(binding = 2) uniform sampler2D tex2;

vec3 quaternion_rotate(vec4 q, vec3 v) {
    return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v);
}
float byteround(float x) { return round(x * 255.0) * (1.0 / 255.0); }
vec3 byteround(vec3 x) { return round(x * 255.0) * (1.0 / 255.0); }
vec4 byteround(vec4 x) { return round(x * 255.0) * (1.0 / 255.0); }

vec4 kTex0() {
    if ((k_border.x & 1) != 0 && (texcoord0.x < 0.0 || texcoord0.x > 1.0)) return tex_border_color[0];
    if ((k_border.x & 2) != 0 && (texcoord0.y < 0.0 || texcoord0.y > 1.0)) return tex_border_color[0];
    return texture(tex0, texcoord0, tex_lod_bias[0]);
}
vec4 kTex1() {
    if ((k_border.y & 1) != 0 && (texcoord1.x < 0.0 || texcoord1.x > 1.0)) return tex_border_color[1];
    if ((k_border.y & 2) != 0 && (texcoord1.y < 0.0 || texcoord1.y > 1.0)) return tex_border_color[1];
    return texture(tex1, texcoord1, tex_lod_bias[1]);
}
vec4 kTex2() {
    vec2 tc = k_misc2.y != 0 ? texcoord1 : texcoord2;
    if ((k_border.z & 1) != 0 && (tc.x < 0.0 || tc.x > 1.0)) return tex_border_color[2];
    if ((k_border.z & 2) != 0 && (tc.y < 0.0 || tc.y > 1.0)) return tex_border_color[2];
    return texture(tex2, tc, tex_lod_bias[2]);
}

vec4 kSrc(int s, vec4 rpc, vec4 pfc, vec4 sfc, vec4 t0, vec4 t1, vec4 t2, vec4 cbuf, vec4 kc, vec4 prev) {
    if (s == 9) return prev;
    if (s == 3) return t0;
    if (s == 0) return rpc;
    if (s == 8) return kc;
    if (s == 4) return t1;
    if (s == 7) return cbuf;
    if (s == 1) return pfc;
    if (s == 2) return sfc;
    if (s == 5) return t2;
    return vec4(0.0);
}
vec3 kCMod(int m, vec4 v) {
    int sel = m >> 1;
    vec3 r = sel == 0 ? v.rgb : sel == 1 ? v.aaa : sel == 2 ? v.rrr : sel == 3 ? v.ggg : sel == 4 ? v.bbb : vec3(0.0);
    return (m & 1) != 0 ? vec3(1.0) - r : r;
}
float kAMod(int m, vec4 v) {
    int ch = m >> 1;
    float r = ch == 0 ? v.r : ch == 1 ? v.g : ch == 2 ? v.b : v.a;
    return (m & 1) != 0 ? 1.0 - r : r;
}
vec3 kCOp(int op, vec3 a, vec3 b, vec3 c) {
    vec3 r;
    if (op == 0) r = a;
    else if (op == 1) r = a * b;
    else if (op == 2) r = a + b;
    else if (op == 3) r = a + b - vec3(0.5);
    else if (op == 4) r = mix(b, a, c);
    else if (op == 5) r = a - b;
    else if (op == 6) r = vec3(dot(a - vec3(0.5), b - vec3(0.5)) * 4.0);
    else if (op == 8) r = fma(a, b, c);
    else if (op == 9) r = min(a + b, vec3(1.0)) * c;
    else r = vec3(0.0);
    return clamp(r, vec3(0.0), vec3(1.0));
}
float kAOp(int op, float a, float b, float c) {
    float r;
    if (op == 0) r = a;
    else if (op == 1) r = a * b;
    else if (op == 2) r = a + b;
    else if (op == 3) r = a + b - 0.5;
    else if (op == 4) r = mix(b, a, c);
    else if (op == 5) r = a - b;
    else if (op == 8) r = fma(a, b, c);
    else if (op == 9) r = min(a + b, 1.0) * c;
    else r = 0.0;
    return clamp(r, 0.0, 1.0);
}
void kStage(KubStage st, vec4 kc, vec4 rpc, vec4 pfc, vec4 sfc, vec4 t0, vec4 t1, vec4 t2,
            inout vec4 cout, inout vec4 cbuf, inout vec4 ncbuf) {
    if ((st.csrc.w & 1) == 0) {
        vec3 c1 = kCMod(st.cmod.x, kSrc(st.csrc.x, rpc, pfc, sfc, t0, t1, t2, cbuf, kc, cout));
        vec3 c2 = kCMod(st.cmod.y, kSrc(st.csrc.y, rpc, pfc, sfc, t0, t1, t2, cbuf, kc, cout));
        vec3 c3 = kCMod(st.cmod.z, kSrc(st.csrc.z, rpc, pfc, sfc, t0, t1, t2, cbuf, kc, cout));
        vec3 co = byteround(kCOp(st.op.x, c1, c2, c3));
        float ao;
        if (st.op.y == 11) {
            ao = co[0];
        } else {
            float a1 = kAMod(st.amod.x, kSrc(st.asrc.x, rpc, pfc, sfc, t0, t1, t2, cbuf, kc, cout));
            float a2 = kAMod(st.amod.y, kSrc(st.asrc.y, rpc, pfc, sfc, t0, t1, t2, cbuf, kc, cout));
            float a3 = kAMod(st.amod.z, kSrc(st.asrc.z, rpc, pfc, sfc, t0, t1, t2, cbuf, kc, cout));
            ao = byteround(kAOp(st.op.y, a1, a2, a3));
        }
        cout = vec4(clamp(co * float(st.op.z), vec3(0.0), vec3(1.0)), clamp(ao * float(st.op.w), 0.0, 1.0));
    }
    cbuf = ncbuf;
    if ((st.csrc.w & 2) != 0) ncbuf.rgb = cout.rgb;
    if ((st.csrc.w & 4) != 0) ncbuf.a = cout.a;
}
)";

const char *kUberLighting = R"(
float kLutLook(int off, int index, float delta) {
    vec2 entry = lut_fetch(texture_buffer_lut_lf, off + index).rg;
    return entry.r + entry.g * delta;
}
float kLutU(int off, float pos) {
    int index = int(clamp(floor(pos * 256.0), 0.f, 255.f));
    float delta = pos * 256.0 - float(index);
    return kLutLook(off, index, delta);
}
float kLutS(int off, float pos) {
    int index = int(clamp(floor(pos * 128.0), -128.f, 127.f));
    float delta = pos * 128.0 - float(index);
    if (index < 0) index += 256;
    return kLutLook(off, index, delta);
}
float kLutVal(int off, int code, float sc, vec3 normal, vec3 tangent, vec3 lv, vec3 hv, vec3 sd) {
    int t = code & 7;
    float x;
    if (t == 0) x = dot(normal, normalize(hv));
    else if (t == 1) x = dot(normalize(view), normalize(hv));
    else if (t == 2) x = dot(normal, normalize(view));
    else if (t == 3) x = dot(lv, normal);
    else if (t == 4) x = dot(lv, sd);
    else if (t == 5) x = dot(normalize(hv) - normal * dot(normal, normalize(hv)), tangent);
    else x = 0.0;
    int m = code >> 3;
    float v = m == 0 ? kLutS(off, x) : kLutU(off, m == 1 ? max(x, 0.0) : abs(x));
    return sc * v;
}
void kLight(KubLight L, vec3 normal, vec3 tangent, inout vec4 diffuse_sum, inout vec4 specular_sum,
            inout float clamp_highlights, inout float geo_factor) {
    vec3 light_vector = L.f.x != 0 ? L.position.xyz : L.position.xyz + view;
    float light_distance = length(light_vector);
    light_vector = normalize(light_vector);
    vec3 spot_dir = L.spot.xyz;
    vec3 half_vector = normalize(view) + light_vector;
    float dot_product = L.f.y != 0 ? abs(dot(light_vector, normal)) : max(dot(light_vector, normal), 0.0);
    if (k_lit.w != 0) clamp_highlights = sign(dot_product);
    float spot_atten = 1.0;
    if (L.off0.z >= 0) spot_atten = kLutVal(L.off0.z, L.in0.z, L.sc0.z, normal, tangent, light_vector, half_vector, spot_dir);
    float dist_atten = 1.0;
    if (L.off1.w >= 0) dist_atten = kLutU(L.off1.w, clamp(L.atten.x * light_distance + L.atten.y, 0.0, 1.0));
    if (L.f.z != 0) {
        geo_factor = dot(half_vector, half_vector);
        geo_factor = geo_factor == 0.0 ? 0.0 : min(dot_product / geo_factor, 1.0);
    }
    float d0 = 1.0;
    if (L.off0.x >= 0) d0 = kLutVal(L.off0.x, L.in0.x, L.sc0.x, normal, tangent, light_vector, half_vector, spot_dir);
    vec3 specular_0 = d0 * L.spec0.rgb;
    if ((L.f.z & 1) != 0) specular_0 = specular_0 * geo_factor;
    vec3 refl_value;
    refl_value.r = 1.0;
    if (L.off1.x >= 0) refl_value.r = kLutVal(L.off1.x, L.in1.x, L.sc1.x, normal, tangent, light_vector, half_vector, spot_dir);
    refl_value.g = refl_value.r;
    if (L.off1.y >= 0) refl_value.g = kLutVal(L.off1.y, L.in1.y, L.sc1.y, normal, tangent, light_vector, half_vector, spot_dir);
    refl_value.b = refl_value.r;
    if (L.off1.z >= 0) refl_value.b = kLutVal(L.off1.z, L.in1.z, L.sc1.z, normal, tangent, light_vector, half_vector, spot_dir);
    float d1 = 1.0;
    if (L.off0.y >= 0) d1 = kLutVal(L.off0.y, L.in0.y, L.sc0.y, normal, tangent, light_vector, half_vector, spot_dir);
    vec3 specular_1 = d1 * refl_value * L.spec1.rgb;
    if ((L.f.z & 2) != 0) specular_1 = specular_1 * geo_factor;
    if (L.f.w != 0) {
        float fr = kLutVal(L.off0.w, L.in0.w, L.sc0.w, normal, tangent, light_vector, half_vector, spot_dir);
        if ((L.f.w & 1) != 0) diffuse_sum.a = fr;
        if ((L.f.w & 2) != 0) specular_sum.a = fr;
    }
    diffuse_sum.rgb += ((L.diffuse.rgb * dot_product) + L.ambient.rgb) * dist_atten * spot_atten;
    specular_sum.rgb += (specular_0 + specular_1) * clamp_highlights * dist_atten * spot_atten;
}
)";

const char *kUberMain = R"(
void main() {
    vec4 rounded_primary_color = byteround(primary_color);
    vec4 primary_fragment_color = vec4(0.0);
    vec4 secondary_fragment_color = vec4(0.0);
    if (k_misc.x == 0) discard;
    if (k_misc.y != 0) {
        bool inside = gl_FragCoord.x >= float(scissor_x1) && gl_FragCoord.y >= float(scissor_y1) &&
                      gl_FragCoord.x < float(scissor_x2) && gl_FragCoord.y < float(scissor_y2);
        if (k_misc.y == 1 && inside) discard;
        if (k_misc.y == 2 && !inside) discard;
    }
    float z_over_w = -2.0 * gl_FragCoord.z + 1.0;
    float depth = z_over_w * depth_scale + depth_offset;
    if (k_misc.z != 0) depth /= gl_FragCoord.w;
    vec4 t0 = vec4(0.0), t1 = vec4(0.0), t2 = vec4(0.0);
    if ((k_misc2.z & 1) != 0) t0 = kTex0();
    if ((k_misc2.z & 2) != 0) t1 = kTex1();
    if ((k_misc2.z & 4) != 0) t2 = kTex2();
#if KUB_LIGHTING
    {
        vec4 diffuse_sum = vec4(0.0, 0.0, 0.0, 1.0);
        vec4 specular_sum = vec4(0.0, 0.0, 0.0, 1.0);
        float clamp_highlights = 1.0;
        float geo_factor = 1.0;
        vec3 surface_normal = vec3(0.0, 0.0, 1.0);
        vec3 surface_tangent = vec3(1.0, 0.0, 0.0);
        if (k_lit.x != 0) {
            vec4 bt = k_lit.y == 0 ? t0 : k_lit.y == 1 ? t1 : t2;
            vec3 pert = 2.0 * bt.rgb - 1.0;
            if (k_lit.x == 1) {
                surface_normal = pert;
                if (k_lit.z != 0)
                    surface_normal.z = sqrt(max((1.0 - (surface_normal.x*surface_normal.x + surface_normal.y*surface_normal.y)), 0.0));
            } else {
                surface_tangent = pert;
            }
        }
        vec4 normalized_normquat = normalize(normquat);
        vec3 normal = quaternion_rotate(normalized_normquat, surface_normal);
        vec3 tangent = quaternion_rotate(normalized_normquat, surface_tangent);
        if (k_misc2.w > 0) kLight(k_l[0], normal, tangent, diffuse_sum, specular_sum, clamp_highlights, geo_factor);
        if (k_misc2.w > 1) kLight(k_l[1], normal, tangent, diffuse_sum, specular_sum, clamp_highlights, geo_factor);
        diffuse_sum.rgb += lighting_global_ambient;
        primary_fragment_color = clamp(diffuse_sum, vec4(0.0), vec4(1.0));
        secondary_fragment_color = clamp(specular_sum, vec4(0.0), vec4(1.0));
    }
#endif
    vec4 combiner_buffer = vec4(0.0);
    vec4 next_combiner_buffer = tev_combiner_buffer_color;
    vec4 combiner_output = vec4(0.0);
    kStage(k_st[0], const_color[0], rounded_primary_color, primary_fragment_color, secondary_fragment_color, t0, t1, t2, combiner_output, combiner_buffer, next_combiner_buffer);
    kStage(k_st[1], const_color[1], rounded_primary_color, primary_fragment_color, secondary_fragment_color, t0, t1, t2, combiner_output, combiner_buffer, next_combiner_buffer);
#if KUB_STAGES > 2
    kStage(k_st[2], const_color[2], rounded_primary_color, primary_fragment_color, secondary_fragment_color, t0, t1, t2, combiner_output, combiner_buffer, next_combiner_buffer);
    kStage(k_st[3], const_color[3], rounded_primary_color, primary_fragment_color, secondary_fragment_color, t0, t1, t2, combiner_output, combiner_buffer, next_combiner_buffer);
#endif
#if KUB_STAGES > 4
    kStage(k_st[4], const_color[4], rounded_primary_color, primary_fragment_color, secondary_fragment_color, t0, t1, t2, combiner_output, combiner_buffer, next_combiner_buffer);
    kStage(k_st[5], const_color[5], rounded_primary_color, primary_fragment_color, secondary_fragment_color, t0, t1, t2, combiner_output, combiner_buffer, next_combiner_buffer);
#endif
    int af = k_misc.x;
    if (af >= 2) {
        int ai = int(combiner_output.a * 255.0);
        bool d = af == 2 ? ai != alphatest_ref : af == 3 ? ai == alphatest_ref : af == 4 ? ai >= alphatest_ref :
                 af == 5 ? ai > alphatest_ref : af == 6 ? ai <= alphatest_ref : ai < alphatest_ref;
        if (d) discard;
    }
    if (k_misc.w != 0) {
        float fog_index = k_misc2.x != 0 ? (1.0 - float(depth)) * 128.0 : depth * 128.0;
        float fog_i = clamp(floor(fog_index), 0.0, 127.0);
        float fog_f = fog_index - fog_i;
        vec2 fog_lut_entry = lut_fetch(texture_buffer_lut_lf, int(fog_i) + fog_lut_offset).rg;
        float fog_factor = fog_lut_entry.r + fog_lut_entry.g * fog_f;
        fog_factor = clamp(fog_factor, 0.0, 1.0);
        combiner_output.rgb = mix(fog_color.rgb, combiner_output.rgb, fog_factor);
    }
    gl_FragDepth = depth;
    combiner_output = byteround(combiner_output);
    color = combiner_output;
}
)";

}  // namespace

std::string Source(int variant) {
    char head[96];
    snprintf(head, sizeof head, "#version 430 core\n#define KUB_STAGES %d\n#define KUB_LIGHTING %d\n", (variant / 2 + 1) * 2, variant & 1);
    std::string s = head;
    s += kUberHeader;
    if (variant & 1) s += kUberLighting;
    s += kUberMain;
    return s;
}

} // namespace GX2::Standin
