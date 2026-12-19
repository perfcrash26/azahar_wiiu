// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <chrono>
#include <bit>
#include <cstring>
#include <cstdint>
#include <limits>
#include "common/hash.h"
#include "common/settings.h"
#include "common/swap.h"
#include "core/memory.h"
#include "video_core/gpu.h"
#include "video_core/wiiu/irq/copy_delay.h"
#include "video_core/wiiu/gpu_thread/list_pool.h"
#include "video_core/wiiu/irq/irq_predictor.h"
#include "video_core/wiiu/irq/irq_rules.h"
#include "core/wiiu/pagemarks/write_map.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/wiiu_meas.h"
#include "video_core/pica/pica_core.h"
#include "video_core/pica/regs_internal.h"
#include "video_core/pica/regs_external.h"

namespace VideoCore {

namespace {
constexpr std::array<u32, 16> PredExpand = {
    0x00000000, 0x000000ff, 0x0000ff00, 0x0000ffff, 0x00ff0000, 0x00ff00ff, 0x00ffff00, 0x00ffffff,
    0xff000000, 0xff0000ff, 0xff00ff00, 0xff00ffff, 0xffff0000, 0xffff00ff, 0xffffff00, 0xffffffff,
};

bool PredAnyByteMatch(u32 a, u32 b) {
    return ((a & 0xFF) == (b & 0xFF)) || (((a >> 8) & 0xFF) == ((b >> 8) & 0xFF)) ||
           (((a >> 16) & 0xFF) == ((b >> 16) & 0xFF)) || (((a >> 24) & 0xFF) == ((b >> 24) & 0xFF));
}

// vtxguard: marks what a draw will read on the GPU thread (indices, and each loader's array
// from the lowest to the highest index used), for queued item seq
void GuardDraw(Memory::MemorySystem& memory, const Pica::RegsInternal& R, bool indexed, u32 seq,
               u32 draw, GpuThread::PredSlot* slot) {
    // Times one draw in 8, scaled up (two clock reads on every draw were much of the guard cost)
    static u32 timed = 0;
    const bool timing = (++timed & 7) == 0;
    struct Timer {
        bool on;
        std::chrono::steady_clock::time_point t0;
        ~Timer() {
            if (on)
                GpuThread::g_guard.mark_ns +=
                    8 * std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        }
    } timer{timing, timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}};
    const auto& pl = R.pipeline;
    const u32 count = pl.num_vertices;
    if (count == 0)
        return;
    const PAddr base = pl.vertex_attributes.GetPhysicalBaseAddress();
    u32 lo, hi;
    if (indexed) {
        const PAddr at = base + pl.index_array.offset;
        const bool wide = pl.index_array.format != 0;
        const u8* src = memory.GetPhysicalPointer(at);
        if (!src)
            return; // the GPU thread draws nothing either
        const u32 bytes = count * (wide ? 2 : 1);
        if (memory.GuardGpuRead(at, bytes, seq))
            GpuThread::CopyAtQueue(seq, draw, at, at, bytes, src, slot);
        else
            GpuThread::AddReadRange(seq, draw, at, at, bytes, slot);
        // The index range's lowest and highest index, reused while its pages stay guarded and
        // unwritten (MK7: ~500 indexed draws a frame over static data)
        struct IndexSpan {
            PAddr at;
            u32 bytes, epoch, lo, hi;
        };
        static std::array<IndexSpan, 1024> spans{};
        IndexSpan& e = spans[((at >> 1) ^ (bytes * 40503u)) & (spans.size() - 1)];
        const u32 epoch = memory.GuardEpoch();
        if (e.at == at && e.bytes == bytes && e.epoch == epoch) {
            lo = e.lo;
            hi = e.hi;
            GpuThread::g_guard.span_hits++;
        } else {
            lo = 0xFFFF;
            hi = 0;
            for (u32 k = 0; k < count; k++) {
                const u32 index = wide ? static_cast<u32>(src[2 * k] | (src[2 * k + 1] << 8)) : src[k];
                lo = std::min(lo, index);
                hi = std::max(hi, index);
            }
            if (memory.GuardGeneration(at, bytes) != ~0u)
                e = {at, bytes, epoch, lo, hi};
        }
    } else {
        lo = pl.vertex_offset;
        hi = lo + count - 1;
    }
    for (const auto& loader : pl.vertex_attributes.attribute_loaders) {
        if (loader.component_count == 0 || loader.byte_count == 0)
            continue;
        const PAddr origin = base + loader.data_offset;
        const PAddr start = origin + lo * loader.byte_count;
        const u32 size = (hi - lo + 1) * loader.byte_count;
        if (memory.GuardGpuRead(start, size, seq)) {
            // Hot: copied now (the pointer is only needed for the copy)
            if (const u8* data = memory.GetPhysicalPointer(start))
                GpuThread::CopyAtQueue(seq, draw, origin, start, size, data, slot);
            else
                GpuThread::AddReadRange(seq, draw, origin, start, size, slot);
        } else {
            GpuThread::AddReadRange(seq, draw, origin, start, size, slot);
        }
    }
    GpuThread::g_guard.draws++;
}

// fcramwait / copysrcwait rules: video_core/wiiu/irq/irq_rules.h; here the memory system and registers are read
bool WritesOpenFcram(const Memory::MemorySystem& memory, PAddr a, u32 size) {
    return IrqRules::WritesOpenFcram(a, size, [&memory](PAddr s, u32 n) { return memory.RasterizerCachesAll(s, n); });
}

bool CopiesFromFcram(PAddr a) {
    return IrqRules::CopySourceWaits(a);
}

bool DrawsToOpenFcram(const Memory::MemorySystem& memory, const Pica::RegsInternal& R) {
    using FB = Pica::FramebufferRegs;
    const auto& fb = R.framebuffer.framebuffer;
    const u32 pixels = fb.GetWidth() * fb.GetHeight();
    const IrqRules::FbWrite color{fb.allow_color_write != 0, fb.GetColorBufferPhysicalAddress(),
                                  pixels * (fb.color_format <= FB::ColorFormat::RGBA4 ? FB::BytesPerColorPixel(fb.color_format) : 4)};
    const IrqRules::FbWrite depth{fb.allow_depth_stencil_write != 0, fb.GetDepthBufferPhysicalAddress(),
                                  pixels * (fb.depth_format == FB::DepthFormat::D16 ? 2 : 4)};
    return IrqRules::DrawWritesOpenFcram(color, depth, [&memory](PAddr s, u32 n) { return memory.RasterizerCachesAll(s, n); });
}

u64 HashMix(u64 h, const u8* p, u32 size) {
    if (!p || size == 0)
        return h * 31 + 7;
    return h * 0x100000001B3ull ^ Common::ComputeHash64<Common::HashAlgo64::CityHash>(p, size);
}

// predasyncchk dry walk: the bytes GuardDraw's ranges cover (indices, and each loader's array
// from the lowest to the highest index used), hashed
u64 HashDraw(Memory::MemorySystem& memory, const Pica::RegsInternal& R, bool indexed, u64 h) {
    const auto& pl = R.pipeline;
    const u32 count = pl.num_vertices;
    if (count == 0)
        return h;
    if (count > (1u << 20)) // (a racy register value: no real draw is this big; hash bounded)
        return h * 31 + 3;
    const PAddr base = pl.vertex_attributes.GetPhysicalBaseAddress();
    u32 lo, hi;
    if (indexed) {
        const PAddr at = base + pl.index_array.offset;
        const bool wide = pl.index_array.format != 0;
        const u8* src = memory.GetPhysicalPointer(at);
        if (!src)
            return h * 31 + 1;
        h = HashMix(h, src, count * (wide ? 2 : 1));
        lo = 0xFFFF;
        hi = 0;
        for (u32 k = 0; k < count; k++) {
            const u32 index = wide ? static_cast<u32>(src[2 * k] | (src[2 * k + 1] << 8)) : src[k];
            lo = std::min(lo, index);
            hi = std::max(hi, index);
        }
    } else {
        lo = pl.vertex_offset;
        hi = lo + count - 1;
    }
    for (const auto& loader : pl.vertex_attributes.attribute_loaders) {
        if (loader.component_count == 0 || loader.byte_count == 0)
            continue;
        const PAddr start = base + loader.data_offset + lo * loader.byte_count;
        h = HashMix(h, memory.GetPhysicalPointer(start), (hi - lo + 1) * loader.byte_count);
    }
    return h;
}

} // namespace

