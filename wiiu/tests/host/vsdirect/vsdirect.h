// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Host tests of the direct PICA -> R700 vertex compiler (video_core/renderer_gx2/r700, gx2_vsdirect), ported from gxlab
// i9test (branch citra-i9, d1f0b22). T1 encoder words vs CafeGLSL's, T2 execution (the R700 interpreter on our microcode
// vs a PICA reference, the reference vs Azahar's PICA interpreter), T3 microcode rules, T4 planted bugs (r700::gMutant).
// Programs: the 74 logged vertex programs in data/programs.txt (no game files), random and directed programs.
#pragma once

#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "video_core/renderer_gx2/vertex/gx2_direct/r700/picavs.h"
#include "video_core/shader/generator/shader_gen.h"
#include "r700_interp.h"
#include "r700_scan.h"

namespace AzaharVsDirect {

using i9::u16;
using i9::u32;
using i9::u8;
using Rng = std::mt19937;

struct Prog {
    std::string name;
    std::vector<u32> code, swz;
    Pica::Shader::Generator::PicaVSConfig cfg;   // random / directed programs only
    Pica::Shader::Generator::ExtraVSConfig ex{};
    i9::VsInput in;
    std::vector<u32> cafeRegs;                    // logged programs: CafeGLSL's GX2VertexShader regs
};
using Progs = std::vector<std::unique_ptr<Prog>>;

// sizes of a run: those of gxlab's offline run of 2026-12-16 (a few seconds on a host)
struct Sizes {
    int sets = 200, rand = 6000;
};

// semantic ids of the 7 varyings in CafeGLSL's programs (data/programs.txt "varyings"): color tc0 tc1 tc2 tc0w quat view
struct VarMap { int id[7] = {-1, -1, -1, -1, -1, -1, -1}; };
extern VarMap gVar;
extern int gMad;  // r700::Vm::mad for RunVm

struct Shader { const u8 *code; u32 size; const i9::VsRegs *regs; };

struct T2 {
    u32 runs = 0, bad = 0, refAz = 0, refAzBad = 0, azDiffers = 0, quirks = 0, refErr = 0;
    std::map<std::string, int> where;
};

// direct compiler with its own output buffer
struct Direct {
    std::unique_ptr<i9::Compiler> c = std::make_unique<i9::Compiler>();
    std::vector<u8> buf = std::vector<u8>(1 << 18);
    i9::VsOutput out;
    bool loops = false;  // vsloop (i9::Compiler::loops)
    const char *Compile(const Prog &p);
    Shader Get() const { return {out.prog.code, out.prog.size, &out.regs}; }
};

std::string DataPath(const char *file);
bool LoadPrograms(const std::string &path, Progs &out, std::string &err);
// VSDUMP lines of a diag build's log (key vsdump): one program per configuration hash, named <prefix>-<hash>
bool LoadDump(const std::string &path, const std::string &prefix, Progs &out, std::string &err);
void Finish(Prog &p);  // VsInput from cfg / ex
Progs Directed();
// a program with outputs o0 (position) and o1 (color), END appended; swizzle words padded to 128 (Finish)
std::unique_ptr<Prog> MakeProgram(const char *name, std::vector<u32> code, std::vector<u32> swz, u32 mainOffset);
std::unique_ptr<Prog> RandomProgram(int k);  // rand<k>, the same programs as gxlab i9test

std::string Check(const Prog &p, const Shader &s, int sets, u32 seed, T2 &t);  // microcode vs reference, "" = equal
void CheckRef(const Prog &p, int sets, u32 seed, T2 &t);                      // reference vs Azahar's interpreter
int ScanAll(const Shader &s, r700::ScanStats &st, const std::string &name, int &shown);
std::string RegDiff(const i9::VsRegs &a, const i9::VsRegs &b);

}  // namespace AzaharVsDirect
