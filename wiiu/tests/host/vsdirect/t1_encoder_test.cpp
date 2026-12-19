// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// T1: CafeGLSL's disassembly text -> r700 encoders (isa.h) -> the words CafeGLSL printed; decode / encode round trip.
// Data: data/t1_cafe_units.txt, CafeGLSL 0.3.0's disassembly of the 74 logged programs, normalised and deduplicated
// (see data/README.txt). And the GX2VertexShader register values of the direct compiler against CafeGLSL's.
#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>

#include "vsdirect.h"

namespace AzaharVsDirect {
namespace {

using namespace r700;

const std::map<std::string, u16> &OpNames() {
#define N(x) {#x, u16(x)}
    static const std::map<std::string, u16> m = {
        N(ADD), N(MUL), N(MUL_IEEE), N(MAX), N(MIN), N(MAX_DX10), N(MIN_DX10), N(SETE), N(SETGT), N(SETGE), N(SETNE),
        N(SETE_DX10), N(SETGT_DX10), N(SETGE_DX10), N(SETNE_DX10), N(FRACT), N(TRUNC), N(CEIL), N(RNDNE), N(FLOOR), N(MOV),
        N(NOP), N(PRED_SETE), N(PRED_SETGT), N(PRED_SETGE), N(PRED_SETNE), N(AND_INT), N(OR_INT), N(XOR_INT), N(NOT_INT),
        N(ADD_INT), N(SUB_INT), N(MAX_INT), N(MIN_INT), N(MAX_UINT), N(MIN_UINT), N(SETE_INT), N(SETGT_INT), N(SETGE_INT),
        N(SETNE_INT), N(SETGT_UINT), N(SETGE_UINT), N(PRED_SETE_INT), N(PRED_SETGT_INT), N(PRED_SETGE_INT),
        N(PRED_SETNE_INT), N(DOT4), N(DOT4_IEEE), N(EXP_IEEE), N(LOG_CLAMPED), N(LOG_IEEE), N(RECIP_IEEE),
        N(RECIPSQRT_IEEE), N(SQRT_IEEE), N(FLT_TO_INT), N(INT_TO_FLT), N(UINT_TO_FLT), N(ASHR_INT), N(LSHR_INT),
        N(LSHL_INT), N(MULLO_INT), N(MULADD), N(MULADD_IEEE), N(CNDE), N(CNDGT), N(CNDGE), N(CNDE_INT), N(CNDGT_INT),
        N(CNDGE_INT)};
#undef N
    return m;
}

struct T1 {
    u32 alu = 0, cf = 0, fetch = 0, lit = 0, bad = 0, unknown = 0;
    std::set<std::string> ops, cfOps;
};

int Chan(char c) { return c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : 3; }
u32 Hex(const std::string &s) { return u32(std::strtoul(s.c_str(), nullptr, 16)); }

bool ParseSrc(std::string s, Src &o, u32 &lit, bool &isLit) {
    o = Src();
    isLit = false;
    if (s.size() && s[0] == '-' && s != "-1") { o.neg = 1; s = s.substr(1); }
    if (s.size() && s[0] == '|') { o.abs = 1; s = s.substr(1, s.find('|', 1) - 1); }
    if (s == "0") { o.sel = SEL_0; return true; }
    if (s == "1.0") { o.sel = SEL_1; return true; }
    if (s == "1") { o.sel = SEL_1_INT; return true; }
    if (s == "-1") { o.sel = SEL_M1_INT; return true; }
    if (s == "0.5") { o.sel = SEL_0_5; return true; }
    if (s == "PS") { o.sel = SEL_PS; return true; }
    if (s.rfind("[0x", 0) == 0) { o.sel = SEL_LIT; lit = Hex(s.substr(1)); isLit = true; return true; }
    if (s.rfind("PV.", 0) == 0) { o.sel = SEL_PV; o.chan = u8(Chan(s[3])); return true; }
    int a = 0, b = 0;
    char c = 0;
    if (std::sscanf(s.c_str(), "R%d.%c", &a, &c) == 2) { o.sel = u16(a); o.chan = u8(Chan(c)); return true; }
    if (std::sscanf(s.c_str(), "T%d.%c", &a, &c) == 2) { o.sel = u16(124 + a); o.chan = u8(Chan(c)); return true; }
    if (std::sscanf(s.c_str(), "KC%d[%d].%c", &a, &b, &c) == 3) {
        o.sel = u16((a ? SEL_KC1 : SEL_KC0) + b);
        o.chan = u8(Chan(c));
        return true;
    }
    return false;
}

class Encoder {
public:
    explicit Encoder(T1 &t) : t_(t) {}
    void Line(const std::string &l);
    void Flush();

private:
    struct Pend { Alu a; u32 w0, w1, lit[3]; bool isLit[3]; std::string text; };
    void Fail(const std::string &l, const char *why, u32 w0 = 0, u32 w1 = 0) {
        if (t_.bad + t_.unknown < 12) std::printf("  T1 %s: %s (got %08X %08X)\n", why, l.c_str(), w0, w1);
    }
    bool Operands(const std::string &rest, Pend &p);
    void AluLine(const std::smatch &m, const std::string &l);
    void FetchLine(const std::smatch &m, const std::string &l);
    void CfLine(const std::string &l, u32 r0, u32 r1, const std::string &op, const std::string &rest);
    bool Export(const std::string &op, const std::string &rest, u32 &w0, u32 &w1);
    T1 &t_;
    std::vector<Pend> group_;
    std::vector<u32> lits_;
};

void Encoder::Flush() {
    for (Pend &p : group_) {
        for (int k = 0; k < 3; k++)
            if (p.isLit[k]) {
                const u32 raw = k == 0 ? p.w0 >> 10 & 3 : k == 1 ? p.w0 >> 23 & 3 : p.w1 >> 10 & 3;  // equal literals: either place
                for (u32 i = 0; i < lits_.size(); i++)
                    if (lits_[i] == p.lit[k] && (p.a.src[k].chan = u8(i), i == raw)) break;
            }
        u32 w0, w1, b0, b1;
        Encode(p.a, w0, w1);
        t_.alu++;
        if (w0 != p.w0 || w1 != p.w1) { Fail(p.text, "ALU word", w0, w1); t_.bad++; }
        Alu back;
        Decode(p.w0, p.w1, back);
        Encode(back, b0, b1);
        if (b0 != p.w0 || b1 != p.w1) { Fail(p.text, "decode", b0, b1); t_.bad++; }
    }
    group_.clear();
    lits_.clear();
}

bool Encoder::Operands(const std::string &text, Pend &p) {
    Alu &a = p.a;
    std::string rest = text;
    const size_t bs = rest.find("BS:");
    if (bs != std::string::npos) { a.bank = u8(std::atoi(rest.c_str() + bs + 3)); rest = rest.substr(0, bs); }
    std::vector<std::string> f;
    std::istringstream rs(rest);
    for (std::string x; std::getline(rs, x, ',');) {
        while (x.size() && x[0] == ' ') x = x.substr(1);
        while (x.size() && x.back() == ' ') x.pop_back();
        f.push_back(x);
    }
    if (f.size() != size_t(NumSrc(a.op)) + 1) return false;
    Src d;
    u32 dl;
    bool il;
    if (f[0].rfind("__.", 0) == 0) a.dchan = u8(Chan(f[0][3]));
    else if (f[0].rfind("PV.", 0) == 0 || f[0].rfind("PS.", 0) == 0) { a.dst = 123; a.dchan = u8(Chan(f[0][3])); a.write = 1; }
    else if (ParseSrc(f[0], d, dl, il)) { a.dst = u8(d.sel); a.dchan = d.chan; a.write = 1; }
    else return false;
    for (int k = 0; k < NumSrc(a.op); k++)
        if (!ParseSrc(f[size_t(k) + 1], a.src[k], p.lit[k], p.isLit[k])) return false;
    return true;
}

// "A w0 w1 slot:MP OP operands"
void Encoder::AluLine(const std::smatch &m, const std::string &l) {
    Pend p{};
    p.text = l;
    p.w0 = Hex(m[1]);
    p.w1 = Hex(m[2]);
    if (group_.size() && (group_.back().w0 >> 31)) Flush();
    std::string op = m[5];
    if (op.size() > 4 && (op.substr(op.size() - 4) == "_sat" || op.substr(op.size() - 4) == "_SAT")) {
        p.a.clamp = 1;
        op.resize(op.size() - 4);
    }
    const auto it = OpNames().find(op);
    if (it == OpNames().end()) { Fail(l, "opcode name"); t_.unknown++; return; }
    p.a.op = it->second;
    t_.ops.insert(op);
    if (!Operands(m[6], p)) { Fail(l, "operands"); t_.unknown++; return; }
    p.a.execMask = m[3].length() > 0;
    p.a.pred = m[4].length() > 0;
    p.a.last = p.w0 >> 31;  // not printed
    group_.push_back(p);
}

// "V w0 w1 w2 VFETCH Rd.swz, Rs.c, RID:n ..."
void Encoder::FetchLine(const std::smatch &m, const std::string &l) {
    Flush();
    u32 w[4];
    EncodeUniformFetch(u32(std::stoi(m[8])), u32(std::stoi(m[6])), u32(Chan(m[7].str()[0])), u32(std::stoi(m[4])), w);
    for (int c = 0; c < 4; c++) {
        const char ch = m[5].str()[size_t(c)];
        w[1] = (w[1] & ~(7u << (9 + 3 * c))) | (ch == '_' ? 7u : u32(Chan(ch))) << (9 + 3 * c);
    }
    t_.fetch++;
    if (w[0] != Hex(m[1]) || w[1] != Hex(m[2]) || w[2] != Hex(m[3])) { Fail(l, "fetch words", w[0], w[1]); t_.bad++; }
}

bool Encoder::Export(const std::string &op, const std::string &rest, u32 &w0, u32 &w1) {
    char type[8], swz[8] = {};
    int base, gpr, gpr2 = -1, b2;
    u8 sel[4];
    bool ok = std::sscanf(rest.c_str(), "%7s %d R%d.%4s", type, &base, &gpr, swz) == 4;
    if (!ok) ok = std::sscanf(rest.c_str(), "%7s %d-%d R%d-%d.%4s", type, &base, &b2, &gpr, &gpr2, swz) == 6;
    if (!ok) return false;
    for (int c = 0; c < 4; c++) sel[c] = swz[c] == '0' ? 4 : swz[c] == '1' ? 5 : swz[c] == '_' ? 7 : u8(Chan(swz[c]));
    EncodeExport(op == "EXPORT" ? CF_EXPORT : CF_EXPORT_DONE, type[1] == 'O' ? EXP_POS : EXP_PARAM, u32(base), u32(gpr), sel,
                 gpr2 < 0 ? 1 : u32(gpr2 - gpr + 1), rest.find("EOP") != std::string::npos, 1, w0, w1);
    return true;
}

void Encoder::CfLine(const std::string &l, u32 r0, u32 r1, const std::string &op, const std::string &rest) {
    static const std::map<std::string, u32> cfa = {{"ALU", CFA_ALU}, {"ALU_PUSH_BEFORE", CFA_PUSH_BEFORE},
        {"ALU_POP_AFTER", CFA_POP_AFTER}, {"ALU_POP2_AFTER", CFA_POP2_AFTER}, {"ALU_BREAK", CFA_BREAK}};
    static const std::map<std::string, u32> cfs = {{"NOP", CF_NOP}, {"TEX", CF_TEX}, {"VTX", CF_VTX},
        {"LOOP_START_DX10", CF_LOOP_START_DX10}, {"LOOP_END", CF_LOOP_END}, {"LOOP_BREAK", CF_LOOP_BREAK},
        {"LOOP_CONTINUE", CF_LOOP_CONTINUE}, {"JUMP", CF_JUMP}, {"ELSE", CF_ELSE}, {"POP", CF_POP}, {"CALL_FS", CF_CALL_FS},
        {"PUSH", CF_PUSH}};
    Flush();
    u32 w0 = 0, w1 = 0;
    int at = 0, pop = 0;
    t_.cf++;
    t_.cfOps.insert(op);
    if (const size_t p = rest.find('@'); p != std::string::npos) at = std::atoi(rest.c_str() + p + 1);
    if (const size_t p = rest.find("POP:"); p != std::string::npos) pop = std::atoi(rest.c_str() + p + 4);
    if (cfa.count(op)) {
        KcLock kc[2];
        for (int k = 0; k < 2; k++) {
            const size_t p = rest.find(k ? "KC1[" : "KC0[");
            int cb, lo, hi;
            if (p != std::string::npos && std::sscanf(rest.c_str() + p + 4, "CB%d:%d-%d", &cb, &lo, &hi) == 3)
                kc[k] = {u8(cb - 128), u8((hi - lo + 8) / 16), u8(lo / 16)};
        }
        EncodeCfAlu(cfa.at(op), u32(at / 2), u32(std::atoi(rest.c_str())), kc, 1, w0, w1);
    } else if (cfs.count(op)) {
        const u32 c = cfs.at(op);
        const bool fetch = c == CF_TEX || c == CF_VTX;
        EncodeCf(c, u32(at / 2), u32(pop), fetch ? u32(std::atoi(rest.c_str()) - 1) : 0, rest.find("EOP") != std::string::npos,
                 0, 1, w0, w1);
    } else if (op != "EXPORT" && op != "EXPORT_DONE") {
        Fail(l, "CF name"); t_.unknown++; return;
    } else if (!Export(op, rest, w0, w1)) {
        Fail(l, "export text"); t_.unknown++; return;
    }
    if (w0 != r0 || w1 != r1) { Fail(l, "CF word", w0, w1); t_.bad++; }
}

void Encoder::Line(const std::string &l) {
    static const std::regex alu(R"(^A ([0-9A-F]{8}) ([0-9A-F]{8}) [xyzwt]:(M?)(P?) (\S+) ?(.*)$)");
    static const std::regex vf(R"(^V ([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8}) VFETCH R(\d+)\.(\S{4}), R(\d+)\.(\w), RID:(\d+)\b.*$)");
    static const std::regex cfr(R"(^C ([0-9A-F]{8}) ([0-9A-F]{8}) (\S+) ?(.*)$)");
    std::smatch m;
    if (std::regex_match(l, m, alu)) return AluLine(m, l);
    if (l.rfind("L ", 0) == 0) { lits_.push_back(Hex(l.substr(2))); t_.lit++; return; }
    if (std::regex_match(l, m, vf)) return FetchLine(m, l);
    if (std::regex_match(l, m, cfr)) return CfLine(l, Hex(m[1]), Hex(m[2]), m[3], m[4]);
    Fail(l, "line");
    t_.unknown++;
}

}  // namespace

TEST_CASE("vsdirect T1: r700 encoders give CafeGLSL's words", "[vsdirect][t1]") {
    std::ifstream f(DataPath("t1_cafe_units.txt"));
    REQUIRE(f);
    T1 t;
    Encoder e(t);
    for (std::string l; std::getline(f, l);) e.Line(l);
    e.Flush();
    std::printf("T1 words: alu %u cf %u fetch %u literals %u, wrong %u, not understood %u, %zu ALU opcodes, %zu CF kinds\n",
                t.alu, t.cf, t.fetch, t.lit, t.bad, t.unknown, t.ops.size(), t.cfOps.size());
    CHECK(t.unknown == 0);
    CHECK(t.bad == 0);
    CHECK(t.alu == 17445);  // the data file as shipped
    CHECK(t.cf == 1761);
    CHECK(t.fetch == 88);
}

TEST_CASE("vsdirect T1: register values as CafeGLSL's", "[vsdirect][t1]") {
    Progs progs;
    std::string err;
    REQUIRE(LoadPrograms(DataPath("programs.txt"), progs, err));
    REQUIRE(progs.size() == 74);
    Direct d;
    int covered = 0, differ = 0;
    for (const auto &p : progs) {
        if (d.Compile(*p)) continue;
        covered++;
        i9::VsRegs cafe;
        std::memcpy(&cafe, p->cafeRegs.data(), sizeof cafe);
        const std::string rd = RegDiff(cafe, d.out.regs);
        if (!rd.empty() && differ++ < 5) std::printf("T1 regs %s cafe / direct: %s\n", p->name.c_str(), rd.c_str());
    }
    std::printf("T1 register structs different: %d of %d\n", differ, covered);
    CHECK(covered == 74);
    CHECK(differ == 2);  // two programs load attributes CafeGLSL drops as unused
}

}  // namespace AzaharVsDirect
