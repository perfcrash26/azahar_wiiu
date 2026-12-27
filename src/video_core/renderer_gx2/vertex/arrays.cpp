// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The vertex data of a hardware-vertex draw: one GX2 attribute buffer per PICA loader, bound in
// place (I4 gx2_vtxinplace, vtxinplace) or copied from emulated memory (gathered, repacked for
// Latte's alignment), the default attributes, and the fetch shader for the stream layout.

#include <algorithm>
#include <bit>
#include <cstring>
#include <gx2/draw.h>
#include <gx2/mem.h>
#include <gx2/shaders.h>
#include <fmt/format.h>
#include "common/alignment.h"
#include "common/hash.h"
#include "common/wiiu_perf.h"
#include "core/memory.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/diag/draw_counters.h"
#include "video_core/renderer_gx2/diag/census.h"
#include "video_core/renderer_gx2/diag/vertex_debug.h"
#include "video_core/renderer_gx2/vertex/attrib_format.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/gs_route.h"
#include "video_core/renderer_gx2/vertex/hw_draw.h"
#include "video_core/renderer_gx2/vertex/vcache_gx2.h"
#include "video_core/renderer_gx2/vertex/word_fetch.h"
#include "video_core/wiiu_meas.h"

namespace GX2 {

static_assert(WordFetch::Type8 == GX2_ATTRIB_TYPE_8 && WordFetch::Type8_8 == GX2_ATTRIB_TYPE_8_8 &&
              WordFetch::Type8_8_8_8 == GX2_ATTRIB_TYPE_8_8_8_8 &&
              WordFetch::FlagInteger == GX2_ATTRIB_FLAG_INTEGER &&
              WordFetch::FlagSigned == GX2_ATTRIB_FLAG_SIGNED &&
              WordFetch::FlagScaled == GX2_ATTRIB_FLAG_SCALED);
static_assert(Vertex::AttribMasks[1] >> 16 == ((0u << 8) | WordFetch::SelZero) &&
              (Vertex::AttribMasks[1] & 0xFF) == WordFetch::SelOne);

// The location of input register reg in the program (cached per pipeline)
s32 RasterizerGX2::Pipeline::RegLocation(u32 reg) const {
    s8& cached = reg_locations[reg & 15];
    if (cached == -2) {
        cached = static_cast<s8>(
            AttribLocation(program.vertex, fmt::format("vs_in_typed_reg{}", reg).c_str()));
    }
    return cached;
}

using Pica::PipelineRegs;
using Vertex::g_count;
using Vertex::g_opt;

namespace {
// Indexed draws whose indices span much more than they use copy only the used vertices (MK7:
// ~23-vertex draws spanning up to 1.5 MB of vertex data; copying the span was 54% of a hwlit
// frame on the console, p11). gather = used source vertices in first-use order, compact = the
// new index of each index. Tags avoid clearing the 64K-entry tables per draw.
std::vector<u32> gather, compact;
std::array<u32, 65536> remap_tag{}, remap_slot{};
u32 remap_gen = 0;

// vcensus (diag/census.h): the first array refused in place in this draw, and the census helpers
struct CensusRefused {
    u32 loader;
    Census::Why why;
};
CensusRefused census_refused{~0u, Census::Why::Count};
bool census_tried = false; // the draw being bound tried in place first (BindVertexArrays; not GS draws)

Census::CopyFacts CensusFacts(Memory::MemorySystem& memory, PAddr addr, u32 size, bool repack, bool gather) {
    Census::CopyFacts f;
    const bool guard = VideoCore::GpuThread::g_guard_on;
    f.overlay = guard && VideoCore::GpuThread::OverlayPointer(addr) != nullptr;
    f.written = guard && !f.overlay && memory.GuardWritten(addr, size);
    f.repack = repack;
    f.gather = gather;
    return f;
}

// One copied array: its reason, and whether this guest range (index_min..index_max of the loader)
// held the same bytes the last time it was copied
void CensusCopy(Memory::MemorySystem& memory, u32 loader, bool tried_place, PAddr addr, u32 copy_bytes,
                const u8* span, u32 span_bytes, bool repack, bool gather) {
    Census::CopyFacts f = CensusFacts(memory, addr, copy_bytes, repack, gather);
    f.tried_place = tried_place;
    f.bind_refused = tried_place && census_refused.loader == loader &&
                     census_refused.why == Census::Why::BindFail;
    const u64 contents = span ? Common::ComputeHash64(span, span_bytes) : 0;
    Census::g_copy_window.Copy(Census::Classify(f), Census::g_reuse.Observe(addr, span_bytes, contents), copy_bytes);
}
} // namespace

inline const std::vector<u32>& RasterizerGX2::GatherCompact() {
    return compact;
}

inline void RasterizerGX2::PlanGather(HwDraw& d) {
    if (!(d.is_indexed && d.count < d.vertex_count / 2))
        return;
    if (++remap_gen == 0) {
        remap_tag.fill(0);
        remap_gen = 1;
    }
    gather.clear();
    compact.resize(d.count);
    const u8* const source = d.index_source;
    for (u32 k = 0; k < d.count; k++) {
        const u32 index =
            d.index_u16 ? static_cast<u32>(source[2 * k] | (source[2 * k + 1] << 8)) : source[k];
        if (remap_tag[index] != remap_gen) {
            remap_tag[index] = remap_gen;
            remap_slot[index] = static_cast<u32>(gather.size());
            gather.push_back(index);
        }
        compact[k] = remap_slot[index];
    }
    d.use_gather = gather.size() < d.vertex_count / 2;
}

inline void RasterizerGX2::PlanCopies(HwDraw& d) {
    // I4: indexed draws try the in-place binding first (no gather); a fallback gathers then
    if (!(g_opt.vip_on && d.is_indexed))
        PlanGather(d);
    else if (d.count < d.vertex_count / 2)
        g_count.vip_gather_saved++;
    d.copied = d.use_gather ? static_cast<u32>(gather.size()) : d.vertex_count;
}

inline u8* RasterizerGX2::ArraySource(const HwDraw& d, u32 data_offset, u32 stride, bool from_zero) {
    // A loader's array as this draw must see it: its first used vertex, or (from_zero) where vertex
    // 0 would be (vtxguard copies hold exactly such ranges, so a base address alone can name
    // another draw's copy)
    const u32 min = d.index_min;
    if (!VideoCore::GpuThread::g_overlay_range)
        return memory.GetPhysicalPointer(d.base_address + data_offset + (from_zero ? 0 : min * stride));
    u8* p = memory.GetPhysicalPointer(d.base_address + data_offset + min * stride, d.vertex_count * stride);
    return p && from_zero ? p - min * stride : p;
}

inline bool RasterizerGX2::GpuMayReadLate(PAddr addr, u32 size) {
    // Whether the GPU may read this guest memory after the GPU thread is done with the draw (not a
    // copy, not written by the CPU since)
    return !(VideoCore::GpuThread::g_guard_on &&
             (VideoCore::GpuThread::OverlayPointer(addr) != nullptr || memory.GuardWritten(addr, size)));
}

inline bool RasterizerGX2::BindVertexArrays(HwDraw& d, const Pipeline& pipeline) {
    const bool try_place = g_opt.vip_on && d.is_indexed;
    census_refused = {~0u, Census::Why::Count};
    census_tried = try_place;
    if (try_place) {
        d.placed = BindLoaderArrays(d, pipeline, true);
        if (d.placed) {
            g_count.vip_draws++;
            if (Census::g_copies) [[unlikely]]
                Census::g_copy_window.draws_placed++;
            return true;
        }
        // I4 fallback: the old path from scratch (gather, copies, rebased indices)
        g_count.vip_fallbacks++;
        if (Census::g_copies) [[unlikely]] {
            Census::g_copy_window.draws_fellback++;
            if (census_refused.why != Census::Why::Count)
                Census::g_copy_window.fallback_why[static_cast<u32>(census_refused.why)]++;
        }
        d.stream_count = 0;
        d.buffer_index = 0;
        d.streams = {};
        PlanGather(d);
        d.copied = d.use_gather ? static_cast<u32>(gather.size()) : d.vertex_count;
        g_count.gathered += d.use_gather ? 1 : 0;
    } else if (Census::g_copies) [[unlikely]] {
        Census::g_copy_window.draws_untried++;
    }
    const bool bound = BindLoaderArrays(d, pipeline, false);
    census_tried = false;
    return bound;
}

inline bool RasterizerGX2::BindLoaderArrays(HwDraw& d, const Pipeline& pipeline, bool place) {
    const auto& attributes = regs.pipeline.vertex_attributes;
    for (u32 li = 0; li < std::size(attributes.attribute_loaders); li++) {
        const auto& loader = attributes.attribute_loaders[li];
        if (loader.component_count == 0 || loader.byte_count == 0)
            continue;
        if (!BindLoaderArray(d, pipeline, li, place))
            return false;
    }
    return true;
}

inline void RasterizerGX2::AddLoaderStreams(HwDraw& d, const Pipeline& pipeline, LoaderLayout& l) {
    const auto& attributes = regs.pipeline.vertex_attributes;
    const auto& loader = attributes.attribute_loaders[l.loader];
    u32 offset = 0;
    for (u32 comp = 0; comp < loader.component_count && comp < 12; ++comp) {
        const u32 attribute = loader.GetComponent(comp);
        if (attribute >= 12) {
            // 12-15: 4, 8, 12 or 16 bytes of padding
            offset = Common::AlignUp(offset, 4u);
            offset += (attribute - 11) * 4;
            continue;
        }
        const u32 elements = attributes.GetNumElements(attribute);
        if (elements == 0)
            continue;
        offset = Common::AlignUp(offset, attributes.GetElementSizeInBytes(attribute));
        const u32 reg = regs.vs.GetRegisterForAttribute(attribute);
        const bool feeds_reg = d.source_attr[reg] == static_cast<s32>(attribute) &&
                               !attributes.IsDefaultAttribute(attribute);
        const s32 location = feeds_reg ? pipeline.RegLocation(reg) : -1;
        if (location >= 0 && d.stream_count < d.streams.size()) {
            const auto format = attributes.GetFormat(attribute);
            GX2AttribStream& stream = d.streams[d.stream_count++];
            stream.location = static_cast<u32>(location);
            stream.buffer = d.buffer_index;
            stream.offset = offset;
            const bool as_int = g_opt.int_attributes && format != PipelineRegs::VertexAttributeFormat::FLOAT;
            stream.format = as_int ? Vertex::AttribFormatInt(format, elements, g_opt.fetch_8_8_as_8888)
                                   : Vertex::AttribFormat(format, elements, g_opt.fetch_8_8_as_8888);
            stream.type = GX2_ATTRIB_INDEX_PER_VERTEX;
            stream.aluDivisor = 0;
            stream.mask = as_int ? Vertex::AttribMasksInt[elements] : Vertex::AttribMasks[elements];
            const bool swap16 = g_opt.s16_swapped_copy && as_int && elements >= 2 &&
                                format == PipelineRegs::VertexAttributeFormat::SHORT;
            stream.endianSwap = swap16 ? GX2_ENDIAN_SWAP_8_IN_16 : Vertex::GuestSwap;
            if (d.gs_instanced) // from a word-swapped copy (PlanRepack, CopyArrayRepacked)
                stream.endianSwap = static_cast<GX2EndianSwapMode>(
                    GsGpu::InstanceStreamSwap(static_cast<u32>(stream.format), stream.endianSwap));
            l.stream_bytes[d.stream_count - 1 - l.first_stream] =
                elements * attributes.GetElementSizeInBytes(attribute);
        }
        offset += attributes.GetStride(attribute);
    }
}

inline void RasterizerGX2::PlanRepack(HwDraw& d, LoaderLayout& l, u32 byte_count) {
    // vtxalign: an unaligned stride or attribute offset gets a repacked copy (never in place)
    l.stride = byte_count;
    if (g_opt.word_fetch) {
        PlanWordFetch(d, l, byte_count);
    } else {
        if (g_opt.vertex_align) {
            // (an in-place array also moves its streams by the base address modulo the buffer alignment)
            l.repack = (byte_count & 3) != 0 || (g_opt.vertices_in_place && (l.data_addr & 3) != 0);
            for (u32 s = l.first_stream; s < d.stream_count; s++)
                l.repack |= (d.streams[s].offset & 3) != 0;
        }
        if (g_opt.s16_swapped_copy || d.gs_instanced) [[unlikely]] {
            for (u32 s = l.first_stream; s < d.stream_count; s++)
                l.repack |= d.streams[s].endianSwap != Vertex::GuestSwap;
        }
    }
    if (!l.repack)
        return;
    u32 packed = 0;
    for (u32 s = l.first_stream; s < d.stream_count; s++) {
        l.source_offset[s - l.first_stream] = d.streams[s].offset;
        d.streams[s].offset = packed;
        packed += Common::AlignUp(l.stream_bytes[s - l.first_stream], 4u);
    }
    l.stride = std::max(packed, 4u);
    if (g_opt.dump_vertex_glsl)
        VertexDebug::LogRepack(byte_count, l.stride, d.use_gather, &d.streams[l.first_stream],
                               l.source_offset.data(), l.stream_bytes.data(),
                               d.stream_count - l.first_stream);
}

inline void RasterizerGX2::PlanWordFetch(HwDraw& d, LoaderLayout& l, u32 byte_count) {
    // vtxwordfetch: PlanRepack's rule, with unaligned byte streams fetched as 8_8_8_8 from the
    // aligned word that holds them (vertex/word_fetch.h) instead of a repack of the whole array
    const u32 n = d.stream_count - l.first_stream;
    std::array<WordFetch::Stream, 12> in{};
    for (u32 i = 0; i < n; i++) {
        const GX2AttribStream& s = d.streams[l.first_stream + i];
        in[i] = {static_cast<u32>(s.format), l.stream_bytes[i], s.offset, s.endianSwap != Vertex::GuestSwap};
    }
    const auto plan = WordFetch::PlanLoader(byte_count, g_opt.vertices_in_place && (l.data_addr & 3) != 0,
                                            in.data(), n, g_opt.vertex_align, g_opt.s16_swapped_copy || d.gs_instanced,
                                            true);
    l.repack = plan.repack;
    if (!plan.word)
        return;
    for (u32 i = 0; i < n; i++) {
        if (!(plan.word & (1u << i)))
            continue;
        GX2AttribStream& s = d.streams[l.first_stream + i];
        const WordFetch::Fetch f = WordFetch::Rewrite(in[i], s.mask);
        s.offset = f.offset;
        s.format = static_cast<GX2AttribFormat>(f.format);
        s.mask = f.mask;
    }
    if constexpr (Vertex::kLogCounts) {
        g_count.word_streams += static_cast<u32>(std::popcount(plan.word));
        g_count.word_arrays++;
    }
}

inline bool RasterizerGX2::BindLoaderArray(HwDraw& d, const Pipeline& pipeline, u32 li, bool place) {
    const auto& loader = regs.pipeline.vertex_attributes.attribute_loaders[li];
    LoaderLayout l{};
    l.loader = li;
    l.first_stream = d.stream_count;
    AddLoaderStreams(d, pipeline, l);
    l.data_addr = d.base_address + loader.data_offset + d.index_min * loader.byte_count;
    {
        WiiUPerf::Scope flush_scope(WiiUPerf::Sub::Gx2VtxFlush);
        res_cache.FlushRegion(l.data_addr, loader.byte_count * d.vertex_count);
    }
    PlanRepack(d, l, loader.byte_count);
    l.data_size = loader.byte_count * d.copied;
    if (WiiUMeas::g_repeat && !d.use_gather)
        DrawCounters::HashArray(d.rep_data, memory.GetPhysicalPointer(l.data_addr), l.data_size);
    // vtxguard: never in place from a copy (freed after the item) or from pages the CPU writes
    // (GX2 reads in-place arrays after the GPU thread is done with them)
    l.guarded_dynamic = VideoCore::GpuThread::g_guard_on &&
                        (VideoCore::GpuThread::OverlayPointer(l.data_addr) != nullptr ||
                         memory.GuardWritten(l.data_addr, l.data_size));
    if (place)
        return PlaceLoaderArray(d, l);
    u8* const in_place = g_opt.vertices_in_place && !d.use_gather && !l.guarded_dynamic && !l.repack
                             ? memory.GetPhysicalPointer(l.data_addr)
                             : nullptr;
    if (!in_place && Census::g_copies) [[unlikely]]
        CensusCopy(memory, li, census_tried, l.data_addr,
                   l.repack ? l.stride * d.copied : l.data_size,
                   ArraySource(d, loader.data_offset, loader.byte_count, false), loader.byte_count * d.vertex_count,
                   l.repack, d.use_gather);
    if (in_place)
        BindArrayWhereItIs(d, l, in_place, loader.byte_count);
    else if (l.repack)
        CopyArrayRepacked(d, l, loader.data_offset, loader.byte_count);
    else
        CopyArray(d, l, loader.data_offset, loader.byte_count);
    d.buffer_index++;
    return true;
}

inline bool RasterizerGX2::PlaceLoaderArray(HwDraw& d, const LoaderLayout& l) {
    // I4: the array from vertex 0, read where it is; the GPU fetches only the indexed vertices
    // (min..max, flushed and guard-checked as on the old path)
    const auto& loader = regs.pipeline.vertex_attributes.attribute_loaders[l.loader];
    const u32 size = loader.byte_count;
    u8* const p0 = ArraySource(d, loader.data_offset, size, true);
    u8* const pmin = ArraySource(d, loader.data_offset, size, false);
    std::array<u32, 12> offs{};
    for (u32 s = l.first_stream; s < d.stream_count; s++)
        offs[s - l.first_stream] = d.streams[s].offset;
    const auto bind = InPlace::Place(reinterpret_cast<uintptr_t>(p0), reinterpret_cast<uintptr_t>(pmin),
                                     d.index_min, d.index_max, size, offs.data(),
                                     d.stream_count - l.first_stream, GX2_VERTEX_BUFFER_ALIGNMENT);
    if (l.repack || l.guarded_dynamic || !bind.ok) {
        if (Census::g_copies && census_refused.loader == ~0u) [[unlikely]] {
            Census::CopyFacts f = CensusFacts(memory, l.data_addr, l.data_size, l.repack, d.use_gather);
            f.bind_refused = !bind.ok;
            census_refused = {l.loader, Census::Classify(f)};
        }
        return false;
    }
    for (u32 s = l.first_stream; s < d.stream_count; s++)
        d.streams[s].offset += bind.delta;
    // sync=all (k5pdirty): CPU lines of the used span flushed, GPU vertex cache dropped
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, pmin, size * d.vertex_count + 16);
    memory.GuardInPlace(l.data_addr, l.data_size);
    GX2SetAttribBuffer(d.buffer_index, bind.size, size, reinterpret_cast<void*>(bind.base));
    g_count.inplace_arrays++;
    d.buffer_index++;
    return true;
}

