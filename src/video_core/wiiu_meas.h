// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Wii U measurement counters (battery key meas=1), for the big-bets plan revision 3:
// - sync points: CPU accesses that make the rasterizer cache flush/invalidate guest memory
//   (what a GPU thread would have to wait for), and GSP cache flush/invalidate requests
// - PICA command lists repeated byte for byte from the previous game frame (display-list replay
//   potential), and draws per frame
// Counted on the emulation thread only; logged every 120 game frames (top-screen buffer swaps).

#pragma once

#include <algorithm>
#include <chrono>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "common/common_types.h"
#include "common/hash.h"
#include "common/logging/log.h"

namespace WiiUMeas {

inline bool g_on = false;
// measrep=1 (W4, Cemu, one-core layout only: the sets are not shared safely with a GPU thread):
// hash every hardware draw's PICA registers + uniforms, and its vertex/index data, against the
// previous frame's draws (how many draws a per-draw GX2 command cache could replay)
inline bool g_repeat = false;

struct Counters {
    u64 frames = 0;
    u64 vsync_calls[3] = {}, vsync_bytes[3] = {}; // RasterizerFlushVirtualRegion by mode
    u64 gflush = 0, gflush_bytes = 0;             // GPU::FlushRegion (GSP FlushDataCache etc.)
    u64 ginval = 0, ginval_bytes = 0;             // GPU::InvalidateRegion
    u64 lists = 0, list_bytes = 0, list_rep = 0, list_rep_bytes = 0;
    u64 draws = 0, draws_skipped = 0;
    u64 waits[5] = {}; // GPU idle waits by site: other, upload, lut, release, download
    u64 flush_clean = 0, flush_dirty = 0; // rasterizer FlushRegion: found GPU-written data or not
    u64 vsync_vram = 0;                   // CPU-side syncs in VRAM (the rest are FCRAM)
    u64 skipped_syncs = 0;                // gx2core2: CPU reads that did not wait for the GPU thread
    // Per-frame volumes (big-bets Bet 0): uniforms reused vs copied, vertex/index/texture bytes,
    // pipeline and colour-target changes between draws, Wii U GPU busy time
    u64 uni_hit = 0, uni_miss = 0, uni_bytes = 0, vtx_bytes = 0, idx_bytes = 0;
    u64 tex_uploads = 0, tex_bytes = 0, pipe_switch = 0, fb_switch = 0;
    u64 gpu_busy_us = 0, gpu_frame_us = 0, gpu_frames = 0;
    // Emulation-thread waits on the GPU thread by site (Bet 0 W2): count and microseconds
    u64 emu_wait_n[9] = {}, emu_wait_us[9] = {};
    u64 rep_draws = 0, rep_state = 0, rep_uni = 0, rep_full = 0, rep_state_prev = 0;
    u64 lut_same = 0, lut_written = 0; // LUT tables re-sent unchanged vs written
    u64 lut_states = 0, lut_states_seen = 0; // whole light+fog LUT contents after an update, seen before
    u64 lut_distinct = 0;
};
inline Counters g;
inline std::unordered_set<u64> g_prev, g_cur;

// HLE service commands (Bet 4, the ARM side): calls and time per service and command
struct ServiceCall {
    const char* service = nullptr; // the service's name (lives as long as the service)
    const char* function = nullptr;
    u32 command = 0;
    u64 calls = 0, ns = 0;
    u32 thread = 0xFF; // threadtime=1: the guest thread that made the call (else 0xFF)
};
inline std::unordered_map<u64, ServiceCall> g_services;
// pa4 (threadtime=1): the guest thread running on the emulation thread, set per time slice
inline u32 g_guest_thread = 0xFF;
// pipememo: memo hits, misses, and per miss the first PICA register (0x40-0x1FF) that differed
inline u64 g_memo_hit = 0, g_memo_miss = 0, g_memo_flag_wrong = 0;
inline std::array<u32, 0x200> g_memo_reg{};
inline void Service(const void* service, const char* service_name, const char* function,
                    u32 command, u64 ns) {
    auto& e = g_services[((static_cast<u64>(reinterpret_cast<std::uintptr_t>(service)) << 16) ^ command) ^
                         (u64{g_guest_thread} << 56)];
    e.thread = g_guest_thread;
    e.service = service_name;
    e.function = function;
    e.command = command;
    e.calls++;
    e.ns += ns;
}
inline std::unordered_set<u64> g_state_prev, g_state_cur, g_uni_prev, g_uni_cur, g_full_prev, g_full_cur;
inline u64 g_last_state = 0;

/// state: fixed-function PICA registers (no write ports); uni: + vertex shader uniforms;
/// full: + vertex/index bytes
inline void DrawRepeat(u64 state, u64 uni, u64 full) {
    g.rep_draws++;
    g.rep_state += g_state_prev.count(state);
    g.rep_uni += g_uni_prev.count(uni);
    g_uni_cur.insert(uni);
    g.rep_full += g_full_prev.count(full);
    g.rep_state_prev += state == g_last_state;
    g_last_state = state;
    g_state_cur.insert(state);
    g_full_cur.insert(full);
}

inline void VirtualSync(u32 mode, u32 size, bool vram = false) {
    if (!g_on || mode > 2)
        return;
    if (vram)
        g.vsync_vram++;
    g.vsync_calls[mode]++;
    g.vsync_bytes[mode] += size;
}
inline void GpuFlush(u32 size) {
    if (g_on) {
        g.gflush++;
        g.gflush_bytes += size;
    }
}
inline void GpuInvalidate(u32 size) {
    if (g_on) {
        g.ginval++;
        g.ginval_bytes += size;
    }
}
inline void CmdList(const void* data, u32 size) {
    if (!g_on || !data || !size)
        return;
    const u64 h = Common::ComputeHash64(data, size) ^ (static_cast<u64>(size) << 40);
    g.lists++;
    g.list_bytes += size;
    if (g_prev.count(h)) {
        g.list_rep++;
        g.list_rep_bytes += size;
    }
    g_cur.insert(h);
}
inline void FlushFound(bool dirty) {
    if (g_on)
        (dirty ? g.flush_dirty : g.flush_clean)++;
}
inline void SkippedSync() {
    if (g_on)
        g.skipped_syncs++;
}
inline void Uniform(bool hit, u32 size) {
    if (!g_on)
        return;
    if (hit) {
        g.uni_hit++;
    } else {
        g.uni_miss++;
        g.uni_bytes += size;
    }
}
inline void VertexBytes(u32 n) {
    if (g_on)
        g.vtx_bytes += n;
}
inline void IndexBytes(u32 n) {
    if (g_on)
        g.idx_bytes += n;
}
inline void TexUpload(u32 n) {
    if (g_on) {
        g.tex_uploads++;
        g.tex_bytes += n;
    }
}
inline void DrawState(bool pipe_changed, bool fb_changed) {
    if (g_on) {
        g.pipe_switch += pipe_changed;
        g.fb_switch += fb_changed;
    }
}
/// Wii U GPU time of one frame's work (bottom-of-pipe end minus top-of-pipe start) and the
/// GPU time between frame ends
inline void GpuFrame(u64 busy_us, u64 frame_us) {
    if (g_on) {
        g.gpu_busy_us += busy_us;
        g.gpu_frame_us += frame_us;
        g.gpu_frames++;
    }
}
/// Sites: 0 idle (SyncForIdle), 1 frame fence, 2 swap throttle, 3 register read (WaitIdle),
/// 4 RunSync memory flush, 5 RunSync GSP, 6 RunSync rasterizer flush/invalidate/clear, 7 other,
/// 8 predasync drain (waiting for the core-0 predictor)
inline void EmuWait(u32 site, u64 us) {
    if (g_on && site < 9) {
        g.emu_wait_n[site]++;
        g.emu_wait_us[site] += us;
    }
}
/// After a lighting/fog LUT update: the whole contents' key (were these contents in use before?)
inline void LutState(u64 key) {
    static std::unordered_set<u64> seen;
    if (!g_on)
        return;
    g.lut_states++;
    if (!seen.insert(key).second)
        g.lut_states_seen++;
    g.lut_distinct = seen.size();
}
inline void LutUpdate(bool written) {
    if (g_on) {
        g.lut_same += !written;
        g.lut_written += written;
    }
}
inline void GpuWait(u32 site) {
    if (g_on && site < 5)
        g.waits[site]++;
}
inline void Draw(bool skipped) {
    if (g_on) {
        g.draws++;
        if (skipped)
            g.draws_skipped++;
    }
}
/// A game frame ended (top-screen swap to another buffer)
inline void Frame() {
    if (!g_on)
        return;
    g_prev.swap(g_cur);
    g_cur.clear();
    g_state_prev.swap(g_state_cur);
    g_state_cur.clear();
    g_full_prev.swap(g_full_cur);
    g_full_cur.clear();
    g_uni_prev.swap(g_uni_cur);
    g_uni_cur.clear();
    if (++g.frames < 120)
        return;
    const double f = static_cast<double>(g.frames);
    LOG_INFO(HW_GPU,
             "MEAS per frame: sync flush={:.1f}x/{:.0f}B inval={:.1f}x/{:.0f}B flush+inval={:.1f}x/{:.0f}B; "
             "gsp flush={:.1f}x/{:.0f}B inval={:.1f}x/{:.0f}B; raster flushes clean={:.1f} dirty={:.1f}; cpu syncs in vram={:.1f} skipped={:.1f}",
             g.vsync_calls[0] / f, g.vsync_bytes[0] / f, g.vsync_calls[1] / f, g.vsync_bytes[1] / f,
             g.vsync_calls[2] / f, g.vsync_bytes[2] / f, g.gflush / f, g.gflush_bytes / f,
             g.ginval / f, g.ginval_bytes / f, g.flush_clean / f, g.flush_dirty / f, g.vsync_vram / f, g.skipped_syncs / f);
    LOG_INFO(HW_GPU,
             "MEAS per frame: cmdlists={:.1f} ({:.0f}B) repeated={:.1f} ({:.0f}B, {:.0f}% of bytes); "
             "draws={:.1f} skipped={:.1f}; gpu waits other={:.1f} upload={:.1f} lut={:.1f} release={:.1f} download={:.1f}",
             g.lists / f, g.list_bytes / f, g.list_rep / f, g.list_rep_bytes / f,
             g.list_bytes ? 100.0 * g.list_rep_bytes / g.list_bytes : 0.0, g.draws / f,
             g.draws_skipped / f, g.waits[0] / f, g.waits[1] / f, g.waits[2] / f, g.waits[3] / f,
             g.waits[4] / f);
    LOG_INFO(HW_GPU,
             "MEAS per frame: uniforms reused={:.1f} copied={:.1f} ({:.0f}B); vertex={:.0f}B index={:.0f}B; "
             "tex uploads={:.1f} ({:.0f}B); pipeline changes={:.1f} colour-target changes={:.1f}",
             g.uni_hit / f, g.uni_miss / f, g.uni_bytes / f, g.vtx_bytes / f, g.idx_bytes / f,
             g.tex_uploads / f, g.tex_bytes / f, g.pipe_switch / f, g.fb_switch / f);
    {
        static const char* names[9] = {"idle", "fence", "throttle", "regread", "memsync", "gsp", "rastersync", "other", "preddrain"};
        std::string text;
        for (int s = 0; s < 9; s++)
            if (g.emu_wait_n[s])
                text += fmt::format(" {}={:.1f}x/{:.2f}ms", names[s], g.emu_wait_n[s] / f,
                                    g.emu_wait_us[s] / 1000.0 / f);
        LOG_INFO(HW_GPU, "MEAS emu waits per frame:{}", text.empty() ? " none" : text);
        LOG_INFO(HW_GPU, "MEAS lut tables per frame: unchanged (skipped)={:.1f} written={:.1f}; light+fog states={:.1f} seen before={:.1f} (distinct so far {})",
                 g.lut_same / f, g.lut_written / f, g.lut_states / f, g.lut_states_seen / f, g.lut_distinct);
    }
    if (g.rep_draws)
        LOG_INFO(HW_GPU,
                 "MEAS draw repeats per frame: draws={:.1f}; as in the previous frame: fixed state={:.1f} ({:.0f}%) "
                 "+uniforms={:.1f} ({:.0f}%) +data={:.1f} ({:.0f}%); fixed state as the draw before={:.1f}",
                 g.rep_draws / f, g.rep_state / f, 100.0 * g.rep_state / g.rep_draws,
                 g.rep_uni / f, 100.0 * g.rep_uni / g.rep_draws,
                 g.rep_full / f, 100.0 * g.rep_full / g.rep_draws, g.rep_state_prev / f);
    if (g.gpu_frames)
        LOG_INFO(HW_GPU, "MEAS wiiu gpu latency: first command to last finished={:.2f}ms/f, between frame ends={:.2f}ms/f ({} frames)",
                 g.gpu_busy_us / 1000.0 / g.gpu_frames, g.gpu_frame_us / 1000.0 / g.gpu_frames,
                 g.gpu_frames);
    if (g_memo_hit + g_memo_miss) {
        std::vector<u32> regs;
        for (u32 r = 0; r < g_memo_reg.size(); r++)
            if (g_memo_reg[r])
                regs.push_back(r);
        std::sort(regs.begin(), regs.end(), [](u32 a, u32 b) { return g_memo_reg[a] > g_memo_reg[b]; });
        std::string text;
        for (std::size_t i = 0; i < regs.size() && i < 10; i++)
            text += fmt::format(" {:03x}={:.1f}", regs[i], g_memo_reg[regs[i]] / f);
        LOG_INFO(HW_GPU, "MEAS pipeline memo per frame: hits={:.1f} misses={:.1f} flag-wrong={} (must be 0); first differing register:{}",
                 g_memo_hit / f, g_memo_miss / f, g_memo_flag_wrong, text);
        g_memo_hit = g_memo_miss = g_memo_flag_wrong = 0;
        g_memo_reg.fill(0);
    }
    if (!g_services.empty()) {
        std::vector<const ServiceCall*> calls;
        u64 total_calls = 0, total_ns = 0;
        for (const auto& [key, e] : g_services) {
            calls.push_back(&e);
            total_calls += e.calls;
            total_ns += e.ns;
        }
        std::sort(calls.begin(), calls.end(),
                  [](const ServiceCall* a, const ServiceCall* b) { return a->ns > b->ns; });
        std::string text;
        for (std::size_t i = 0; i < calls.size() && i < 12; i++)
            text += fmt::format(" {}{}:{}={:.1f}x/{:.3f}ms",
                                calls[i]->thread != 0xFF ? fmt::format("t{}/", calls[i]->thread) : std::string{},
                                calls[i]->service,
                                calls[i]->function ? calls[i]->function : "?", calls[i]->calls / f,
                                calls[i]->ns / 1e6 / f);
        LOG_INFO(HW_GPU, "MEAS services per frame: {:.1f} calls {:.2f}ms; top:{}", total_calls / f,
                 total_ns / 1e6 / f, text);
        // gpudata (D13): every gpu.exec lap and the GSP command queue trigger, not only the top 12;
        // one line each (log lines are cut at ~270 characters)
        for (const ServiceCall* c : calls)
            if ((c->service && std::string_view{c->service} == "gpu.exec") ||
                (c->function && std::string_view{c->function} == "TriggerCmdReqQueue"))
                LOG_INFO(HW_GPU, "MEASX {}:{} per frame {:.3f}x {:.4f}ms", c->service,
                         c->function ? c->function : "?", c->calls / f, c->ns / 1e6 / f);
        g_services.clear();
    }
    g = Counters{};
}

// upmeas=1 (U1, NSMB2 texture uploads): per rasterizer-cache upload on the GPU thread, its
// source bytes, decode vs GX2 upload time, pixel format, and whether the source bytes equal the
// last upload of the same address/size/format (a skippable re-upload); logged every 5 s
inline bool g_upmeas = false;
/// texskip=1 (G1): re-uploads whose guest bytes hash the same as the surface's last upload, with no other
/// write to the surface since, are skipped; g_texskipped counts them (logged in the UPMEAS line)
inline bool g_texskip = false;
inline bool g_texskip_wait = false; // texskipwait (2026-12-09 stall hunt): a skipped upload still waits for GPU idle
// 2026-12-09 stall hunt (texskip skips nothing in NSMB2, yet texskip=1 stalls): with texskip off,
// texread=1 reads every upload source byte (no hash), texhash=1 computes the CityHash and discards it
inline bool g_tex_read = false, g_tex_hash = false;
inline volatile u64 g_tex_sink = 0;
inline u64 g_texskipped = 0, g_texskip_bytes = 0;
struct UploadStats {
    u64 n = 0, bytes = 0, same = 0, same_bytes = 0, decode_ns = 0, upload_ns = 0;
    std::array<u64, 18> fmt_n{}, fmt_bytes{}, fmt_ns{};
    u64 window_ns = 0;
};
inline void Upload(u32 addr, u32 size, u32 format, const u8* data, u64 decode_ns, u64 upload_ns,
                   u64 now_ns) {
    static UploadStats u;
    static std::unordered_map<u64, u64> last; // (addr, size, format) -> content hash
    const u64 key = (static_cast<u64>(addr) << 32) ^ (static_cast<u64>(size) << 5) ^ format;
    const u64 hash = Common::ComputeHash64(data, size);
    auto [it, fresh] = last.try_emplace(key, hash);
    if (!fresh && it->second == hash) {
        u.same++;
        u.same_bytes += size;
    }
    it->second = hash;
    u.n++;
    u.bytes += size;
    u.decode_ns += decode_ns;
    u.upload_ns += upload_ns;
    if (format < u.fmt_n.size()) {
        u.fmt_n[format]++;
        u.fmt_bytes[format] += size;
        u.fmt_ns[format] += decode_ns + upload_ns;
    }
    if (u.window_ns == 0)
        u.window_ns = now_ns;
    const double s = (now_ns - u.window_ns) / 1e9;
    if (s < 5.0)
        return;
    static const char* const names[18] = {"RGBA8", "RGB8", "RGB5A1", "RGB565", "RGBA4", "IA8",
                                          "RG8",   "I8",   "A8",     "IA4",    "I4",    "A4",
                                          "ETC1",  "ETC1A4", "D16",  "?15",    "D24",   "D24S8"};
    std::string fmts;
    for (u32 f = 0; f < u.fmt_n.size(); f++)
        if (u.fmt_n[f])
            fmts += fmt::format(" {}:{:.0f}/{:.0f}KB/{:.1f}ms", names[f], u.fmt_n[f] / s,
                                u.fmt_bytes[f] / 1024.0 / s, u.fmt_ns[f] / 1e6 / s);
    LOG_INFO(HW_GPU,
             "UPMEAS per s: uploads={:.1f} KB={:.0f} same-content={:.1f} ({:.0f} KB) decode={:.2f} ms "
             "gx2-upload={:.2f} ms; texskip skipped={:.1f} ({:.0f} KB)",
             u.n / s, u.bytes / 1024.0 / s, u.same / s, u.same_bytes / 1024.0 / s,
             u.decode_ns / 1e6 / s, u.upload_ns / 1e6 / s, g_texskipped / s, g_texskip_bytes / 1024.0 / s);
    g_texskipped = g_texskip_bytes = 0;
    LOG_INFO(HW_GPU, "UPMEAS by format (per s: uploads/KB/ms):{}", fmts);
    u = UploadStats{};
    u.window_ns = now_ns;
}


// lookmeas=1 (pa32, bet R): rasterizer-cache lookups on the GPU thread - framebuffer setup (fbmemo hits),
// texture lookups, FindMatch calls and the surfaces each one visits, cache generation bumps, per 2 s
inline bool g_lookmeas = false;
struct LookStats {
    u64 fb_calls = 0, fb_hits = 0, fb_ns = 0, tex_calls = 0, tex_ns = 0, find_calls = 0, find_visits = 0, find_ns = 0;
};
inline LookStats g_look;
struct LookTimer {
    u64& ns;
    const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    explicit LookTimer(u64& n) : ns(n) {}
    ~LookTimer() {
        ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - t0).count());
    }
};
inline void LookReport(u64 frames, u64 cache_gen_delta, std::size_t surfaces) {
    const LookStats& l = g_look;
    const double f = frames ? double(frames) : 1.0;
    LOG_INFO(HW_GPU,
             "LOOKMEAS per frame: fb setup {:.1f} calls ({:.0f}% memo hits) {:.3f} ms; texture lookups {:.1f} {:.3f} ms; "
             "FindMatch {:.1f} calls visiting {:.1f} surfaces each {:.3f} ms; cache gen bumps {:.0f}; surfaces alive {}",
             l.fb_calls / f, l.fb_calls ? 100.0 * l.fb_hits / l.fb_calls : 0.0, l.fb_ns / 1e6 / f, l.tex_calls / f,
             l.tex_ns / 1e6 / f, l.find_calls / f, l.find_calls ? double(l.find_visits) / l.find_calls : 0.0,
             l.find_ns / 1e6 / f, cache_gen_delta / f, surfaces);
    g_look = LookStats{};
}

} // namespace WiiUMeas
