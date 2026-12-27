// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// regcensus (reg_census.h) in the command processor (pica_core.cpp): a root frame per slow-path command,
// inside its gpu_regs WiiUPerf scope; nested frames for the special registers of sequential writes and the
// draw / immediate-vertex pseudo slots. Off: one load of the key per slow-path command and per draw.

#include "common/wiiu/perf.h"
#include "video_core/wiiu/diag/reg_census.h"

namespace Pica::RegCensus {

/// The gpu_regs scope of the root frame open now (its sub-bucket time), null outside a root
extern const WiiUPerf::Scope* g_scope;

inline u64 PerfChildren() {
    return g_scope ? g_scope->Children() : 0;
}

/// A slow-path command: header register, extra words, group bit (declared after the gpu_regs scope)
class Root {
public:
    Root(const WiiUPerf::Scope& scope, u32 cmd_id, u32 extra, bool group) : on{g_on} {
        if (!on) [[likely]]
            return;
        g_scope = &scope;
        const Kind kind = extra == 0 ? Kind::Single : group ? Kind::Seq : Kind::Batch;
        Get().BeginRoot(cmd_id < kRegs ? cmd_id : static_cast<u32>(kOob), kind, 1 + extra, Now(),
                        scope.Children());
    }
    ~Root() {
        if (!on) [[likely]]
            return;
        Get().End(Now(), PerfChildren());
        g_scope = nullptr;
    }
    Root(const Root&) = delete;
    Root& operator=(const Root&) = delete;

private:
    bool on;
};

/// A nested frame (only inside a root: D6's draw thread and the debugger paths are not counted)
class Nested {
public:
    Nested(u32 slot, u32 words) : on{g_on && g_scope != nullptr} {
        if (!on) [[likely]]
            return;
        Get().Begin(slot, words, Now(), PerfChildren());
    }
    ~Nested() {
        if (!on) [[likely]]
            return;
        Get().End(Now(), PerfChildren());
    }
    Nested(const Nested&) = delete;
    Nested& operator=(const Nested&) = delete;

private:
    bool on;
};

/// A sampled call (Est): every call counted, one in kSampleEvery timed (outside WiiUPerf sub-buckets)
class Sample {
public:
    explicit Sample(Est est_) : est{est_}, on{g_on && g_scope != nullptr} {
        if (!on) [[likely]]
            return;
        timed = Get().SampleNext(est);
        if (timed) {
            perf0 = PerfChildren();
            t0 = Now();
        }
    }
    ~Sample() {
        if (!on) [[likely]]
            return;
        u64 ticks = 0;
        if (timed) {
            const u64 elapsed = Now() - t0;
            const u64 perf = PerfChildren();
            const u64 sub = perf > perf0 ? perf - perf0 : 0;
            ticks = elapsed > sub ? elapsed - sub : 0;
        }
        Get().Sampled(est, ticks);
    }
    Sample(const Sample&) = delete;
    Sample& operator=(const Sample&) = delete;

private:
    Est est;
    bool on;
    bool timed = false;
    u64 t0 = 0, perf0 = 0;
};

} // namespace Pica::RegCensus