bool g_pred_split = false; // predsplit=1 (with meas=1): list read pass timed apart from the copy
std::atomic<u32> g_pred_bound_hits{0};
namespace {
volatile u32 pred_sink = 0;
}

#define AZAHAR_HOT [[gnu::always_inline]] inline

// One WalkList: the walk over a command list and the lists it jumps to, as PicaCore runs them
class IrqPredictor::ListWalker {
public:
    ListWalker(IrqPredictor& p_, Memory::MemorySystem& memory_)
        : p(p_), memory(memory_), R(p_.all.internal),
          // meas=1 only on the emulation thread (the predasync worker times whole jobs; WiiUMeas
          // isn't thread-safe)
          meas(WiiUMeas::g_on && !p_.slot && !p_.dry),
          // lean: the words are guest (little-endian) memory
          swap(p_.lean && std::endian::native == std::endian::big),
          // The item this list goes into (Predict runs before its Push; predasync: after, with
          // its slot)
          guard_seq(!GpuThread::g_guard_on || p_.dry || p_.lean ? 0
                    : p_.slot                      ? static_cast<u32>(p_.slot->seq)
                                                   : static_cast<u32>(GpuThread::NextSeq())) {}

    void Run(PAddr list, u32 size);

private:
    static constexpr u32 NumRegs = Pica::RegsInternal::NUM_REGS;
    static constexpr u32 IrqRequest = PICA_REG_INDEX(irq_request);
    static constexpr u32 Trigger0 = PICA_REG_INDEX(pipeline.command_buffer.trigger[0]);
    static constexpr u32 DrawArrays = PICA_REG_INDEX(pipeline.trigger_draw);
    static constexpr u32 DrawIndexed = PICA_REG_INDEX(pipeline.trigger_draw_indexed);
    static constexpr u32 ImmValue0 =
        PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[0]);
    // Bound on one command's walk (lists followed, words read): a list rewritten under the async
    // walk (predasync worker) can chain back into itself, and an endless walk on core 0 would hold
    // the core (pa35 freeze: DSP worker starved). Past the bound the prediction fails.
    static constexpr u32 MaxLists = 4096;
    static constexpr u64 MaxWords = u64{16} << 20;

    void Reset(PAddr addr, u32 bytes, std::vector<u32>& words);
    void Copy(const u8* src, std::vector<u32>& words);
    void Special(u32 id);
    void Draw(u32 id);
    void Immediate(u32 id);
    void Write1(u32 id, u32 value, u32 mask);
    bool Command();
    void Batch(u32 id, u32 mask, const u32* extra, u32 count);
    void Sequential(u32 id, u32 mask, const u32* extra, u32 count);
    void LogMeas() const;
    u32 Rd(u32 v) const {
        return swap ? Common::swap32(v) : v;
    }

    IrqPredictor& p;
    Memory::MemorySystem& memory;
    Pica::RegsInternal& R;
    const bool meas;
    const bool swap;
    const u32 guard_seq;
    u32 guard_draws = 0; // draws so far in this item, numbered as PicaCore::DrawArrays runs them
    const u32* head = nullptr;
    u32 length = 0, index = 0;
    // Each list is read once, straight into the copy the GPU thread runs
    // meas=1: the copies' time (allocation, fill, byte swap), and the words and sub-lists copied
    u64 copy_ns = 0, copied_words = 0, guard_ns = 0, read_ns = 0;
    u32 lists = 0;
    u64 walked = 0;
    bool stop = false;
};