inline void RasterizerGX2::BindArrayWhereItIs(HwDraw& d, const LoaderLayout& l, u8* in_place, u32 byte_count) {
    // vtxinplace=1 (A/B): GX2 reads the guest array where it is (FCRAM/VRAM are MEM2, GPU-visible);
    // the base goes down to the buffer alignment and the streams move up
    const u32 delta = reinterpret_cast<uintptr_t>(in_place) & (GX2_VERTEX_BUFFER_ALIGNMENT - 1);
    for (u32 s = l.first_stream; s < d.stream_count; s++)
        d.streams[s].offset += delta;
    u8* base = in_place - delta;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, base, l.data_size + delta + 16);
    memory.GuardInPlace(l.data_addr, l.data_size);
    GX2SetAttribBuffer(d.buffer_index, l.data_size + delta + 16, byte_count, base);
    g_count.inplace_arrays++;
}

inline void RasterizerGX2::CopyArrayRepacked(HwDraw& d, const LoaderLayout& l, u32 data_offset, u32 byte_count) {
    // One attribute at a time into its aligned slot; the padding stays zero (counted here, once per
    // copy: PlanRepack also runs in a failed I4 attempt)
    const u32 packed_size = l.stride * d.copied;
    if (VCache::g_on) [[unlikely]]
        VCache::Instance().stats.skip_repack++;
    g_count.repacked_arrays++;
    g_count.repacked_bytes += packed_size;
    u8* data = stream.Allocate(packed_size + 16, GX2_VERTEX_BUFFER_ALIGNMENT);
    std::memset(data, 0, packed_size + 16);
    const u8* source = ArraySource(d, data_offset, byte_count, d.use_gather);
    for (u32 j = 0; j < d.copied; j++) {
        const u8* vertex = source + (d.use_gather ? gather[j] : j) * byte_count;
        u8* out = data + j * l.stride;
        for (u32 s = l.first_stream; s < d.stream_count; s++)
            std::memcpy(out + d.streams[s].offset, vertex + l.source_offset[s - l.first_stream],
                        l.stream_bytes[s - l.first_stream]);
        if (g_opt.s16_swapped_copy || d.gs_instanced) [[unlikely]] {
            for (u32 s = l.first_stream; s < d.stream_count; s++) {
                u8* v = out + d.streams[s].offset;
                if (d.streams[s].endianSwap == GX2_ENDIAN_SWAP_8_IN_32) { // gsgpu float streams
                    GsGpu::SwapWords(v, l.stream_bytes[s - l.first_stream]);
                    continue;
                }
                for (u32 b = 0; d.streams[s].endianSwap != Vertex::GuestSwap &&
                                b + 1 < l.stream_bytes[s - l.first_stream]; b += 2)
                    std::swap(v[b], v[b + 1]);
            }
        }
    }
    StreamBuffer::Commit(data, packed_size + 16, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
    WiiUMeas::VertexBytes(packed_size);
    GX2SetAttribBuffer(d.buffer_index, packed_size + 16, l.stride, data);
}

inline void RasterizerGX2::CopyArray(HwDraw& d, const LoaderLayout& l, u32 data_offset, u32 byte_count) {
    // vcache (vertex/vcache.h): a whole-range copy whose bytes match the kept copy binds that copy
    if (VCache::g_on) {
        if (d.use_gather) {
            VCache::Instance().stats.skip_gather++;
        } else if (const u8* source = ArraySource(d, data_offset, byte_count, false)) {
            const VCache::Use kept = VCache::Instance().Get({l.data_addr, l.data_size, byte_count}, source);
            if (kept.buffer) {
                if (kept.written) {
                    StreamBuffer::Commit(kept.buffer, l.data_size + VCache::kTail,
                                         GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
                    WiiUMeas::VertexBytes(l.data_size);
                }
                GX2SetAttribBuffer(d.buffer_index, l.data_size + VCache::kTail, byte_count, kept.buffer);
                return;
            }
        }
    }
    // +16: a 3-element 8/16-bit attribute is fetched as 4 elements
    u8* data = stream.Allocate(l.data_size + 16, GX2_VERTEX_BUFFER_ALIGNMENT);
    ZeroLines(data, l.data_size);
    if (d.use_gather) {
        const u8* source = ArraySource(d, data_offset, byte_count, true);
        for (u32 j = 0; j < d.copied; j++)
            std::memcpy(data + j * byte_count, source + gather[j] * byte_count, byte_count);
    } else {
        std::memcpy(data, ArraySource(d, data_offset, byte_count, false), l.data_size);
    }
    StreamBuffer::Commit(data, l.data_size + 16, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
    WiiUMeas::VertexBytes(l.data_size);
    GX2SetAttribBuffer(d.buffer_index, l.data_size + 16, byte_count, data);
}

inline void RasterizerGX2::BindDefaultAttributes(HwDraw& d, const Pipeline& pipeline, bool instanced) {
    // Default (constant) attributes for the inputs no loader fills: one float4 each, the same for
    // every vertex: per instance (a draw is one instance), or for instanced draws (gsgpu) per
    // vertex with stride 0
    const auto& attributes = regs.pipeline.vertex_attributes;
    constexpr u32 default_buffer = 15;
    std::array<float, 64> defaults{};
    u32 default_count = 0;
    for (u32 i = 0; i < 16; ++i) {
        if (!attributes.IsDefaultAttribute(i))
            continue;
        const u32 reg = regs.vs.GetRegisterForAttribute(i);
        if (d.source_attr[reg] != static_cast<s32>(i))
            continue;
        const s32 location = pipeline.RegLocation(reg);
        if (location < 0 || d.stream_count >= d.streams.size())
            continue;
        const auto& value = pica.input_default_attributes[i];
        defaults[default_count * 4 + 0] = value.x.ToFloat32();
        defaults[default_count * 4 + 1] = value.y.ToFloat32();
        defaults[default_count * 4 + 2] = value.z.ToFloat32();
        defaults[default_count * 4 + 3] = value.w.ToFloat32();
        GX2AttribStream& stream = d.streams[d.stream_count++];
        stream.location = static_cast<u32>(location);
        stream.buffer = default_buffer;
        stream.offset = default_count * 16;
        stream.format = GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32;
        stream.type = instanced ? GX2_ATTRIB_INDEX_PER_VERTEX : GX2_ATTRIB_INDEX_PER_INSTANCE;
        stream.aluDivisor = instanced ? 0 : 1;
        stream.mask = Vertex::AttribMasks[4];
        stream.endianSwap = GX2_ENDIAN_SWAP_DEFAULT;
        default_count++;
    }
    if (!default_count)
        return;
    const u32 size = default_count * 16;
    u8* data = this->stream.Allocate(size, GX2_VERTEX_BUFFER_ALIGNMENT);
    std::memcpy(data, defaults.data(), size);
    StreamBuffer::Commit(data, size, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
    GX2SetAttribBuffer(default_buffer, size, instanced ? 0 : 16, data);
}

inline void RasterizerGX2::BindFetchShader(const HwDraw& d) {
    // The fetch shader for this layout (cached: layouts repeat). fetchmemo: the same stream layout
    // bytes as the previous draw: the same fetch shader (map entries are never removed)
    static std::array<GX2AttribStream, 32> memo_streams{};
    static u32 memo_stream_count = ~0u;
    static const GX2FetchShader* memo_fetch = nullptr;
    const u32 n = d.stream_count;
    if (g_fetch_memo && n == memo_stream_count &&
        std::memcmp(memo_streams.data(), d.streams.data(), n * sizeof(GX2AttribStream)) == 0) {
        SetFetchShaderCached(memo_fetch);
        return;
    }
    const u64 layout_hash = Common::ComputeHash64(d.streams.data(), n * sizeof(GX2AttribStream));
    auto fetch_it = fetch_shaders.find(layout_hash);
    if (fetch_it == fetch_shaders.end()) {
        FetchShader fetch;
        const u32 size = GX2CalcFetchShaderSizeEx(n, GX2_FETCH_SHADER_TESSELLATION_NONE,
                                                  GX2_TESSELLATION_MODE_DISCRETE);
        fetch.program = AllocGPU(size, GX2_SHADER_PROGRAM_ALIGNMENT);
        GX2InitFetchShaderEx(&fetch.shader, static_cast<u8*>(fetch.program), n, d.streams.data(),
                             GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, fetch.program, size);
        fetch_it = fetch_shaders.emplace(layout_hash, fetch).first;
    }
    SetFetchShaderCached(&fetch_it->second.shader);
    if (g_fetch_memo) {
        std::memcpy(memo_streams.data(), d.streams.data(), n * sizeof(GX2AttribStream));
        memo_stream_count = n;
        memo_fetch = &fetch_it->second.shader;
    }
}

} // namespace GX2
