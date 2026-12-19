// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include "common/hash.h"
#include "common/logging/log.h"
#include "common/swap.h"
#include "core/hle/service/gsp/gsp_gpu.h"
#include "core/memory.h"
#include "video_core/pica/pica_core.h"
#include "video_core/pica/regs_external.h"
#include "video_core/wiiu/diag/gpu_diag.h"
#include "video_core/wiiu_meas.h"

namespace VideoCore {

std::atomic<u32> p3_calls[8];

// xferlog=<first>,<last> (NSMB2 wipe strip): XFER lines for every fill / display transfer /
// texture copy between those vblanks: addresses, sizes, accelerated or software
u32 g_xfer_first = 0, g_xfer_last = 0;
bool g_wipe_log = false;

namespace {
u32 xfer_vblank = 0;
bool XferLog() {
    return g_xfer_last && xfer_vblank >= g_xfer_first && xfer_vblank <= g_xfer_last;
}
} // namespace

bool WipeLogActive() {
    return g_wipe_log && XferLog();
}

u32 XferVblank() {
    return xfer_vblank;
}

namespace GpuDiag {

void VBlankBegin() {
    xfer_vblank++;
}

bool VBlankEnd() {
    static u32 vblanks = 0;
    if (++vblanks % 300 != 0)
        return false;
    LOG_INFO(HW_GPU,
             "P3CALLS per 300 vblanks: flush={} invalidate={} flush+inv={} execute={} "
             "writereg={} readreg={} swap/fill={} cmdlists={}",
             p3_calls[0].load(), p3_calls[1].load(), p3_calls[2].load(), p3_calls[3].load(),
             p3_calls[4].load(), p3_calls[5].load(), p3_calls[6].load(), p3_calls[7].load());
    for (auto& c : p3_calls)
        c = 0;
    return true;
}

void XferFill(const Pica::MemoryFillConfig& config, bool hw) {
    if (XferLog())
        LOG_INFO(HW_GPU, "XFER vblank {} fill {} {:08x}-{:08x} value {:08x} width {}", xfer_vblank,
                 hw ? "hw" : "sw", config.GetStartAddress(), config.GetEndAddress(),
                 config.value_32bit, config.fill_24bit ? 24 : config.fill_32bit ? 32 : 16);
}

void XferTextureCopy(const Pica::DisplayTransferConfig& config, bool hw) {
    if (XferLog())
        LOG_INFO(HW_GPU, "XFER vblank {} texcopy {} {:08x} -> {:08x} size {} in {}/{} out {}/{}",
                 xfer_vblank, hw ? "hw" : "sw", config.GetPhysicalInputAddress(),
                 config.GetPhysicalOutputAddress(), config.texture_copy.size,
                 config.texture_copy.input_width.Value(), config.texture_copy.input_gap.Value(),
                 config.texture_copy.output_width.Value(), config.texture_copy.output_gap.Value());
}

void XferDisplay(const Pica::DisplayTransferConfig& config, bool hw) {
    if (XferLog())
        LOG_INFO(HW_GPU, "XFER vblank {} display {} {:08x} {}x{} fmt {} -> {:08x} {}x{} fmt {} flip {} scale {}",
                 xfer_vblank, hw ? "hw" : "sw", config.GetPhysicalInputAddress(),
                 config.input_width.Value(), config.input_height.Value(),
                 static_cast<u32>(config.input_format.Value()), config.GetPhysicalOutputAddress(),
                 config.output_width.Value(), config.output_height.Value(),
                 static_cast<u32>(config.output_format.Value()), config.flip_vertically.Value(),
                 static_cast<u32>(config.scaling.Value()));
}

void FbInfo(u32 screen_id, const Service::GSP::FrameBufferInfo& info, PAddr left) {
    static std::vector<std::array<u32, 4>> seen;
    const std::array<u32, 4> key{screen_id, left, info.format, info.stride};
    if (seen.size() < 64 && std::find(seen.begin(), seen.end(), key) == seen.end()) {
        seen.push_back(key);
        LOG_INFO(HW_GPU, "FBINFO screen {} fb {} {:08x} format {:08x} stride {} shown {}",
                 screen_id, info.active_fb, left, info.format, info.stride, info.shown_fb);
    }
}

void FbReg(u32 index, u32 data) {
    static u32 logged = 0;
    for (u32 s = 0; s < 2; s++) {
        const u32 f = GPU_REG_INDEX(framebuffer_config[0].format) +
                      s * (GPU_REG_INDEX(framebuffer_config[1].format) -
                           GPU_REG_INDEX(framebuffer_config[0].format));
        const u32 st = f + (GPU_REG_INDEX(framebuffer_config[0].stride) -
                            GPU_REG_INDEX(framebuffer_config[0].format));
        const u32 a = f + (GPU_REG_INDEX(framebuffer_config[0].address_left1) -
                           GPU_REG_INDEX(framebuffer_config[0].format));
        if ((index == f || index == st || index == a || index == a + 1) && logged < 64) {
            logged++;
            LOG_INFO(HW_GPU, "FBREG screen {} {} = {:08x}", s,
                     index == f ? "format" : index == st ? "stride" : "address", data);
        }
    }
}

// ---- meas=1: GSP command handoff costs ----

namespace {
const char* const kPhase[] = {"mark", "predict", "push"};
}

ExecMeas::ExecMeas(const Service::GSP::Command& command_, Memory::MemorySystem& memory,
                   const std::function<PAddr(VAddr)>& to_physical)
    : command(command_) {
    if (WiiUMeas::g_on)
        t0 = Clock::now();
    // listmemo measurement (meas=1, pa28): is this list byte-identical to the last one at its address,
    // and what do mark + predict cost for repeated vs new lists
    list_meas = WiiUMeas::g_on && command.id == Service::GSP::CommandId::SubmitCmdList;
    if (!list_meas)
        return;
    struct Seen {
        u32 addr, size;
        u64 hash;
    };
    static std::array<Seen, 32> seen{};
    static u32 seen_next = 0;
    const u32 a = command.submit_gpu_cmdlist.address, sz = command.submit_gpu_cmdlist.size;
    list_bytes = sz;
    if (const u8* p = memory.GetPhysicalPointer(to_physical(a)); p && sz) {
        const u64 h = Common::ComputeHash64<Common::HashAlgo64::CityHash>(p, sz);
        Seen* hit = nullptr;
        for (auto& s : seen)
            if (s.addr == a && s.size == sz)
                hit = &s;
        list_same = hit && hit->hash == h;
        if (hit)
            hit->hash = h;
        else
            seen[seen_next++ % seen.size()] = {a, sz, h};
    }
    lm0 = Clock::now(); // the hash is not part of the measured cost
    t0 = lm0;           // (nor of the mark lap)
}

void ExecMeas::Lap(u32 phase) {
    if (!WiiUMeas::g_on)
        return;
    const auto t1 = Clock::now();
    // gpudata (D13): the GX command kind in the name (the MEAS services line prints names only)
    static const char* const kNamed[3][6] = {
        {"mark.dma", "mark.list", "mark.fill", "mark.xfer", "mark.copy", "mark.flush"},
        {"predict.dma", "predict.list", "predict.fill", "predict.xfer", "predict.copy", "predict.flush"},
        {"push.dma", "push.list", "push.fill", "push.xfer", "push.copy", "push.flush"}};
    const u32 id = static_cast<u32>(command.id.Value());
    WiiUMeas::Service(kPhase, "gpu.exec", id < 6 ? kNamed[phase][id] : kPhase[phase], phase * 16 + id,
                      std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    t0 = t1;
}

void ExecMeas::Restart() {
    if (WiiUMeas::g_on)
        t0 = Clock::now();
}

void ExecMeas::ListDone() {
    if (!list_meas)
        return;
    static u64 n[2], bytes[2], ns[2];
    static u32 calls = 0;
    const u32 k = list_same ? 1 : 0;
    n[k]++;
    bytes[k] += list_bytes;
    ns[k] += static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - lm0).count());
    if (++calls % 600 == 0) {
        LOG_INFO(HW_GPU,
                 "LISTMEMO per 600 lists: same as the last list at that address {} ({} KB, mark+predict {:.0f} us each); "
                 "new {} ({} KB, {:.0f} us each)",
                 n[1], bytes[1] / 1024, n[1] ? ns[1] / 1e3 / n[1] : 0.0, n[0], bytes[0] / 1024,
                 n[0] ? ns[0] / 1e3 / n[0] : 0.0);
        n[0] = n[1] = bytes[0] = bytes[1] = ns[0] = ns[1] = 0;
    }
}

void ListChanged(Memory::MemorySystem& memory, PAddr addr, const std::vector<u32>& words) {
    if (!WiiUMeas::g_on || words.empty())
        return;
    // BB1 step 2 measurement: did the game rewrite the list after submitting it?
    static u64 lists = 0, changed = 0, bytes = 0;
    const u8* now = memory.GetPhysicalPointer(addr);
    lists++;
    bytes += words.size() * 4;
    if (now) {
        for (std::size_t w = 0; w < words.size(); w++) {
            u32 v;
            std::memcpy(&v, now + 4 * w, 4);
            if ((std::endian::native == std::endian::big ? Common::swap32(v) : v) != words[w]) {
                changed++;
                break;
            }
        }
    }
    if (lists % 600 == 0)
        LOG_INFO(HW_GPU, "LISTCHANGE {} lists ({:.0f} KB avg {:.1f} KB): {} rewritten before the GPU thread ran them",
                 lists, bytes / 1024.0, bytes / 1024.0 / lists, changed);
}

} // namespace GpuDiag
} // namespace VideoCore