// The list at addr becomes the one walked (into words, unless lean)
AZAHAR_HOT void IrqPredictor::ListWalker::Reset(PAddr addr, u32 bytes, std::vector<u32>& words) {
    const auto t0 = meas ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const u8* src = memory.GetPhysicalPointer(addr);
    walked += bytes / 4;
    if (!src || ++lists > MaxLists || walked > MaxWords) {
        if (src)
            g_pred_bound_hits.fetch_add(1, std::memory_order_relaxed);
        p.failed = true;
        length = index = 0;
        return;
    }
    length = bytes / 4;
    index = 0;
    if (p.dry || p.hashing)
        p.hash_list = HashMix(p.hash_list, src, length * 4);
    if (p.lean) { // predasync=2 on the emulation thread: walk the guest words in place
        head = reinterpret_cast<const u32*>(src);
        return;
    }
    Copy(src, words);
    head = words.data();
    if (meas) {
        copy_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now() - t0)
                       .count();
        copied_words += length;
    }
}

// The list's words, host order, into words
AZAHAR_HOT void IrqPredictor::ListWalker::Copy(const u8* src, std::vector<u32>& words) {
    if (meas && g_pred_split) {
        // R3 ceiling: a read-only pass first (the cache misses on the guest list), so the copy
        // after it is the write + byte-swap part alone
        const auto r0 = std::chrono::steady_clock::now();
        u32 sum = 0;
        for (u32 i = 0; i < length; i += 8) // one load per 32-byte line
            sum += *reinterpret_cast<const volatile u32*>(src + i * 4);
        pred_sink += sum;
        read_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now() - r0)
                       .count();
    }
    if (ListPool::g_on && !p.dry && words.capacity() < length)
        words = ListPool::Take(length);
