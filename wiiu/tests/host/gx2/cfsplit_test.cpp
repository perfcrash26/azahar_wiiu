// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of vertex/glsl/cf_split.h (gx2_vs_cfsplit) over compiled vertex shaders (.gsh, CafeGLSL
// glslcompiler output; gxlab kpc build_kpc.sh writes <dir>/one/vs-*.gsh):
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).
// Per program: the run-time scan (vertex/glsl/pred_scan.h) before / after, the split count, and an
// independent check of the rewrite: every old CF maps to one new CF (two for a split clause),
// flow-control targets point to the new index of the old target, fetch and ALU bodies equal the
// old ones except the predicate (now its SETxx twin writing the new GPR) and the new clause holds
// only PRED_SETNE_INT Rt, 0 with the old exec / pred update bits; a second rewrite does nothing.
// -o writes each rewritten program back into a copy of its .gsh (program block replaced) for
// gxlab tools/r700scan.py --bin. Result line: result cfsplit programs=N with_sites=M split=S
// after_sites=A bail=B bad=X (pass: A = B = X = 0).

#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <cstring>
#include <string>
#include <vector>
#include "video_core/renderer_gx2/vertex/glsl/cf_split.h"
#include "video_core/renderer_gx2/vertex/glsl/pred_scan.h"

namespace {
using u32 = std::uint32_t;
using u8 = std::uint8_t;

u32 Be32(const u8* p) {
    return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | u32(p[3]);
}
void PutBe32(u8* p, u32 v) {
    p[0] = u8(v >> 24), p[1] = u8(v >> 16), p[2] = u8(v >> 8), p[3] = u8(v);
}
u32 Rd(const std::vector<u8>& b, u32 i) {
    return GX2::cfsplit_detail::Rd(b.data(), i);
}

struct Gfd {
    std::vector<u8> file;
    size_t header = 0, prog = 0, prog_block = 0; // data offsets of block 3 / 5, block 5 start
    u32 prog_size = 0;
};

bool ReadGfd(const std::string& path, Gfd& g) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    std::fseek(f, 0, SEEK_END);
    g.file.resize(std::ftell(f));
    std::fseek(f, 0, SEEK_SET);
    const bool ok = std::fread(g.file.data(), 1, g.file.size(), f) == g.file.size();
    std::fclose(f);
    if (!ok || g.file.size() < 32)
        return false;
    size_t o = Be32(&g.file[4]);
    int vs_headers = 0, vs_progs = 0;
    while (o + 32 <= g.file.size() && !std::memcmp(&g.file[o], "BLK{", 4)) {
        const u32 hs = Be32(&g.file[o + 4]), type = Be32(&g.file[o + 16]),
                  size = Be32(&g.file[o + 20]);
        const size_t data = o + hs;
        if (data + size > g.file.size() || type == 1)
            break;
        if (type == 3)
            g.header = data, vs_headers++;
        if (type == 5)
            g.prog = data, g.prog_size = size, g.prog_block = o, vs_progs++;
        o = data + size;
    }
    return vs_headers == 1 && vs_progs == 1;
}

