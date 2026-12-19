// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// I8 gx2_displaylists: the console side of diag/displaylist.h (GX2 sink, the one recorder of the GPU
// thread, the sync hook the GX2 sync wrappers call, the DLIST summary line).

#include <algorithm>
#include <coreinit/cache.h>
#include <coreinit/thread.h>
#include <gx2/displaylist.h>
#include <gx2/event.h>
#include <gx2/state.h>
#include "common/logging/log.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/diag/displaylist.h"
#include "video_core/renderer_gx2/diag/displaylist_api.h"
#include "video_core/renderer_gx2/core/util.h"

namespace GX2DL {

bool g_on = false;
u32 g_sq_mode = 1;
u32 g_max_draws = 32;

namespace {

struct Gx2Sink {
    void Flush(void* p, uint32_t n) {
        DCFlushRange(p, n);
    }
    void Begin(void* p, uint32_t cap) {
        GX2BeginDisplayListEx(p, cap, FALSE);
    }
    uint32_t End(void* p) {
        return GX2EndDisplayList(p);
    }
    void Call(const void* p, uint32_t n) {
        GX2CallDisplayList(p, n);
    }
    void Copy(const void* p, uint32_t n) {
        GX2CopyDisplayList(p, n);
    }
    uint64_t Fence() {
        return static_cast<uint64_t>(GX2GetLastSubmittedTimeStamp()) + 1;
    }
    bool Done(uint64_t f) {
        return static_cast<uint64_t>(GX2GetRetiredTimeStamp()) >= f;
    }
    void Wait(uint64_t f) {
        if (f > static_cast<uint64_t>(GX2GetLastSubmittedTimeStamp()))
            GX2Flush();
        GX2WaitTimeStamp(static_cast<OSTime>(f));
    }
};

constexpr uint32_t kBlockBytes = 256 * 1024; // 32 draws a list: ~8 KB a draw before overflow
Gx2Sink sink;
Recorder<Gx2Sink>* rec = nullptr;
uint32_t* sq_packet = nullptr;
OSThread* rec_thread = nullptr;
bool in_hook = false;
Stats last_logged;
u32 frames = 0;

void ListEnd() {
    Cut(CutListEnd);
}

} // namespace

void Configure(bool on, u32 sq_mode, u32 max_draws) {
    g_on = on;
    g_sq_mode = sq_mode > 2 ? 1 : sq_mode;
    g_max_draws = max_draws ? std::min<u32>(max_draws, 64) : 32;
    Pica::g_list_end_hook = on ? &ListEnd : nullptr;
    if (on)
        LOG_INFO(Render, "GX2 I8 gx2_displaylists on: sqcfg {} (0 off 1 changes 2 every), {} draws a list",
                 g_sq_mode, g_max_draws);
}

bool BeforeDraw(const DrawKey& key) {
    if (!rec) {
        uint8_t* arena = static_cast<uint8_t*>(GX2::AllocGPU(Recorder<Gx2Sink>::kBlocks * kBlockBytes, 256));
        sq_packet = static_cast<uint32_t*>(GX2::AllocGPU(kSqPacketWords * 4, 256));
        if (!arena || !sq_packet) {
            LOG_ERROR(Render, "GX2 I8: display list arena allocation failed, gx2_displaylists off");
            g_on = false;
            Pica::g_list_end_hook = nullptr;
            return false;
        }
        BuildSqPacket(sq_packet);
        DCFlushRange(sq_packet, kSqPacketWords * 4);
        rec = new Recorder<Gx2Sink>(sink, arena, kBlockBytes, sq_packet);
        rec_thread = OSGetCurrentThread();
    }
    if (OSGetCurrentThread() != rec_thread)
        return false; // one recorder: the GPU thread's
    rec->sq_mode = static_cast<SqMode>(g_sq_mode);
    rec->max_draws = g_max_draws;
    rec->BeforeDraw(key);
    return true;
}

void Cut(u32 why) {
    if (!rec || !rec->IsOpen() || in_hook || OSGetCurrentThread() != rec_thread)
        return;
    in_hook = true;
    rec->Close(static_cast<GX2DL::CutReason>(why));
    in_hook = false;
}

void TickFrame() {
    Cut(CutSync);
    if (!rec || ++frames % 120)
        return;
    const Stats& s = rec->stats;
    const double lists = static_cast<double>(s.lists - last_logged.lists);
    const double draws = static_cast<double>(s.draws - last_logged.draws);
    LOG_INFO(Render,
             "DLIST 120 f: lists {} draws {} ({:.1f} a list) sq {} KB {} waits {} cuts sync {} full {} "
             "listend {} failed {}",
             s.lists - last_logged.lists, s.draws - last_logged.draws, lists ? draws / lists : 0.0,
             s.sq - last_logged.sq, (s.bytes - last_logged.bytes) / 1024, s.waits - last_logged.waits,
             s.cuts[CutSync] - last_logged.cuts[CutSync], s.cuts[CutFull] - last_logged.cuts[CutFull],
             s.cuts[CutListEnd] - last_logged.cuts[CutListEnd], rec->failed);
    last_logged = s;
}

} // namespace GX2DL

// the sync wrappers (azahar_wiiu/output/gx2_sync_wrap.cpp): a GX2 sync, context switch, clear or
// present on the GPU thread ends the open list first
extern "C" void GX2DL_SyncHook() {
    GX2DL::Cut(GX2DL::CutSync);
}