#ifdef __WIIU__
    if (g_pred_zero) {
        words.clear();
        words.reserve(length);
        const uintptr_t at = reinterpret_cast<uintptr_t>(words.data());
        for (uintptr_t line = (at + 31) & ~uintptr_t{31}; line + 32 <= at + length * 4; line += 32)
            asm volatile("dcbz 0,%0" : : "r"(line) : "memory");
    }
#endif
    words.resize(length);
    for (u32 i = 0; i < length; i++) {
        u32 le;
        std::memcpy(&le, src + i * 4, 4);
        words[i] = std::endian::native == std::endian::big ? Common::swap32(le) : le;
    }
}

// A special register after its write (PicaCore::HandleSpecialReg): only what changes the
// interrupts or their delays
AZAHAR_HOT void IrqPredictor::ListWalker::Special(u32 id) {
    if (id == IrqRequest) {
        if (PredAnyByteMatch(R.reg_array[id], R.irq_compare)) {
            p.out.emplace_back(Service::GSP::InterruptId::P3D, p.delay.CalculateAndResetDelay());
            p.info.push_back(p.delay.last_counts);
            if (R.irq_autostop)
                stop = true;
        }
    } else if (id == Trigger0 || id == Trigger0 + 1) {
        const u32 i = id - Trigger0;
        const PAddr addr = R.pipeline.command_buffer.GetPhysicalAddress(i);
        auto& sub = p.sub_lists.emplace_back(addr, std::vector<u32>{}).second;
        Reset(addr, R.pipeline.command_buffer.GetSize(i), sub);
        if (p.failed)
            p.sub_lists.pop_back();
    } else if (id == DrawArrays || id == DrawIndexed) {
        Draw(id);
    }
}

AZAHAR_HOT void IrqPredictor::ListWalker::Draw(u32 id) {
    p.delay.AddVertices(R.pipeline.num_vertices, R.pipeline.triangle_topology);
    p.fcram_write = p.fcram_write || (p.waits && DrawsToOpenFcram(memory, R));
    if (p.dry || p.hashing)
        p.hash_data = HashDraw(memory, R, id == DrawIndexed, p.hash_data);
    if (guard_seq) {
        // meas=1: vtxguard marking's share of the walk (BB1: must stay on core 1)
        const auto g0 = meas ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        GuardDraw(memory, R, id == DrawIndexed, guard_seq, ++guard_draws, p.slot);
        if (meas)
            guard_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - g0)
                            .count();
    }
}

// fcramwait: immediate-mode vertices (attribute index 15) draw without a trigger register
AZAHAR_HOT void IrqPredictor::ListWalker::Immediate(u32 id) {
    if (id - ImmValue0 < 3 && p.waits && !p.fcram_write && R.pipeline.vs_default_attributes_setup.index == 15)
        p.fcram_write = DrawsToOpenFcram(memory, R);
}

