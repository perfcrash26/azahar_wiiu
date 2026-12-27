// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// fbprof (Exp7 diag key, off by default): a small nested-scope profiler for one thread. Pure code (no clock, no OS):
// the caller passes the time. Used by the GPU thread's rasterizer-cache profile (video_core/wiiu/fbprof.h: the
// gx2_fb / gx2_tex / transfer / flush work by operation) and the Y2R profile (core/hw/y2r_prof.h). Tested by
// wiiu/tests/host/gx2/fbprof_test.cpp.
//
// Every scope is an operation (an index below N). Context operations (a mask) are roots: an operation opened while
// a context is the outermost open scope is counted in that context's row; one opened with no context open goes to the
// row "none". Per (row, operation): calls, bytes (or another per-call quantity), self time (its nested scopes left
// out) and inclusive time. Per row: the outermost scopes' count and inclusive time. Notes count an event without time.

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include <fmt/format.h>

namespace OpProf {

using u32 = std::uint32_t;
using u64 = std::uint64_t;

struct Cell {
    u64 n = 0, bytes = 0, self = 0, incl = 0;
};

/// How an operation's byte field is printed: not at all, KB per frame, or as an average per call with a label
struct Unit {
    const char* label = nullptr; // nullptr: not printed; "KB": KB per frame; else "<label>=<avg per call>"
};

template <unsigned N>
class Table {
public:
    static constexpr unsigned kRows = N + 1;
    static constexpr unsigned kNone = N; // the row of operations opened with no context open
    static constexpr unsigned kDepth = 16;

    explicit Table(u64 context_mask) : ctx_mask{context_mask} {}

    bool IsContext(unsigned op) const {
        return op < N && ((ctx_mask >> op) & 1) != 0;
    }
    unsigned Depth() const {
        return depth;
    }

    void Enter(unsigned op, u64 now, u64 bytes = 0) {
        if (depth < kDepth)
            stack[depth] = {op, now, 0, bytes};
        else
            dropped++;
        depth++;
    }
    /// Adds to the innermost open scope's byte field
    void AddBytes(u64 bytes) {
        if (depth && depth <= kDepth)
            stack[depth - 1].bytes += bytes;
    }
    void Exit(u64 now) {
        if (!depth) {
            unbalanced++;
            return;
        }
        depth--;
        if (depth >= kDepth)
            return;
        const Frame& f = stack[depth];
        const u64 elapsed = now >= f.start ? now - f.start : 0;
        const u64 self = elapsed > f.child ? elapsed - f.child : 0;
        const unsigned row = RowNow(f.op);
        Cell& c = cells[row][f.op];
        c.n++;
        c.bytes += f.bytes;
        c.self += self;
        c.incl += elapsed;
        if (depth)
            stack[depth - 1].child += elapsed;
        else {
            rows[row].n++;
            rows[row].incl += elapsed;
        }
    }
    /// An event without time (counted in the row open now)
    void Note(unsigned op, u64 bytes = 0) {
        Cell& c = cells[RowNow(op)][op];
        c.n++;
        c.bytes += bytes;
    }

    const Cell& At(unsigned row, unsigned op) const {
        return cells[row][op];
    }
    const Cell& Row(unsigned row) const {
        return rows[row];
    }
    u64 Dropped() const {
        return dropped;
    }
    u64 Unbalanced() const {
        return unbalanced;
    }

    /// Empties the counters (open scopes stay open and are counted when they close)
    void Reset() {
        for (auto& r : cells)
            r.fill(Cell{});
        rows.fill(Cell{});
        dropped = unbalanced = 0;
    }

    /// One line per row with anything in it, rows by inclusive time:
    ///   "<tag> <row> n/f=<outermost scopes per frame> ms/f=<their inclusive time> | <op> <calls/f>x <self ms/f>
    ///    [incl=<ms/f>] [<bytes>] | ..." (operations by self time, notes last)
    /// and a first line "<tag> f=<frames> ms/f=<all rows> rows: <row> <ms/f> ... [dropped= unbalanced=]".
    std::vector<std::string> Lines(const char* tag, const char* const* names, const Unit* units, u32 frames,
                                   double ticks_per_ms) const {
        const double f = frames ? frames : 1;
        const auto ms = [&](u64 ticks) { return ticks / ticks_per_ms / f; };
        std::vector<std::string> out;
        std::array<unsigned, kRows> order;
        for (unsigned r = 0; r < kRows; r++)
            order[r] = r;
        std::stable_sort(order.begin(), order.end(),
                         [&](unsigned a, unsigned b) { return rows[a].incl > rows[b].incl; });
        u64 total = 0;
        std::string head;
        for (unsigned r : order) {
            if (!Used(r))
                continue;
            total += rows[r].incl;
            head += fmt::format(" {} {:.2f}", RowName(r, names), ms(rows[r].incl));
        }
        std::string first = fmt::format("{} f={} ms/f={:.2f} rows:{}", tag, frames, ms(total), head);
        if (dropped || unbalanced)
            first += fmt::format(" dropped={} unbalanced={}", dropped, unbalanced);
        out.push_back(first);
        for (unsigned r : order) {
            if (!Used(r))
                continue;
            std::array<unsigned, N> ops;
            for (unsigned o = 0; o < N; o++)
                ops[o] = o;
            const auto& row = cells[r];
            std::stable_sort(ops.begin(), ops.end(), [&](unsigned a, unsigned b) {
                const bool ta = row[a].incl != 0, tb = row[b].incl != 0;
                if (ta != tb)
                    return ta; // timed operations before notes
                return ta ? row[a].self > row[b].self : row[a].n > row[b].n;
            });
            std::string s = fmt::format("{} {} n/f={:.1f} ms/f={:.2f}", tag, RowName(r, names), rows[r].n / f,
                                        ms(rows[r].incl));
            for (unsigned o : ops) {
                const Cell& c = row[o];
                if (!c.n)
                    continue;
                s += fmt::format(" | {} {:.1f}x", names[o], c.n / f);
                if (c.incl) {
                    s += fmt::format(" {:.3f}", ms(c.self));
                    if (c.incl - c.self > c.incl / 100 && c.incl - c.self >= static_cast<u64>(ticks_per_ms / 1000))
                        s += fmt::format(" incl={:.3f}", ms(c.incl));
                }
                const char* label = units ? units[o].label : nullptr;
                if (label && c.bytes) {
                    if (label[0] == 'K' && label[1] == 'B' && label[2] == 0)
                        s += fmt::format(" {:.1f}KB", c.bytes / 1024.0 / f);
                    else
                        s += fmt::format(" {}={:.1f}", label, static_cast<double>(c.bytes) / c.n);
                }
            }
            out.push_back(s);
        }
        return out;
    }

private:
    struct Frame {
        unsigned op;
        u64 start, child, bytes;
    };

    unsigned RowNow(unsigned op) const {
        // the outermost open scope (or this one, when nothing is open)
        const unsigned outer = depth ? stack[0].op : op;
        return IsContext(outer) ? outer : kNone;
    }
    bool Used(unsigned r) const {
        if (rows[r].n)
            return true;
        for (const Cell& c : cells[r])
            if (c.n)
                return true;
        return false;
    }
    static const char* RowName(unsigned r, const char* const* names) {
        return r == kNone ? "none" : names[r];
    }

    u64 ctx_mask;
    std::array<Frame, kDepth> stack{};
    unsigned depth = 0;
    std::array<std::array<Cell, N>, kRows> cells{};
    std::array<Cell, kRows> rows{};
    u64 dropped = 0, unbalanced = 0;
};

} // namespace OpProf
