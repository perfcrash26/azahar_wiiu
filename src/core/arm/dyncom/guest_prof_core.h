// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The pure part of the guest-code profiler (guest_prof.h, PC reference build only): per guest thread a
// shadow call stack kept at block dispatch, exclusive / inclusive instruction counts and call counts per
// function, and instruction counts per block (the block that ran since the last dispatch). No emulator
// state: the caller says whether the word(s) before LR are a call. Host-tested in
// wiiu/tests/host/core/guest_prof_test.cpp.

#pragma once

#include <algorithm>
#include <unordered_map>
#include <vector>
#include "common/common_types.h"

namespace GuestProf {

struct FuncCount {
    u64 excl = 0, incl = 0, list_stores = 0, stores = 0, calls = 0;
};

class Tracker {
public:
    struct Frame {
        u32 func, ret;
    };
    struct ThreadState {
        std::vector<Frame> stack;
        u32 base_func = 0; // the function at the bottom (thread entry or the first pc seen)
        u32 last_lr = 0;   // LR at this thread's last dispatch (a slice resumes with it)
    };

    /// A new slice of guest thread `tid` starts (instruction counts restart at 0)
    void Slice(u32 tid) {
        tid_now = tid;
        ts_now = &threads[tid];
        last_num = 0;
        prev_pc = 0;
    }

    /// A block dispatch at pc (bit 0 = Thumb) with LR = lr; num_instrs = instructions run so far in this
    /// slice. after_call(lr) says whether the instruction(s) before lr are a call (BL / BLX).
    template <typename AfterCall>
    void Block(u32 pc, u32 lr, u32 num_instrs, AfterCall&& after_call) {
        if (!ts_now)
            Slice(0);
        const u32 n = num_instrs >= last_num ? num_instrs - last_num : num_instrs;
        last_num = num_instrs;
        if (!ts_now->base_func)
            ts_now->base_func = pc;
        // the instructions since the last dispatch ran in the function on top of the stack
        if (n) {
            total_instrs += n;
            Count(FuncNow()).excl += n;
            if (prev_pc)
                blocks[(u64{tid_now} << 32) | prev_pc] += n;
            u32 seen[8];
            u32 nseen = 0;
            Count(ts_now->base_func).incl += n;
            for (const Frame& f : ts_now->stack) {
                bool dup = false;
                for (u32 i = 0; i < nseen; i++)
                    dup |= seen[i] == f.func;
                if (dup)
                    continue;
                if (nseen < 8)
                    seen[nseen++] = f.func;
                if (f.func != ts_now->base_func)
                    Count(f.func).incl += n;
            }
        }
        // the transition into this block: a return (pc = a return address on the stack) or a call
        // (LR changed to just after a call instruction, and pc is not that return address)
        auto& st = ts_now->stack;
        bool popped = false;
        for (std::size_t d = st.size(), k = 0; d > 0 && k < 8; d--, k++) {
            if ((st[d - 1].ret & ~1u) == (pc & ~1u)) {
                st.resize(d - 1);
                popped = true;
                break;
            }
        }
        if (!popped && lr != ts_now->last_lr && (lr & ~1u) != (pc & ~1u) && after_call(lr)) {
            if (st.size() >= 64)
                st.erase(st.begin());
            st.push_back({pc, lr});
            Count(pc).calls++;
        }
        ts_now->last_lr = lr; // per thread: another thread's LR must not look like a call when this one resumes
        prev_pc = pc;
    }

    /// A guest store; in_list = it hit a submitted command-list buffer
    void Store(bool in_list) {
        total_stores++;
        FuncCount& c = Count(FuncNow());
        c.stores++;
        if (in_list) {
            list_stores++;
            c.list_stores++;
        }
    }

    /// Clears the counts (stacks kept)
    void Reset() {
        funcs.clear();
        blocks.clear();
        total_instrs = total_stores = list_stores = 0;
    }

    u32 FuncNow() const {
        if (!ts_now)
            return 0;
        return ts_now->stack.empty() ? ts_now->base_func : ts_now->stack.back().func;
    }
    std::size_t Depth() const {
        return ts_now ? ts_now->stack.size() : 0;
    }
    FuncCount Get(u32 tid, u32 func) const {
        const auto it = funcs.find((u64{tid} << 32) | func);
        return it == funcs.end() ? FuncCount{} : it->second;
    }
    u64 BlockCount(u32 tid, u32 pc) const {
        const auto it = blocks.find((u64{tid} << 32) | pc);
        return it == blocks.end() ? 0 : it->second;
    }

    std::unordered_map<u32, ThreadState> threads;
    std::unordered_map<u64, FuncCount> funcs; // (tid << 32) | func
    std::unordered_map<u64, u64> blocks;      // (tid << 32) | block pc -> instructions
    u64 total_instrs = 0, total_stores = 0, list_stores = 0;

private:
    FuncCount& Count(u32 func) {
        return funcs[(u64{tid_now} << 32) | func];
    }

    u32 tid_now = 0;
    ThreadState* ts_now = nullptr;
    u32 last_num = 0, prev_pc = 0;
};

} // namespace GuestProf
