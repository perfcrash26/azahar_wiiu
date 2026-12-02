// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <string>
#include <fmt/format.h>
#include "citra_wiiu/guest_threads.h"
#include "common/logging/log.h"
#include "core/core.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/thread.h"

namespace GuestThreads {

namespace {
const char* StatusName(Kernel::ThreadStatus status) {
    using Kernel::ThreadStatus;
    switch (status) {
    case ThreadStatus::Running:
        return "running";
    case ThreadStatus::Ready:
        return "ready";
    case ThreadStatus::WaitArb:
        return "wait-arbiter";
    case ThreadStatus::WaitSleep:
        return "sleep";
    case ThreadStatus::WaitIPC:
        return "wait-ipc";
    case ThreadStatus::WaitSynchAny:
        return "wait-any";
    case ThreadStatus::WaitSynchAll:
        return "wait-all";
    case ThreadStatus::WaitHleEvent:
        return "wait-hle";
    case ThreadStatus::Dormant:
        return "dormant";
    case ThreadStatus::Dead:
        return "dead";
    }
    return "?";
}
} // namespace

void Dump(Core::System& system, const char* why) {
    auto& kernel = system.Kernel();
    LOG_INFO(Frontend, "GUESTTHREAD dump ({})", why);
    for (u32 core = 0; core < system.GetNumCores(); ++core) {
        for (const auto& thread : kernel.GetThreadManager(core).GetThreadList()) {
            if (!thread || thread->status == Kernel::ThreadStatus::Dead)
                continue;
            std::string waits;
            for (const auto& object : thread->wait_objects) {
                if (object)
                    waits += fmt::format(" {}:{}#{}", object->GetTypeName(), object->GetName(),
                                         object->GetObjectId());
            }
            if (thread->status == Kernel::ThreadStatus::WaitArb)
                waits += fmt::format(" arb@{:08x}", thread->wait_address);
            LOG_INFO(Frontend, "GUESTTHREAD core{} id={} '{}' {} pc={:08x} lr={:08x}{}", core,
                     thread->GetThreadId(), thread->GetName(), StatusName(thread->status),
                     thread->context.GetProgramCounter(), thread->context.GetLinkRegister(), waits);
        }
    }
}

} // namespace GuestThreads
