// Random PICA vertex programs (included by programs.cpp), from gxlab guests/3ds/i9/i9test_gen.inc at d1f0b22.
namespace {
// random PICA vertex programs for i9test: every covered opcode, nested IF / CALL / LOOP, forward jumps over blocks and out
// of IF bodies, END inside branches
struct Gen {
    Rng &r;
    std::vector<u32> code, swz;
    struct Level { std::vector<u32> bounds; bool loop, plainEnd; };
    std::vector<Level> lv;
    struct Jmp { u32 at; size_t level; };
    std::vector<std::pair<u32, std::vector<std::vector<u32>>>> jumps;  // position, boundaries of every level it may target
    std::vector<std::pair<u32, u32>> subs;
    bool allowCf = true, specials = true;
    u32 budget = 0;

    u32 P(u32 n) { return Pick(r, n); }
    u32 Desc(bool mad) {
        const u32 n = mad ? 32 : 128;
        if (swz.empty() || (swz.size() < n && P(3))) {
            u32 d = r() & 0x7FFFFFFF;
            if (P(2)) d = (d & ~0x7FFFFFF0u) | 0x1Bu << 5 | 0x1Bu << 14 | 0x1Bu << 23 | (d & (P(4) ? 0 : 0x402010));  // xyzw swizzles
            if (P(3) == 0) d |= 15;
            swz.push_back(d);
            return u32(swz.size() - 1);
        }
        return P(u32(std::min<size_t>(swz.size(), n)));
    }
    u32 Small() { return P(2) ? 16 + P(16) : P(16); }
    u32 Wide(u32 &ar) {
        ar = 0;
        if (P(5) < 2) return Small();
        if (P(3) == 0) ar = 1 + P(3);
        return 32 + P(96);
    }
    u32 Dst() { return P(10) < 7 ? 16 + P(16) : P(16); }
    void Alu() {
        static const u8 ops[] = {0, 0, 1, 2, 2, 3, 8, 8, 9, 10, 11, 12, 13, 14, 15, 0x13, 0x13, 0x13, 0x18, 0x1A, 0x1B, 5, 6, 0x12, 0x12, 0x2E, 0x2E, 0x30, 0x30, 0x38, 0x38, 0x38};
        const u32 op = ops[P(sizeof ops)];
        u32 ar;
        const u32 w = Wide(ar);
        if (op == 0x38) code.push_back((0x38u | P(8)) << 26 & 0xE0000000 | Dst() << 24 | ar << 22 | Small() << 17 | w << 10 | Small() << 5 | Desc(true));
        else if (op == 0x30) code.push_back(0xC0000000 | Dst() << 24 | ar << 22 | Small() << 17 | Small() << 12 | w << 5 | Desc(true));
        else if (op >= 0x18 && op <= 0x1B) code.push_back(op << 26 | Dst() << 21 | ar << 19 | Small() << 14 | w << 7 | Desc(false));
        else if (op == 0x2E) code.push_back(0x2Eu << 26 | P(6) << 24 | P(6) << 21 | ar << 19 | w << 12 | Small() << 7 | Desc(false));
        else code.push_back(op << 26 | (op == 0x12 ? 0 : Dst()) << 21 | ar << 19 | w << 12 | Small() << 7 | Desc(false));
    }
    u32 CondBits() { return P(4) << 22 | P(4) << 24; }
    void Block(u32 items, int depth, bool loop, bool plainEnd, size_t callable) {
        lv.push_back({{}, loop, plainEnd});
        for (u32 k = 0; k < items; k++) {
            lv.back().bounds.push_back(u32(code.size()));
            const u32 c = allowCf && budget ? P(100) : 0;
            if (c < 72) { Alu(); continue; }
            budget--;
            if (c < 84 && depth < 5) {
                const bool uni = P(2);
                const u32 at = u32(code.size());
                code.push_back(0);
                const bool els = P(2);
                Block(1 + P(5), depth + 1, loop, !els, callable);
                const u32 e = u32(code.size());
                if (els) Block(1 + P(4), depth + 1, loop, true, callable);
                code[at] = (uni ? 0x27u : 0x28u) << 26 | (uni ? P(16) << 22 : CondBits()) | e << 10 | u32(code.size() - e);
            } else if (c < 90 && callable) {
                const auto &s = subs[P(u32(callable))];
                const u32 t = P(3);
                code.push_back((0x24u + t) << 26 | (t == 1 ? CondBits() : t == 2 ? P(16) << 22 : 0) | s.first << 10 | s.second);
            } else if (c < 92 && !loop && depth < 3) {
                const u32 at = u32(code.size());
                code.push_back(0);
                Block(2 + P(4), depth + 1, true, false, 0);
                code[at] = 0x29u << 26 | P(4) << 22 | u32(code.size() - 1) << 10;
            } else if (c < 98) {
                const bool uni = P(2);
                std::vector<std::vector<u32>> none;
                jumps.push_back({u32(code.size()), {}});
                code.push_back((uni ? 0x2Du : 0x2Cu) << 26 | (uni ? P(16) << 22 | P(2) : CondBits()));
                jumpLevel.push_back(lv.size() - 1);
            } else if (!loop) {
                code.push_back(0x22u << 26);
                Alu();
            }
        }
        lv.back().bounds.push_back(u32(code.size()));
        code.push_back(0x21u << 26);  // NOP: no jump, IF or CALL is the last instruction of its scope
        if (plainEnd) lv.back().bounds.push_back(u32(code.size()));
        // jumps of this level and of the blocks inside it may land on this level's later boundaries
        for (size_t j = 0; j < jumps.size(); j++)
            if (jumpLevel[j] != kDone) {
                jumps[j].second.push_back(lv.back().bounds);
                jumpLevel[j] = loop && !plainEnd && lv.size() > 1 && !lv[lv.size() - 2].loop ? kDone : jumpLevel[j];
            }
        lv.pop_back();
        if (lv.empty()) {
            for (size_t j = 0; j < jumps.size(); j++) {
                std::vector<u32> t;
                for (const auto &b : jumps[j].second) for (u32 x : b) if (x > jumps[j].first + 1) t.push_back(x);
                code[jumps[j].first] |= (t.empty() ? jumps[j].first + 1 : t[P(u32(t.size()))]) << 10;
            }
            jumps.clear(); jumpLevel.clear();
        }
    }
    static constexpr size_t kDone = ~size_t(0);
    std::vector<size_t> jumpLevel;