// PicaCore::WriteInternalReg
AZAHAR_HOT void IrqPredictor::ListWalker::Write1(u32 id, u32 value, u32 mask) {
    if (id >= NumRegs)
        return;
    if (g_list_fold && !p.dry && !p.lean && (id == 0x11C || id == 0x11D)) // the ScanCommandList marks, in the same walk
        GpuWriteMap::MarkTarget(id, value << 3);
    p.delay.AddCommands(1);
    const u32 m = PredExpand[mask];
    R.reg_array[id] = (R.reg_array[id] & ~m) | (value & m);
    Special(id);
    Immediate(id);
}

// One command (header, value, extra values) at index: false ends the walk
AZAHAR_HOT bool IrqPredictor::ListWalker::Command() {
    if (index % 2 != 0)
        index++;
    if (index + 1 >= length && index < length) {
        // A lone value without its header: the PICA core's fast path reads nothing, the slow
        // path reads past the end. Not followed.
        p.failed = true;
        return false;
    }
    if (index >= length)
        return false;
    const u32 value = Rd(head[index++]);
    const u32 header = Rd(head[index++]);
    const u32 id = header & 0xFFFF;
    const u32 mask = (header >> 16) & 0xF;
    const u32 count = (header >> 20) & 0xFF;
    const bool group = header >> 31;
    Write1(id, value, mask);
    if (count == 0)
        return true;
    if (index + count > length) {
        p.failed = true;
        return false;
    }
    const u32* extra = head + index;
    index += count;
    if (!group)
        Batch(id, mask, extra, count);
    else
        Sequential(id, mask, extra, count);
    return true;
}

// PicaCore::WriteInternalRegBatch: all counted, the last value written, then the special handler
// once per value
AZAHAR_HOT void IrqPredictor::ListWalker::Batch(u32 id, u32 mask, const u32* extra, u32 count) {
    if (g_list_fold && !p.dry && !p.lean && (id == 0x11C || id == 0x11D))
        for (u32 i = 0; i < count; i++)
            GpuWriteMap::MarkTarget(id, Rd(extra[i]) << 3);
    if (id >= NumRegs)
        return;
    p.delay.AddCommands(count);
    const u32 m = PredExpand[mask];
    R.reg_array[id] = (R.reg_array[id] & ~m) | (Rd(extra[count - 1]) & m);
    Immediate(id);
    if (id == IrqRequest || id == Trigger0 || id == Trigger0 + 1 || id == DrawArrays ||
        id == DrawIndexed)
        for (u32 i = 0; i < count && !stop; i++)
            Special(id);
}

// PicaCore::WriteInternalRegSequential, from id + 1
AZAHAR_HOT void IrqPredictor::ListWalker::Sequential(u32 id, u32 mask, const u32* extra, u32 count) {
    u32 first = id + 1, n = count;
    if (first + n > NumRegs) {
        if (first >= NumRegs)
            return;
        n = NumRegs - first;
    }
    std::array<u32, 256> extra_copy; // a jump may replace words
    std::memcpy(extra_copy.data(), extra, n * 4);
    if (swap)
        for (u32 i = 0; i < n; i++)
            extra_copy[i] = Common::swap32(extra_copy[i]);
    for (u32 i = 0; i < n && !stop; i++)
        Write1(first + i, extra_copy[i], mask);
}

void IrqPredictor::ListWalker::LogMeas() const {
    // ("ms" of the last two = millions of words, of sub-lists)
    static const char tag = 0;
    WiiUMeas::Service(&tag, "pred", "copy", 0, copy_ns);
    WiiUMeas::Service(&tag, "pred", "words", 1, copied_words);
    WiiUMeas::Service(&tag, "pred", "sublists", 2, p.sub_lists.size());
    WiiUMeas::Service(&tag, "pred", "guard", 3, guard_ns);
    if (g_pred_split) {
        WiiUMeas::Service(&tag, "pred", "read", 4, read_ns);
    }
}

