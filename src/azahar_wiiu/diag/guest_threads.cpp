// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <string>
#include <fmt/format.h>
#include "azahar_wiiu/diag/guest_threads.h"
#include "common/logging/log.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/core.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/thread.h"
#include "core/hle/service/gsp/gsp_gpu.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/stall_diag.h"
#include "core/memory.h"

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

// Words on the stack that point into the game's code: most are return addresses
void StackLine(Core::System& system, const Kernel::Thread& thread) {
    const auto process = thread.owner_process.lock();
    if (!process || !process->codeset)
        return;
    const VAddr code = process->codeset->CodeSegment().addr;
    const u32 size = process->codeset->CodeSegment().size;
    std::string words;
    u32 found = 0;
    VAddr sp = thread.context.GetStackPointer() & ~3u;
    for (u32 i = 0; i < 256 && found < 14; i++, sp += 4) {
        if (!system.Memory().IsValidVirtualAddress(*process, sp))
            break;
        const u32 v = system.Memory().Read32(*process, sp);
        if (v - code < size) {
            words += fmt::format(" {:08x}", v);
            found++;
        }
    }
    LOG_INFO(Frontend, "GUESTSTACK id={} sp={:08x}:{}", thread.GetThreadId(),
             thread.context.GetStackPointer(), words);
}

// GX commands taken against interrupts handed over, and what is left in the two shared queues
void GxState(Core::System& system) {
    namespace S = Service::StallDiag;
    const auto& c = S::g_gx_commands;
    const auto& i = S::g_gx_interrupts;
    LOG_INFO(Frontend,
             "GXSTATE commands dma={} list={} fill={} transfer={} copy={} flush={}; interrupts psc0={} "
             "psc1={} ppf={} p3d={} dma={} pdc0={} pdc1={}; dropped (queue full) {}",
             c[0], c[1], c[2], c[3], c[4], c[5], i[0], i[1], i[4], i[5], i[6], i[2], i[3],
             S::g_relay_full);
    LOG_INFO(Frontend, "GXSTATE STREX after another store: {} ({}), reservations dropped at a thread switch: {}",
             ARMul_State::g_exclusive_lost, ARMul_State::g_exclusive_check ? "refused" : "LOST UPDATES",
             ARMul_State::g_exclusive_switches);
    const auto gsp = system.ServiceManager().GetService<Service::GSP::GSP_GPU>("gsp::Gpu");
    if (!gsp)
        return;
    const u32 id = gsp->GetActiveThreadId();
    if (id >= 4) {
        LOG_INFO(Frontend, "GXSTATE no thread has the GPU right");
        return;
    }
    const auto* queue = gsp->GetCommandBuffer(id);
    const auto* relay = gsp->GetInterruptRelayQueue(id);
    LOG_INFO(Frontend,
             "GXSTATE thread {}: {} commands left (index {}, status {:x}, stop {}); interrupts unread {} (index {}, "
             "error {}, missed {} / {})",
             id, queue->number_commands.Value(), queue->index.Value(), queue->status.Value(),
             queue->should_stop.Value(), relay->number_interrupts, relay->index, relay->error_code,
             static_cast<u32>(relay->missed_PDC0), static_cast<u32>(relay->missed_PDC1));
}

// The last service requests, oldest first: thread, service, function
void Requests() {
    namespace S = Service::StallDiag;
    const u32 count = std::min<u32>(S::g_num_requests, S::NumRequests);
    std::string line;
    u32 in_line = 0;
    for (u32 n = S::g_num_requests - count; n != S::g_num_requests; n++) {
        const auto& r = S::g_requests[n % S::NumRequests];
        line += fmt::format(" | {}ms t{} {} {} {:x} {:x} {}us", r.ticks / 268112, r.thread_id, r.service, r.function,
                            r.arg1, r.arg3, r.host_us);
        if (++in_line == 4) {
            LOG_INFO(Frontend, "LASTREQ{}", line);
            line.clear();
            in_line = 0;
        }
    }
    if (in_line)
        LOG_INFO(Frontend, "LASTREQ{}", line);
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
            StackLine(system, *thread);
        }
    }
    GxState(system);
    Requests();
}

void Watch(Core::System& system, unsigned frame) {
    static u32 last_total = 0, last_change = 0, dumps = 0;
    const u32 total = Service::StallDiag::g_gx_total;
    if (total != last_total) {
        if (dumps)
            LOG_INFO(Frontend, "STALLWATCH GX commands again at frame {} (none since {})", frame, last_change);
        last_total = total;
        last_change = frame;
        dumps = 0;
        return;
    }
    if (total < 60 || frame <= last_change)
        return;
    if (frame - last_change >= (dumps == 0 ? 600u : 3600u) && dumps < 2) {
        dumps++;
        Dump(system, fmt::format("STALLWATCH frame {}: no GX command since frame {}", frame, last_change).c_str());
    }
}

} // namespace GuestThreads
