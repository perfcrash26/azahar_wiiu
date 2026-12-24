// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Programs for the vsdirect tests: the logged ones (data/programs.txt), directed ones (what neither the logged nor the
// random ones reach) and random ones (gxlab i9test_gen.inc: every covered opcode, nested IF / CALL / LOOP, forward jumps
// over blocks and out of IF bodies, END inside branches). Same seeds as gxlab, so rand<k> is the same program.
#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

#include "vsdirect.h"

namespace AzaharVsDirect {

using namespace Pica::Shader::Generator;

namespace {

u32 Pick(Rng &r, u32 n) { return std::uniform_int_distribution<u32>(0, n - 1)(r); }

template <typename T>
bool ReadList(std::istringstream &s, T *out, size_t n) {
    for (size_t k = 0; k < n; k++) {
        unsigned v;
        if (!(s >> v)) return false;
        out[k] = T(v);
    }
    return true;
}

bool ReadWords(std::istringstream &s, std::vector<u32> &out) {
    size_t n = 0;
    if (!(s >> n)) return false;
    out.resize(n);
    for (u32 &w : out)
        if (!(s >> std::hex >> w >> std::dec)) return false;
    return true;
}

// one "<tag> ..." line of a program record
bool ReadField(const std::string &tag, std::istringstream &s, Prog &p) {
    i9::VsInput &in = p.in;
    if (tag == "main") {
        std::string a, b, c, d;
        int san, gs, clip;
        unsigned m, n;
        if (!(s >> m >> a >> n >> b >> san >> c >> gs >> d >> clip)) return false;
        in.mainOffset = m; in.numOutputs = u8(n);
        in.sanitizeMul = san; in.geometryShader = gs; in.clipPlanes = clip;
        return true;
    }
    if (tag == "outmap") return ReadList(s, in.outputMap, 16);
    if (tag == "semattr") return ReadList(s, in.semAttr, 24);
    if (tag == "semcomp") return ReadList(s, in.semComp, 24);
    if (tag == "load") return ReadList(s, in.loadFlags, 16);
    if (tag == "code") return ReadWords(s, p.code);
    if (tag == "swizzle") return ReadWords(s, p.swz);
    if (tag == "cafe_regs") return ReadWords(s, p.cafeRegs) && p.cafeRegs.size() == sizeof(i9::VsRegs) / 4;
    return tag == "cafe_size";
}

}  // namespace

bool LoadPrograms(const std::string &path, Progs &out, std::string &err) {
    std::ifstream f(path);
    if (!f) { err = "cannot open " + path; return false; }
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream s(line);
        std::string tag;
        s >> tag;
        if (tag == "varyings") {
            if (!ReadList(s, gVar.id, 7)) { err = "varyings"; return false; }
        } else if (tag == "program") {
            out.push_back(std::make_unique<Prog>());
            s >> out.back()->name;
        } else if (out.empty() || !ReadField(tag, s, *out.back())) {
            err = "bad line: " + line.substr(0, 60);
            return false;
        }
    }
    for (auto &p : out) {
        p->in.code = p->code.data(); p->in.codeWords = u32(p->code.size());
        p->in.swizzle = p->swz.data(); p->in.swizzleWords = u32(p->swz.size());
    }
    return true;
}

bool LoadDump(const std::string &path, const std::string &prefix, Progs &out, std::string &err) {
    std::ifstream f(path);
    if (!f) { err = "cannot open " + path; return false; }
    std::string line;
    std::map<std::string, Prog *> byHash;
    while (std::getline(f, line)) {
        std::istringstream s(line);
        std::string tag, hash, field;
        if (!(s >> tag >> hash >> field) || tag != "VSDUMP") continue;
        Prog *&p = byHash[hash];
        if (field == "program") {
            if (p) continue;  // logged again: the first record counts
            out.push_back(std::make_unique<Prog>());
            p = out.back().get();
            p->name = prefix + "-" + hash;
            continue;
        }
        if (!p) { err = "no program line before: " + line.substr(0, 60); return false; }
        bool ok = true;
        if (field == "code" || field == "swizzle") {
            size_t n = 0;
            ok = bool(s >> n);
            (field == "code" ? p->code : p->swz).resize(n);
        } else if (field == "codeat" || field == "swizzleat") {
            std::vector<u32> &v = field == "codeat" ? p->code : p->swz;
            size_t at = 0;
            ok = bool(s >> at);
            for (u32 w; ok && s >> std::hex >> w; at++) {
                if (at >= v.size()) { ok = false; break; }
                v[at] = w;
            }
        } else if (field != "end") {
            ok = ReadField(field, s, *p);
        }
        if (!ok) { err = "bad line: " + line.substr(0, 80); return false; }
    }
    for (auto &p : out) {
        p->swz.resize(std::max<size_t>(p->swz.size(), 128));
        p->in.code = p->code.data(); p->in.codeWords = u32(p->code.size());
        p->in.swizzle = p->swz.data(); p->in.swizzleWords = u32(p->swz.size());
    }
    return true;
}