    void Make(Prog &p, u32 n) {
        budget = allowCf ? P(14) : 0;
        const u32 ns = allowCf ? P(4) : 0;
        for (u32 k = 0; k < ns; k++) {
            const u32 at = u32(code.size());
            Block(1 + P(6), 1, false, true, subs.size());
            subs.push_back({at, u32(code.size()) - at});
        }
        const u32 main = u32(code.size());
        Block(n, 0, false, false, subs.size());
        code.push_back(0x22u << 26);
        code.push_back(0x21u << 26);
        if (swz.empty()) swz.push_back(0x7FFFFFFF);
        p.code = code; p.swz = swz;
        PicaVSConfigState &s = p.cfg.state;
        s.main_offset = main;
        s.output_map.fill(16);
        const u32 outs = r() & 0xFFFF;
        s.num_outputs = 0;
        for (int k = 0; k < 16 && s.num_outputs < 7; k++) if (outs >> k & 1) s.output_map[k] = s.num_outputs++;
        if (!s.num_outputs) s.output_map[0] = s.num_outputs++;
        auto &g = s.gs_state;
        g.vs_output_attributes_count = g.gs_output_attributes_count = g.vs_output_total = s.num_outputs;
        static const u8 sem[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 19, 20, 22, 23, 31, 31};
        for (u32 k = 0; k < s.num_outputs; k++) {
            auto &a = g.vs_output_attributes[k];
            using S = Pica::RasterizerRegs::VSOutputAttributes::Semantic;
            a.map_x.Assign(S(k ? sem[P(24)] : 0)); a.map_y.Assign(S(k ? sem[P(24)] : 1));
            a.map_z.Assign(S(k ? sem[P(24)] : 2)); a.map_w.Assign(S(k ? sem[P(24)] : 3));
        }
        std::memset(&p.ex, 0, sizeof p.ex);
        for (auto &f : p.ex.load_flags) f = P(8) ? AttribLoadFlags::Float : P(2) ? AttribLoadFlags::Sint | AttribLoadFlags::OneW : AttribLoadFlags::Uint;
        Finish(p);
    }
};
}  // namespace
