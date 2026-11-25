// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <bit>
#include <cstring>
#include <limits>
#include "common/settings.h"
#include "common/swap.h"
#include "core/memory.h"
#include "video_core/gpu.h"
#include "video_core/gpu_copy_delay.h"
#include "video_core/gpu_irq_predictor.h"
#include "video_core/gpu_thread.h"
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

} // namespace

void IrqPredictor::WalkList(Memory::MemorySystem& memory, PAddr list, u32 size) {
    auto& p = *this;
    auto& R = p.all.internal;
    constexpr u32 NumRegs = Pica::RegsInternal::NUM_REGS;
    constexpr u32 IrqRequest = PICA_REG_INDEX(irq_request);
    constexpr u32 Trigger0 = PICA_REG_INDEX(pipeline.command_buffer.trigger[0]);
    constexpr u32 DrawArrays = PICA_REG_INDEX(pipeline.trigger_draw);
    constexpr u32 DrawIndexed = PICA_REG_INDEX(pipeline.trigger_draw_indexed);
    std::vector<u32> words;
    const u32* head = nullptr;
    u32 length = 0, index = 0;
    const auto reset = [&](PAddr addr, u32 bytes) {
        const u8* src = memory.GetPhysicalPointer(addr);
        if (!src) {
            p.failed = true;
            length = index = 0;
            return;
        }
        length = bytes / 4;
        index = 0;
        words.resize(length);
        for (u32 i = 0; i < length; i++) {
            u32 le;
            std::memcpy(&le, src + i * 4, 4);
            words[i] = std::endian::native == std::endian::big ? Common::swap32(le) : le;
        }
        head = words.data();
    };
    p.first_addr = list;
    reset(list, size);
    p.sub_lists.clear();
    if (!p.failed)
        p.first_list = words;
    bool stop = false;
    // A special register after its write (PicaCore::HandleSpecialReg): only what changes the
    // interrupts or their delays
    const auto special = [&](u32 id) {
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
            reset(addr, R.pipeline.command_buffer.GetSize(i));
            if (!p.failed)
                p.sub_lists.emplace_back(addr, words);
        } else if (id == DrawArrays || id == DrawIndexed) {
            p.delay.AddVertices(R.pipeline.num_vertices, R.pipeline.triangle_topology);
        }
    };
    const auto write1 = [&](u32 id, u32 value, u32 mask) { // PicaCore::WriteInternalReg
        if (id >= NumRegs)
            return;
        p.delay.AddCommands(1);
        const u32 m = PredExpand[mask];
        R.reg_array[id] = (R.reg_array[id] & ~m) | (value & m);
        special(id);
    };
    while (index < length && !p.failed) {
        if (stop)
            break;
        if (index % 2 != 0)
            index++;
        if (index + 1 >= length && index < length) {
            // A lone value without its header: the PICA core's fast path reads nothing, the slow
            // path reads past the end. Not followed.
            p.failed = true;
            break;
        }
        if (index >= length)
            break;
        const u32 value = head[index++];
        const u32 header = head[index++];
        const u32 id = header & 0xFFFF;
        const u32 mask = (header >> 16) & 0xF;
        const u32 count = (header >> 20) & 0xFF;
        const bool group = header >> 31;
        write1(id, value, mask);
        if (count == 0)
            continue;
        if (index + count > length) {
            p.failed = true;
            break;
        }
        const u32* extra = head + index;
        std::vector<u32> extra_copy(extra, extra + count); // a jump may replace words
        index += count;
        if (!group) {
            // PicaCore::WriteInternalRegBatch: all counted, the last value written, then the
            // special handler once per value
            if (id >= NumRegs)
                continue;
            p.delay.AddCommands(count);
            const u32 m = PredExpand[mask];
            R.reg_array[id] = (R.reg_array[id] & ~m) | (extra_copy[count - 1] & m);
            if (id == IrqRequest || id == Trigger0 || id == Trigger0 + 1 || id == DrawArrays ||
                id == DrawIndexed)
                for (u32 i = 0; i < count && !stop; i++)
                    special(id);
        } else {
            // PicaCore::WriteInternalRegSequential, from id + 1
            u32 first = id + 1, n = count;
            if (first + n > NumRegs) {
                if (first >= NumRegs)
                    continue;
                n = NumRegs - first;
            }
            for (u32 i = 0; i < n && !stop; i++)
                write1(first + i, extra_copy[i], mask);
        }
    }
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
    if (p.stale) {
        GpuThread::WaitIdle();
        p.all = pica.regs;
        p.delay = pica.delay_generator;
        p.stale = false;
    }
    p.out.clear();
    p.info.clear();
    p.failed = false;
    auto& regs = p.all;
    switch (command.id) {
    case CommandId::RequestDma: {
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
    std::size_t k = 0;
    for (const auto& [id, delay] : p.out)
        GpuThread::PostPredicted(id, delay,
                                 id == Service::GSP::InterruptId::P3D && k < p.info.size() ? p.info[k++] : 0);
    return true;
}

} // namespace VideoCore
