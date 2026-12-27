// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// fbprof, Y2R part (Exp7 diag key fbprof, off by default; compiled out of release builds and off Wii U): the y2r:u
// service's time on the emulation thread split into its parts (IPC handlers, the destination flush, the conversion's
// phases: plan, source gather, kernel, staged output copy, reference fallback; the completion event). Logged once
// per PERF window as Y2RPROF lines (common/wiiu/op_prof.h has the format; core/hw/y2r.cpp the table).

#include <cstdint>
#include <string>

namespace HW::Y2R::Prof {

enum class Op : unsigned {
    // contexts (rows)
    Ipc,     // a y2r:u command (ServiceFrameworkBase::HandleSyncRequest): every handler, its self = the setters etc.
    Signal,  // the completion event (CoreTiming callback: Event::Signal wakes the waiting guest threads)
    // operations
    Start,   // Y2R_U::StartConversion (self: event scheduling, IPC reply)
    Flush,   // its RasterizerFlushVirtualRegion of the destination (= the y2r_flush bucket)
    Call,    // HW::Y2R::PerformConversion (= the y2r bucket; self: dispatch)
    Ref,     // the reference converter (key y2rfast off, or a configuration the fast path refuses)
    // HW::Y2R::Fast::Phase, same order (y2r_fast.h)
    Plan, Gather, Kernel, KernelS, Hot, Send, Direct, Staged,
    Refused, // note: the fast path refused the configuration (the Y2RFAST line says why)
    Count
};
constexpr unsigned kOps = static_cast<unsigned>(Op::Count);
constexpr unsigned kFirstPhase = static_cast<unsigned>(Op::Plan);

#if defined(__WIIU__) && !defined(CITRA_WIIU_RELEASE)

extern bool g_on;
/// On the profile's thread (the first one to use it: the emulation thread)
bool Live();
void Enter(Op op);
void Exit(std::uint64_t bytes = 0);

class Scope {
public:
    explicit Scope(Op op) : live{g_on && Live()} {
        if (live) [[unlikely]]
            Enter(op);
    }
    ~Scope() {
        if (live) [[unlikely]]
            Exit();
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    bool live;
};

/// A service command: counted only for y2r:u (the name is compared only with the key on)
class IpcScope {
public:
    explicit IpcScope(const std::string& service) : live{g_on && service == "y2r:u" && Live()} {
        if (live) [[unlikely]]
            Enter(Op::Ipc);
    }
    ~IpcScope() {
        if (live) [[unlikely]]
            Exit();
    }
    IpcScope(const IpcScope&) = delete;
    IpcScope& operator=(const IpcScope&) = delete;

private:
    bool live;
};

#else

inline constexpr bool g_on = false;
class Scope {
public:
    explicit Scope(Op) {}
};
class IpcScope {
public:
    explicit IpcScope(const std::string&) {}
};

#endif

} // namespace HW::Y2R::Prof