// independent check of a rewrite (see the file comment); returns an error or ""
std::string Verify(const std::vector<u8>& old, const std::vector<u8>& nw, u32 gprs, int splits) {
    const u32 nq = u32(old.size() / 8), mq = u32(nw.size() / 8);
    // pass 1: old CF -> new CF index (a split clause = plain ALU + 1-group predicate clause)
    std::vector<u32> map;
    u32 j = 0, found = 0, ncf = 0;
    for (u32 q = 0; q < nq; q++) {
        if (j >= mq)
            return "new CF list too short";
        map.push_back(j);
        const u32 o1 = Rd(old, 2 * q + 1), n1 = Rd(nw, 2 * j + 1);
        const bool alu = ((o1 >> 26) & 0xF) >= 8;
        if (alu && ((n1 >> 26) & 0xF) == 8 && ((o1 >> 26) & 0xF) != 8 && j + 1 < mq) {
            j += 2, found++; // a split (the old type moved to the next CF)
            continue;
        }
        if (alu && ((o1 >> 26) & 0xF) == 8 && j + 1 < mq) {
            // a plain ALU clause may be split too: the next new CF is then a 1-slot ALU clause
            // whose single instruction is PRED_SETNE_INT reading GPR gprs (the new one)
            const u32 x0 = Rd(nw, 2 * (j + 1)), x1 = Rd(nw, 2 * (j + 1) + 1);
            if (((x1 >> 26) & 0xF) >= 8 && ((x1 >> 18) & 0x7F) == 0 && (x0 & 0x3FFFFF) < mq &&
                ((Rd(nw, 2 * (x0 & 0x3FFFFF) + 1) >> 7) & 0x7FF) == 0x45 &&
                (Rd(nw, 2 * (x0 & 0x3FFFFF)) & 0x1FF) == gprs) {
                j += 2, found++;
                continue;
            }
        }
        j++;
        if (!alu && ((o1 >> 21) & 1)) {
            ncf = q + 1;
            break;
        }
    }
    if (!ncf)
        return "no end of program";
    if (int(found) != splits)
        return "split count " + std::to_string(found) + " != " + std::to_string(splits);
    map.push_back(j); // one past the end
    // pass 2: every old CF against its new one(s)
    int changed = 0;
    for (u32 q = 0; q < ncf; q++) {
        const u32 o0 = Rd(old, 2 * q), o1 = Rd(old, 2 * q + 1);
        const u32 n0 = Rd(nw, 2 * map[q]), n1 = Rd(nw, 2 * map[q] + 1);
        const std::string at = "CF " + std::to_string(q) + ": ";
        if (((o1 >> 26) & 0xF) >= 8) {
            const bool split = map[q + 1] - map[q] == 2;
            const u32 type = (o1 >> 26) & 0xF;
            if ((n0 & ~0x3FFFFFu) != (o0 & ~0x3FFFFFu) ||
                (n1 & ~(0xFu << 26)) != (o1 & ~(0xFu << 26)) ||
                ((n1 >> 26) & 0xF) != (split ? 8 : type))
                return at + "ALU CF words differ";
            const u32 oa = o0 & 0x3FFFFF, na = n0 & 0x3FFFFF, cnt = ((o1 >> 18) & 0x7F) + 1;
            if (na + cnt > mq)
                return at + "ALU body out of range";
            int diffs = 0;
            u32 chan = 0, mp = 0;
            for (u32 i = 0; i < cnt; i++) {
                const u32 a0 = Rd(old, 2 * (oa + i)), a1 = Rd(old, 2 * (oa + i) + 1);
                const u32 b0 = Rd(nw, 2 * (na + i)), b1 = Rd(nw, 2 * (na + i) + 1);
                if (a0 == b0 && a1 == b1)
                    continue;
                diffs++;
                // the predicate -> its twin: same word 0, sources / abs / swizzle / chan kept
                const u32 op = (a1 >> 7) & 0x7FF;
                if (a0 != b0 || !((a1 >> 2) & 1) || ((a1 >> 15) & 7) ||
                    ((b1 >> 7) & 0x7FF) != GX2::cfsplit_detail::SetTwin(op) ||
                    (b1 & 0xC) || !((b1 >> 4) & 1) || ((b1 >> 21) & 0x7F) != gprs ||
                    ((b1 >> 28) & 1) || (a1 & 0x601C0003) != (b1 & 0x601C0003))
                    return at + "ALU body differs beyond the predicate";
                chan = (a1 >> 29) & 3, mp = a1 & 0xC;
            }
            if (diffs != (split ? 1 : 0))
                return at + "unexpected ALU body changes";
            if (split) {
                changed++;
                const u32 x0 = Rd(nw, 2 * (map[q] + 1)), x1 = Rd(nw, 2 * (map[q] + 1) + 1);
                const u32 xa = x0 & 0x3FFFFF;
                if (((x1 >> 26) & 0xF) != type || ((x1 >> 18) & 0x7F) || !(x1 >> 31) ||
                    (x0 & ~0x3FFFFFu) || (x1 & 0x3FFFF) || xa >= mq)
                    return at + "new clause CF wrong";
                const u32 p0 = Rd(nw, 2 * xa), p1 = Rd(nw, 2 * xa + 1);
                if (p0 != (gprs | chan << 10 | 248u << 13 | 1u << 31) ||
                    p1 != (mp | 0x45u << 7 | chan << 29))
                    return at + "new clause body wrong";
            }
            continue;
        }
        const u32 cf = (o1 >> 23) & 0x7F;
        if (n1 != o1)
            return at + "CF word 1 differs";
        if (cf >= 1 && cf <= 3) { // fetch clause: same body at the new address
            const u32 cnt = (((o1 >> 10) & 7) | ((o1 >> 19) & 1) << 3) + 1;
            if (n0 % 2 || n0 + 2 * cnt > mq ||
                std::memcmp(&old[8 * o0], &nw[8 * n0], 16 * cnt))
                return at + "fetch body moved wrong";
        } else if (cf >= 4 && cf <= 18) {
            if (o0 > ncf || n0 != map[o0])
                return at + "flow target " + std::to_string(o0) + " -> " + std::to_string(n0) +
                       ", want " + std::to_string(o0 <= ncf ? map[o0] : 0);
        } else if (n0 != o0) {
            return at + "CF word 0 differs";
        }
    }
    if (changed != splits)
        return "changed clauses " + std::to_string(changed);
    return "";
}
} // namespace