void IrqPredictor::ListWalker::Run(PAddr list, u32 size) {
    p.first_addr = list;
    p.sub_lists.clear();
    Reset(list, size, p.first_list);
    while (index < length && !p.failed) {
        if (stop || !Command())
            break;
    }
    if (guard_seq)
        GpuThread::SetItemDraws(guard_draws, p.slot);
    if (meas)
        LogMeas();
}

void IrqPredictor::WalkList(Memory::MemorySystem& memory, PAddr list, u32 size) {
    ListWalker(*this, memory).Run(list, size);
}

bool IrqPredictor::Predict(const Service::GSP::Command& command, GPU& gpu, Pica::PicaCore& pica,
                           Memory::MemorySystem& memory) {
    using Service::GSP::CommandId;
    using Service::GSP::InterruptId;
    auto& p = *this;
    if (Settings::values.disable_right_eye_render.GetValue()) {
        p.stale = true; // the right-eye disabler may skip lists: not followed
        return false;
    }
    if (p.stale && !p.dry)
        Resync(pica);
    p.out.clear();
    p.info.clear();
    p.failed = false;
    p.waits = GpuThread::g_fcram_wait && !p.dry && !p.quiet;
    p.fcram_write = false;
    const bool src_waits = GpuThread::g_copy_src_wait && !p.dry && !p.quiet;
    auto& regs = p.all;
    switch (command.id) {
    case CommandId::RequestDma: {
        p.fcram_write = p.waits && WritesOpenFcram(memory, gpu.VirtualToPhysicalAddress(command.dma_request.dest_address),
                                                   command.dma_request.size);
        p.fcram_write = p.fcram_write ||
                        (src_waits && CopiesFromFcram(gpu.VirtualToPhysicalAddress(command.dma_request.source_address)));
        auto is_vram = [&](u32 addr) {
            return addr >= Memory::VRAM_VADDR && addr <= Memory::VRAM_VADDR_END;
        };
        p.out.emplace_back(InterruptId::DMA,
                           DelayGenerator::CalculateDelayNanoseconds(
                               DelayGenerator::GetCopyMode(is_vram(command.dma_request.source_address),
                                                           is_vram(command.dma_request.dest_address)),
                               false, command.dma_request.size));
        break;
    }
    case CommandId::SubmitCmdList: {
        auto& params = command.submit_gpu_cmdlist;
        auto& cmdbuffer = regs.internal.pipeline.command_buffer;
        cmdbuffer.addr[0].Assign(gpu.VirtualToPhysicalAddress(params.address) >> 3);
        cmdbuffer.size[0].Assign(params.size >> 3);
        cmdbuffer.trigger[0] = 1;
        WalkList(memory, cmdbuffer.GetPhysicalAddress(0), cmdbuffer.GetSize(0));
        cmdbuffer.trigger[0] = 0;
        break;
    }
    case CommandId::MemoryFill: {
        auto& params = command.memory_fill;
        auto& memfill = regs.memory_fill_config;
        const auto fill = [&](u32 index, u32 intr_index) {
            auto& config = memfill[index];
            if (!config.trigger)
                return;
            p.fcram_write = p.fcram_write || (p.waits && WritesOpenFcram(memory, config.GetStartAddress(),
                                                                           config.GetEndAddress() - config.GetStartAddress()));
            const u64 delay = DelayGenerator::CalculateDelayNanoseconds(
                DelayGenerator::GetCopyMode(true, config.IsVRAM()), true,
                config.GetEndAddress() - config.GetStartAddress());
            if (config.GetStartAddress() != 0) {
                if (intr_index == 0)
                    p.out.emplace_back(InterruptId::PSC0, delay);
                else if (intr_index == 1)
                    p.out.emplace_back(InterruptId::PSC1, delay);
            }
            config.trigger.Assign(0);
            config.finished.Assign(1);
        };
        const bool has_both_bufs = params.start1 != 0 && params.start2 != 0;
        if (params.start1 != 0) {
            memfill[0].address_start = gpu.VirtualToPhysicalAddress(params.start1) >> 3;
            memfill[0].address_end = gpu.VirtualToPhysicalAddress(params.end1) >> 3;
            memfill[0].value_32bit = params.value1;
            memfill[0].control = params.control1;
            fill(0, has_both_bufs ? std::numeric_limits<u32>::max() : 0);
        }
        if (params.start2 != 0) {
            memfill[1].address_start = gpu.VirtualToPhysicalAddress(params.start2) >> 3;
            memfill[1].address_end = gpu.VirtualToPhysicalAddress(params.end2) >> 3;
            memfill[1].value_32bit = params.value2;
            memfill[1].control = params.control2;
            fill(1, has_both_bufs ? 0 : 1);
        }
        break;
    }
    case CommandId::DisplayTransfer:
    case CommandId::TextureCopy: {
        auto& config = regs.display_transfer_config;
        if (command.id == CommandId::DisplayTransfer) {
            auto& params = command.display_transfer;
            config.input_address = gpu.VirtualToPhysicalAddress(params.in_buffer_address) >> 3;
            config.output_address = gpu.VirtualToPhysicalAddress(params.out_buffer_address) >> 3;
            config.input_size = params.in_buffer_size;
            config.output_size = params.out_buffer_size;
            config.flags = params.flags;
        } else {
            auto& params = command.texture_copy;
            config.input_address = gpu.VirtualToPhysicalAddress(params.in_buffer_address) >> 3;
            config.output_address = gpu.VirtualToPhysicalAddress(params.out_buffer_address) >> 3;
            config.texture_copy.size = params.size;
            config.texture_copy.input_size = params.in_width_gap;
            config.texture_copy.output_size = params.out_width_gap;
            config.flags = params.flags;
        }
        const u64 delay =
            config.is_texture_copy
                ? DelayGenerator::CalculateDelayNanoseconds(
                      DelayGenerator::GetCopyMode(config.IsInputVRAM(), config.IsOutputVRAM()), true,
                      config.texture_copy.size)
                : DelayGenerator::CalculateDelayNanoseconds(
                      DelayGenerator::GetCopyMode(config.IsInputVRAM(), config.IsOutputVRAM()), true,
                      config.input_width * config.input_height * BytesPerPixel(config.input_format));
        if (p.waits) {
            u32 bytes = config.output_width * config.output_height * BytesPerPixel(config.output_format);
            if (config.is_texture_copy) {
                const u32 line = config.texture_copy.output_width * 16, gap = config.texture_copy.output_gap * 16;
                bytes = config.texture_copy.size + (line ? config.texture_copy.size / line * gap : 0);
            }
            p.fcram_write = WritesOpenFcram(memory, config.GetPhysicalOutputAddress(), bytes);
        }
        p.fcram_write = p.fcram_write || (src_waits && CopiesFromFcram(config.GetPhysicalInputAddress()));
        config.trigger.Assign(0);
        p.out.emplace_back(InterruptId::PPF, delay);
        break;
    }
    default:
        break;
    }
    if (p.failed) {
        p.stale = true;
        return false;
    }
    if (p.fcram_write) {
        // (followed, so not stale: only its interrupts come from the GPU thread)
        GpuThread::g_fcram_waits.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (p.dry || p.quiet)
        return true;
    std::size_t k = 0;
    for (const auto& [id, delay] : p.out)
        GpuThread::PostPredicted(id, delay,
                                 id == Service::GSP::InterruptId::P3D && k < p.info.size() ? p.info[k++] : 0,
                                 p.slot ? p.slot->seq : 0);
    return true;
}

void IrqPredictor::Resync(Pica::PicaCore& pica) {
    if (slot) {
        // predasync worker: the items before this one have run (the GPU thread waits for this
        // slot); the emulation thread acks them at the drain, as WaitIdle did here
        GpuThread::WaitItemsBefore(slot->seq);
        slot->resynced = true;
    } else {
        GpuThread::WaitIdle();
    }
    all = pica.regs;
    delay = pica.delay_generator;
    stale = false;
}

IrqPredictor IrqPredictor::DryCopy(Pica::PicaCore& pica) {
    if (stale)
        Resync(pica);
    IrqPredictor d;
    d.dry = true;
    d.stale = false;
    d.all = all;
    d.delay = delay;
    return d;
}

} // namespace VideoCore