std::unique_ptr<Prog> MakeProgram(const char *name, std::vector<u32> code, std::vector<u32> swz, u32 mainOffset) {
    auto p = std::make_unique<Prog>();
    p->name = name;
    code.push_back(0x22u << 26);
    p->code = code;
    p->swz = std::move(swz);
    PicaVSConfigState &s = p->cfg.state;
    s.main_offset = mainOffset;
    s.output_map.fill(16);
    for (int k = 0; k < 2; k++) s.output_map[k] = u32(k);
    auto &g = s.gs_state;
    s.num_outputs = g.vs_output_attributes_count = g.gs_output_attributes_count = g.vs_output_total = 2;
    using S = Pica::RasterizerRegs::VSOutputAttributes::Semantic;
    for (u32 k = 0; k < 2; k++) {
        auto &a = g.vs_output_attributes[k];
        a.map_x.Assign(S(8 * k)); a.map_y.Assign(S(8 * k + 1)); a.map_z.Assign(S(8 * k + 2)); a.map_w.Assign(S(8 * k + 3));
    }
    std::memset(&p->ex, 0, sizeof p->ex);
    for (auto &f : p->ex.load_flags) f = AttribLoadFlags::Float;
    Finish(*p);
    return p;
}

Progs Directed() {
    Progs v;
    const auto make = [&](const char *name, std::vector<u32> code) {
        v.push_back(MakeProgram(name, std::move(code), {0x1Bu << 5 | 0x1Bu << 14 | 0x1Bu << 23 | 15}, 0));
    };
    make("near plane", {0x13u << 26 | 0u << 21 | 0u << 12, 0x13u << 26 | 1u << 21 | 1u << 12});  // MOV o0, v0; MOV o1, v1
    std::vector<u32> wide;  // one clause of register-only work: r(k) = v(k) * v(k + 1) then sums, 60 vec4 operations
    for (u32 k = 0; k < 15; k++) wide.push_back(0x08u << 26 | (16 + k) << 21 | k << 12 | (k + 1) << 7);
    for (u32 n = 0; n < 3; n++)
        for (u32 k = 0; k < 15; k++) wide.push_back(0x00u << 26 | (16 + k) << 21 | (16 + (k + n + 1) % 15) << 12 | (16 + k) << 7);
    wide.push_back(0x13u << 26 | 0u << 21 | 16u << 12);
    for (u32 k = 1; k < 15; k++) wide.push_back(0x00u << 26 | 16u << 21 | 16u << 12 | (16 + k) << 7);
    wide.push_back(0x13u << 26 | 1u << 21 | 16u << 12);
    make("long clause", wide);
    // LOOP i0 { r1 = v1 * v0; r2 = r1 * r1; r3 = r2 + r1; r0 += r3 }: attributes only read early in a loop body
    make("loop attributes", {0x29u << 26 | 4u << 10, 0x08u << 26 | 17u << 21 | 1u << 12 | 0u << 7,
                             0x08u << 26 | 18u << 21 | 17u << 12 | 17u << 7, 0x00u << 26 | 19u << 21 | 18u << 12 | 17u << 7,
                             0x00u << 26 | 16u << 21 | 16u << 12 | 19u << 7, 0x13u << 26 | 0u << 21 | 16u << 12,
                             0x13u << 26 | 1u << 21 | 16u << 12});
    return v;
}

#include "random_programs.inc"

std::unique_ptr<Prog> RandomProgram(int k) {
    Rng r(1000u + u32(k));
    auto p = std::make_unique<Prog>();
    Gen g{r};
    g.Make(*p, 3 + Pick(r, k % 3 ? 30 : 8));
    p->name = "rand" + std::to_string(k);
    return p;
}

}  // namespace AzaharVsDirect