static int Run(int argc, char** argv) {
    std::string outdir;
    u32 n = 0, with = 0, split = 0, after = 0, bail = 0, bad = 0;
    for (int a = 1; a < argc; a++) {
        if (!std::strcmp(argv[a], "-o") && a + 1 < argc) {
            outdir = argv[++a];
            continue;
        }
        const std::string path = argv[a];
        Gfd g;
        if (!ReadGfd(path, g)) {
            std::printf("cfsplit: unreadable %s\n", path.c_str());
            bad++;
            continue;
        }
        n++;
        const std::vector<u8> prog(g.file.begin() + g.prog, g.file.begin() + g.prog + g.prog_size);
        const u32 gprs = Be32(&g.file[g.header]) & 0xFF; // SQ_PGM_RESOURCES_VS.NUM_GPRS
        const bool site = GX2::HasPredAfterSite(prog.data(), u32(prog.size()));
        with += site;
        std::vector<u8> out;
        u32 out_gprs = 0;
        const auto r = GX2::CfSplit(prog.data(), u32(prog.size()), gprs, out, out_gprs);
        const char* name = std::strrchr(path.c_str(), '/') ? std::strrchr(path.c_str(), '/') + 1
                                                            : path.c_str();
        if (r.bail) {
            bail++;
            std::printf("cfsplit: BAIL %s (%s)\n", name, GX2::CfSplitBailName(r.bail));
            continue;
        }
        if (!r.splits) {
            if (site) {
                bad++;
                std::printf("cfsplit: FAIL %s: site but no split\n", name);
            }
            continue;
        }
        split++;
        const bool still = GX2::HasPredAfterSite(out.data(), u32(out.size()));
        after += still;
        std::string err = Verify(prog, out, gprs, r.splits);
        std::vector<u8> again;
        u32 g2 = 0;
        const auto r2 = GX2::CfSplit(out.data(), u32(out.size()), out_gprs, again, g2);
        if (err.empty() && (r2.splits || r2.bail))
            err = "second rewrite not a no-op";
        if (err.empty() && out_gprs != gprs + 1)
            err = "gprs";
        if (!err.empty())
            bad++;
        std::printf("cfsplit: %s %s gprs %u->%u size %zu->%zu splits %d scan_after %d%s%s\n",
                    err.empty() ? "ok" : "FAIL", name, gprs, out_gprs, prog.size(), out.size(),
                    r.splits, still ? 1 : 0, err.empty() ? "" : ": ", err.c_str());
        if (!outdir.empty()) { // the program block replaced, NUM_GPRS raised
            std::vector<u8> f(g.file.begin(), g.file.begin() + g.prog);
            PutBe32(&f[g.prog_block + 20], u32(out.size()));
            PutBe32(&f[g.header], (Be32(&f[g.header]) & ~0xFFu) | out_gprs);
            f.insert(f.end(), out.begin(), out.end());
            f.insert(f.end(), g.file.begin() + g.prog + g.prog_size, g.file.end());
            if (std::FILE* o = std::fopen((outdir + "/" + name).c_str(), "wb")) {
                std::fwrite(f.data(), 1, f.size(), o);
                std::fclose(o);
            }
        }
    }
    std::printf("result cfsplit programs=%u with_sites=%u split=%u after_sites=%u bail=%u bad=%u\n",
                n, with, split, after, bail, bad);
    return after || bail || bad || split != with;
}

// Data: CafeGLSL vertex programs (.gsh) in data/cfsplit, the ones of the logged game configs with a site
TEST_CASE("gx2 cf split: every predicate-after site is split, rewrite verified", "[gx2][cfsplit]") {
    std::vector<std::string> files;
    for (const auto& e : std::filesystem::directory_iterator(AZAHAR_HOST_TEST_DATA "/cfsplit"))
        if (e.path().extension() == ".gsh")
            files.push_back(e.path().string());
    std::sort(files.begin(), files.end());
    REQUIRE(!files.empty());
    std::vector<char*> argv{const_cast<char*>("cfsplit")};
    for (auto& f : files)
        argv.push_back(f.data());
    REQUIRE(Run(static_cast<int>(argv.size()), argv.data()) == 0);
}
