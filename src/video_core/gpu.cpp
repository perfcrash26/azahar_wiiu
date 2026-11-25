// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <vector>
#include "common/archives.h"
#include "common/settings.h"
#include "common/swap.h"
#include <bit>
#include <cstring>
#include "common/wiiu_perf.h"
#include "common/hacks/hack_manager.h"
#include "common/microprofile.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/service/gsp/gsp_gpu.h"
#include "core/hle/service/plgldr/plgldr.h"
#include "core/loader/loader.h"
#include "video_core/debug_utils/debug_utils.h"
#include "video_core/gpu.h"
#include "video_core/gpu_debugger.h"
#include "video_core/gpu_impl.h"
#include "video_core/gpu_copy_delay.h"
#include "video_core/gpu_irq_predictor.h"
#include "video_core/gpu_thread.h"
#include "video_core/gpu_write_map.h"
#include "video_core/wiiu_meas.h"
#include "video_core/pica/pica_core.h"
#include "video_core/pica/regs_lcd.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_software/sw_blitter.h"
#include "video_core/right_eye_disabler.h"
#include "video_core/video_core.h"

namespace VideoCore {

namespace {
IrqPredictor irq_predictor; // the one GPU's (emulation thread)
}

constexpr VAddr VADDR_LCD = 0x1ED02000;
constexpr VAddr VADDR_GPU = 0x1EF00000;


MICROPROFILE_DEFINE(GPU_DisplayTransfer, "GPU", "DisplayTransfer", MP_RGB(100, 100, 255));
MICROPROFILE_DEFINE(GPU_CmdlistProcessing, "GPU", "Cmdlist Processing", MP_RGB(100, 255, 100));

GPU::GPU(Core::System& system, Frontend::EmuWindow& emu_window,
         Frontend::EmuWindow* secondary_window)
    : right_eye_disabler{std::make_unique<RightEyeDisabler>(*this)},
      impl{std::make_unique<Impl>(system, emu_window, secondary_window)} {
    impl->vblank_event = impl->timing.RegisterEvent(
        "GPU::VBlankCallback",
        [this](uintptr_t user_data, s64 cycles_late) { VBlankCallback(user_data, cycles_late); });
    impl->timing.ScheduleEvent(FRAME_TICKS, impl->vblank_event);

    // Bind the rasterizer to the PICA GPU
    impl->pica.BindRasterizer(impl->rasterizer);
}

GPU::~GPU() = default;

PAddr GPU::VirtualToPhysicalAddress(VAddr addr) {
    if (addr == 0) {
        return 0;
    }

    if (addr >= Memory::VRAM_VADDR && addr <= Memory::VRAM_VADDR_END) {
        return addr - Memory::VRAM_VADDR + Memory::VRAM_PADDR;
    }
    if (addr >= Memory::LINEAR_HEAP_VADDR && addr <= Memory::LINEAR_HEAP_VADDR_END) {
        return addr - Memory::LINEAR_HEAP_VADDR + Memory::FCRAM_PADDR;
    }
    if (addr >= Memory::NEW_LINEAR_HEAP_VADDR && addr <= Memory::NEW_LINEAR_HEAP_VADDR_END) {
        return addr - Memory::NEW_LINEAR_HEAP_VADDR + Memory::FCRAM_PADDR;
    }
    PAddr plg_fb_addr;
    if (addr >= Memory::PLUGIN_3GX_FB_VADDR && addr <= Memory::PLUGIN_3GX_FB_VADDR_END &&
        (plg_fb_addr = impl->system.Memory().Plugin3GXFramebufferAddress())) {
        return addr - Memory::PLUGIN_3GX_FB_VADDR + plg_fb_addr;
    }

    LOG_ERROR(HW_Memory, "Unknown virtual address @ 0x{:08X}", addr);
    return addr;
}

std::atomic<u32> p3_calls[8];
std::atomic<u64> present_ticks{0};

namespace {
std::function<void()> vblank_hook;
}


void SetVBlankHook(std::function<void()> hook) {
    vblank_hook = std::move(hook);
}

void GPU::SetInterruptHandler(Service::GSP::InterruptHandler handler) {
    // With the GPU thread on, interrupts raised there go to the emulation thread's mailbox
    GpuThread::SetInterruptTarget(handler);
    auto routed = [handler](Service::GSP::InterruptId id, u64 delay) {
        if (GpuThread::Enabled() && GpuThread::OnGpuThread())
            GpuThread::PostInterrupt(id, delay);
        else
            handler(id, delay);
    };
    impl->signal_interrupt = routed;
    impl->pica.SetInterruptHandler(impl->signal_interrupt);
}

void GPU::FlushRegion(PAddr addr, u32 size) {
    WiiUMeas::GpuFlush(size);
    GpuThread::RunSync([&] { impl->rasterizer->FlushRegion(addr, size); });
}

void GPU::InvalidateRegion(PAddr addr, u32 size) {
    WiiUMeas::GpuInvalidate(size);
    GpuThread::RunSync([&] { impl->rasterizer->InvalidateRegion(addr, size); });
}

void GPU::ClearAll(bool flush) {
    GpuThread::RunSync([&] { impl->rasterizer->ClearAll(flush); });
}

void GPU::Execute(const Service::GSP::Command& command) {
    p3_calls[3]++;
    if (GpuThread::Enabled() && !GpuThread::OnGpuThread()) {
        MarkGpuWrites(command);
        // DMA copies through the process that queued it
        auto process = impl->system.Kernel().GetCurrentProcess();
        const bool predicted = GpuThread::Predicting() && irq_predictor.Predict(command, *this, impl->pica, impl->memory);
        if (predicted && command.id == Service::GSP::CommandId::SubmitCmdList) {
            // The GPU thread may run this after the game has rewritten the list
            GpuThread::Push(
                [this, command, process, words = std::move(irq_predictor.first_list),
                 subs = std::move(irq_predictor.sub_lists),
                 addr = irq_predictor.first_addr]() mutable {
                    impl->pica.preloaded = std::move(words);
                    impl->pica.preloaded_addr = addr;
                    impl->pica.preloaded_sub.assign(std::make_move_iterator(subs.begin()),
                                                    std::make_move_iterator(subs.end()));
                    ExecuteOn(command, *process);
                });
            return;
        }
        GpuThread::Push([this, command, process] { ExecuteOn(command, *process); }, false,
                        !predicted);
        return;
    }
    ExecuteOn(command, *impl->system.Kernel().GetCurrentProcess());
}


// Emulation thread, as a GSP command is queued for the GPU thread: the FCRAM it will write
void GPU::MarkGpuWrites(const Service::GSP::Command& command) {
    using Service::GSP::CommandId;
    switch (command.id) {
    case CommandId::RequestDma:
        GpuWriteMap::Mark(VirtualToPhysicalAddress(command.dma_request.dest_address),
                          command.dma_request.size);
        break;
    case CommandId::SubmitCmdList:
        GpuWriteMap::ScanCommandList(
            VirtualToPhysicalAddress(command.submit_gpu_cmdlist.address),
            command.submit_gpu_cmdlist.size, [this](PAddr addr, u32) {
                return reinterpret_cast<const u32*>(impl->memory.GetPhysicalPointer(addr));
            });
        break;
    case CommandId::MemoryFill: {
        const auto& p = command.memory_fill;
        if (p.start1 && p.end1 > p.start1)
            GpuWriteMap::Mark(VirtualToPhysicalAddress(p.start1), p.end1 - p.start1);
        if (p.start2 && p.end2 > p.start2)
            GpuWriteMap::Mark(VirtualToPhysicalAddress(p.start2), p.end2 - p.start2);
        break;
    }
    case CommandId::DisplayTransfer: {
        const auto& p = command.display_transfer;
        const u32 width = p.out_buffer_size & 0xFFFF, height = p.out_buffer_size >> 16;
        GpuWriteMap::Mark(VirtualToPhysicalAddress(p.out_buffer_address), width * height * 4);
        break;
    }
    case CommandId::TextureCopy: {
        const auto& p = command.texture_copy;
        // the output may be strided: generous (gaps up to as much again, plus 1 MB)
        GpuWriteMap::Mark(VirtualToPhysicalAddress(p.out_buffer_address), p.size * 2 + (1u << 20));
        break;
    }
    default:
        break;
    }
}

void GPU::ExecuteOn(const Service::GSP::Command& command, Kernel::Process& process) {
    using Service::GSP::CommandId;
    auto& regs = impl->pica.regs;

    switch (command.id) {
    case CommandId::RequestDma: {
        impl->system.Memory().RasterizerFlushVirtualRegion(
            command.dma_request.source_address, command.dma_request.size, Memory::FlushMode::Flush);
        impl->system.Memory().RasterizerFlushVirtualRegion(command.dma_request.dest_address,
                                                           command.dma_request.size,
                                                           Memory::FlushMode::Invalidate);

        // TODO(Subv): These memory accesses should not go through the application's memory mapping.
        // They should go through the GSP module's memory mapping.
        impl->memory.CopyBlock(process, command.dma_request.dest_address,
                               command.dma_request.source_address, command.dma_request.size);

        auto is_vram = [&](u32 addr) {
            return addr >= Memory::VRAM_VADDR && addr <= Memory::VRAM_VADDR_END;
        };

        u64 delay = DelayGenerator::CalculateDelayNanoseconds(
            DelayGenerator::GetCopyMode(is_vram(command.dma_request.source_address),
                                        is_vram(command.dma_request.dest_address)),
            false, command.dma_request.size);

        impl->signal_interrupt(Service::GSP::InterruptId::DMA, delay);
        break;
    }
    case CommandId::SubmitCmdList: {
        auto& params = command.submit_gpu_cmdlist;
        auto& cmdbuffer = regs.internal.pipeline.command_buffer;

        // Write to the command buffer GPU registers
        cmdbuffer.addr[0].Assign(VirtualToPhysicalAddress(params.address) >> 3);
        cmdbuffer.size[0].Assign(params.size >> 3);
        cmdbuffer.trigger[0] = 1;

        // Trigger processing of the command list
        SubmitCmdList(0);
        break;
    }
    case CommandId::MemoryFill: {
        auto& params = command.memory_fill;
        auto& memfill = regs.memory_fill_config;

        // Write to the memory fill GPU registers.
        // If both buffers are set GSP dispatches PSC0 only.
        const bool has_both_bufs = params.start1 != 0 && params.start2 != 0;
        if (params.start1 != 0) {
            memfill[0].address_start = VirtualToPhysicalAddress(params.start1) >> 3;
            memfill[0].address_end = VirtualToPhysicalAddress(params.end1) >> 3;
            memfill[0].value_32bit = params.value1;
            memfill[0].control = params.control1;
            MemoryFill(0, has_both_bufs ? std::numeric_limits<u32>::max() : 0);
        }
        if (params.start2 != 0) {
            memfill[1].address_start = VirtualToPhysicalAddress(params.start2) >> 3;
            memfill[1].address_end = VirtualToPhysicalAddress(params.end2) >> 3;
            memfill[1].value_32bit = params.value2;
            memfill[1].control = params.control2;
            MemoryFill(1, has_both_bufs ? 0 : 1);
        }
        break;
    }
    case CommandId::DisplayTransfer: {
        auto& params = command.display_transfer;
        auto& display_transfer = regs.display_transfer_config;

        // Write to the transfer engine GPU registers.
        display_transfer.input_address = VirtualToPhysicalAddress(params.in_buffer_address) >> 3;
        display_transfer.output_address = VirtualToPhysicalAddress(params.out_buffer_address) >> 3;
        display_transfer.input_size = params.in_buffer_size;
        display_transfer.output_size = params.out_buffer_size;
        display_transfer.flags = params.flags;
        display_transfer.trigger.Assign(1);

        // Trigger the display transfer.
        MemoryTransfer();
        break;
    }
    case CommandId::TextureCopy: {
        auto& params = command.texture_copy;
        auto& texture_copy = regs.display_transfer_config;

        // Write to the transfer engine GPU registers.
        texture_copy.input_address = VirtualToPhysicalAddress(params.in_buffer_address) >> 3;
        texture_copy.output_address = VirtualToPhysicalAddress(params.out_buffer_address) >> 3;
        texture_copy.texture_copy.size = params.size;
        texture_copy.texture_copy.input_size = params.in_width_gap;
        texture_copy.texture_copy.output_size = params.out_width_gap;
        texture_copy.flags = params.flags;
        texture_copy.trigger.Assign(1);

        // Trigger the texture copy.
        MemoryTransfer();
        break;
    }
    case CommandId::CacheFlush: {
        // Rasterizer flushing handled elsewhere in CPU read/write and other GPU handlers
        // Use command.cache_flush.regions to implement this handler
        break;
    }
    default:
        LOG_ERROR(HW_GPU, "Unknown command {:#08X}", command.id.Value());
    }

    // Notify debugger that a GSP command was processed.
    if (impl->debug_context) {
        impl->debug_context->OnEvent(Pica::DebugContext::Event::GSPCommandProcessed, &command);
    }
}

void GPU::SetBufferSwap(u32 screen_id, const Service::GSP::FrameBufferInfo& info) {
    p3_calls[6]++;
    if (GpuThread::Enabled() && !GpuThread::OnGpuThread()) {
        GpuThread::Push([this, screen_id, info] { SetBufferSwap(screen_id, info); });
        return;
    }
    const PAddr phys_address_left = VirtualToPhysicalAddress(info.address_left);
    const PAddr phys_address_right = VirtualToPhysicalAddress(info.address_right);
    {
        // What the game asks for, once per distinct screen setup (the 180-pixel-stride RGBA8
        // framebuffer question)
        static std::vector<std::array<u32, 4>> seen;
        const std::array<u32, 4> key{screen_id, phys_address_left, info.format, info.stride};
        if (seen.size() < 64 && std::find(seen.begin(), seen.end(), key) == seen.end()) {
            seen.push_back(key);
            LOG_INFO(HW_GPU, "FBINFO screen {} fb {} {:08x} format {:08x} stride {} shown {}",
                     screen_id, info.active_fb, phys_address_left, info.format, info.stride,
                     info.shown_fb);
        }
    }

    // Update framebuffer properties.
    auto& framebuffer = impl->pica.regs.framebuffer_config[screen_id];
    if (info.active_fb == 0) {
        framebuffer.address_left1 = phys_address_left;
        framebuffer.address_right1 = phys_address_right;
    } else {
        framebuffer.address_left2 = phys_address_left;
        framebuffer.address_right2 = phys_address_right;
    }

    framebuffer.stride = info.stride;
    framebuffer.format = info.format;
    framebuffer.active_fb = info.shown_fb;

    if (screen_id == 0 && WiiUMeas::g_on) {
        static PAddr meas_last = 0;
        const PAddr shown =
            framebuffer.active_fb == 0 ? framebuffer.address_left1 : framebuffer.address_left2;
        if (shown != meas_last) {
            meas_last = shown;
            WiiUMeas::Frame();
        }
    }

    // Wii U frameskip: a top-screen swap ends a game frame (games at 30 fps swap every other
    // VBlank, so counting VBlanks would skip none or all of their draws). Only a swap to another
    // buffer counts: some games re-swap the same one every VBlank.
    auto& pica = impl->pica;
    if (screen_id == 0 && pica.frameskip != 0) {
        static PAddr last_shown = 0;
        const PAddr shown =
            framebuffer.active_fb == 0 ? framebuffer.address_left1 : framebuffer.address_left2;
        if (shown != last_shown) {
            last_shown = shown;
            pica.shown_frame_skipped = pica.skip_draws;
            pica.skip_draws = (++pica.game_frames % (pica.frameskip + 1)) != 0;
        }
    }

    // Notify debugger about the buffer swap.
    if (impl->debug_context) {
        impl->debug_context->OnEvent(Pica::DebugContext::Event::BufferSwapped, nullptr);
    }

    if (screen_id == 0) {
        MicroProfileFlip();
        impl->system.perf_stats->EndGameFrame();
        right_eye_disabler->ReportEndFrame();
    }
}

void GPU::SetColorFill(const Pica::ColorFill& fill) {
    p3_calls[6]++;
    if (GpuThread::Enabled() && !GpuThread::OnGpuThread()) {
        GpuThread::Push([this, fill] { SetColorFill(fill); });
        return;
    }
    impl->pica.regs_lcd.color_fill_top = fill;
    impl->pica.regs_lcd.color_fill_bottom = fill;
}

u32 GPU::ReadReg(VAddr addr) {
    p3_calls[5]++;
    GpuThread::WaitIdle();
    switch (addr & 0xFFFFF000) {
    case VADDR_LCD: {
        const u32 offset = addr - VADDR_LCD;
        const u32 index = offset / sizeof(u32);
        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::RegsLcd::NumIds());
        return impl->pica.regs_lcd[index];
    }
    case VADDR_GPU:
    case VADDR_GPU + 0x1000: {
        const u32 offset = addr - VADDR_GPU;
        const u32 index = offset / sizeof(u32);
        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::PicaCore::Regs::NUM_REGS);
        return impl->pica.regs.reg_array[index];
    }
    default:
        UNREACHABLE_MSG("Read from unknown GPU address {:#08X}", addr);
    }
}

void GPU::WriteReg(VAddr addr, u32 data) {
    p3_calls[4]++;
    if (GpuThread::Enabled() && !GpuThread::OnGpuThread()) {
        // Direct writes to the fill/transfer engines or the PICA registers (command lists) can
        // start GPU writes the write map can't see: stop trusting it
        const u32 offset = addr - VADDR_GPU;
        if ((addr & 0xFFFFF000) != VADDR_LCD &&
            ((offset >= 0x10 && offset < 0x30) || (offset >= 0xC00 && offset < 0xC40) ||
             offset >= 0x1000))
            GpuWriteMap::Disable("direct GPU register write");
        // Fills, transfers and command lists started this way are not predicted (predictirq):
        // wait for them, and resync the predictor's registers before the next prediction
        irq_predictor.MarkStale();
        GpuThread::Push([this, addr, data] { WriteReg(addr, data); }, false, true);
        return;
    }
    switch (addr & 0xFFFFF000) {
    case VADDR_LCD: {
        const u32 offset = addr - VADDR_LCD;
        const u32 index = offset / sizeof(u32);
        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::RegsLcd::NumIds());
        impl->pica.regs_lcd[index] = data;
        break;
    }
    case VADDR_GPU:
    case VADDR_GPU + 0x1000: {
        const u32 offset = addr - VADDR_GPU;
        const u32 index = offset / sizeof(u32);

        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::PicaCore::Regs::NUM_REGS);
        impl->pica.regs.reg_array[index] = data;
        {
            // Direct writes to the screen format/stride/address (the FBINFO question)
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

        // Handle registers that trigger GPU actions
        switch (index) {
        case GPU_REG_INDEX(memory_fill_config[0].trigger):
            MemoryFill(0, 0);
            break;
        case GPU_REG_INDEX(memory_fill_config[1].trigger):
            MemoryFill(1, 1);
            break;
        case GPU_REG_INDEX(display_transfer_config.trigger):
            MemoryTransfer();
            break;
        case GPU_REG_INDEX(internal.pipeline.command_buffer.trigger[0]):
            SubmitCmdList(0);
            break;
        case GPU_REG_INDEX(internal.pipeline.command_buffer.trigger[1]):
            SubmitCmdList(1);
            break;
        default:
            break;
        }
        break;
    }
    default:
        UNREACHABLE_MSG("Write to unknown GPU address {:#08X}", addr);
    }
}

VideoCore::RendererBase& GPU::Renderer() {
    return *impl->renderer;
}

Pica::PicaCore& GPU::PicaCore() {
    return impl->pica;
}

const Pica::PicaCore& GPU::PicaCore() const {
    return impl->pica;
}

GraphicsDebugger& GPU::Debugger() {
    return impl->gpu_debugger;
}

void GPU::ApplyPerProgramSettings(u64 program_ID) {
    auto hack = Common::Hacks::hack_manager.GetHack(
        Common::Hacks::HackType::ACCURATE_MULTIPLICATION, program_ID);
    bool use_accurate_mul = Settings::values.shaders_accurate_mul.GetValue();
    if (hack) {
        switch (hack->mode) {
        case Common::Hacks::HackAllowMode::DISALLOW:
            use_accurate_mul = false;
            break;
        case Common::Hacks::HackAllowMode::FORCE:
            use_accurate_mul = true;
            break;
        case Common::Hacks::HackAllowMode::ALLOW:
        default:
            break;
        }
    }
    impl->rasterizer->SetAccurateMul(use_accurate_mul);
}

void GPU::SubmitCmdList(u32 index) {
    // Check if a command list was triggered.
    auto& config = impl->pica.regs.internal.pipeline.command_buffer;
    if (!config.trigger[index]) {
        return;
    }

    MICROPROFILE_SCOPE(GPU_CmdlistProcessing);
    p3_calls[7]++;
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Gpu);

    // Forward command list processing to the PICA core.
    const PAddr addr = config.GetPhysicalAddress(index);
    const u32 size = config.GetSize(index);
    impl->pica.ProcessCmdList(addr, size,
                              !right_eye_disabler->ShouldAllowCmdQueueTrigger(addr, size));
    config.trigger[index] = 0;
}

void GPU::MemoryFill(u32 index, u32 intr_index) {
    // Check if a memory fill was triggered.
    auto& config = impl->pica.regs.memory_fill_config[index];
    if (!config.trigger) {
        return;
    }

    // Perform memory fill.
    if (!impl->rasterizer->AccelerateFill(config)) {
        impl->sw_blitter->MemoryFill(config);
    }

    // Treat fill as texture transfer from VRAM
    u64 delay = DelayGenerator::CalculateDelayNanoseconds(
        DelayGenerator::GetCopyMode(true, config.IsVRAM()), true,
        config.GetEndAddress() - config.GetStartAddress());

    // It seems that it won't signal interrupt if "address_start" is zero.
    // TODO: hwtest this
    if (config.GetStartAddress() != 0) {
        if (intr_index == 0) {
            impl->signal_interrupt(Service::GSP::InterruptId::PSC0, delay);
        } else if (intr_index == 1) {
            impl->signal_interrupt(Service::GSP::InterruptId::PSC1, delay);
        }
    }

    // Reset "trigger" flag and set the "finish" flag
    // This was confirmed to happen on hardware even if "address_start" is zero.
    config.trigger.Assign(0);
    config.finished.Assign(1);
}

void GPU::MemoryTransfer() {
    // Check if a transfer was triggered.
    auto& config = impl->pica.regs.display_transfer_config;
    if (!config.trigger.Value()) {
        return;
    }

    MICROPROFILE_SCOPE(GPU_DisplayTransfer);
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Transfer);

    // Notify debugger about the display transfer.
    if (impl->debug_context) {
        impl->debug_context->OnEvent(Pica::DebugContext::Event::IncomingDisplayTransfer, nullptr);
    }

    u64 delay{};
    // Perform memory transfer
    if (config.is_texture_copy) {
        if (!impl->rasterizer->AccelerateTextureCopy(config)) {
            impl->sw_blitter->TextureCopy(config);
        }
        delay = DelayGenerator::CalculateDelayNanoseconds(
            DelayGenerator::GetCopyMode(config.IsInputVRAM(), config.IsOutputVRAM()), true,
            config.texture_copy.size);
    } else {
        if (right_eye_disabler->ShouldAllowDisplayTransfer(config.GetPhysicalInputAddress(),
                                                           config.input_height)) {
            if (!impl->rasterizer->AccelerateDisplayTransfer(config)) {
                impl->sw_blitter->DisplayTransfer(config);
            }
        }
        delay = DelayGenerator::CalculateDelayNanoseconds(
            DelayGenerator::GetCopyMode(config.IsInputVRAM(), config.IsOutputVRAM()), true,
            config.input_width * config.input_height * BytesPerPixel(config.input_format));
    }

    // Complete transfer.
    config.trigger.Assign(0);
    impl->signal_interrupt(Service::GSP::InterruptId::PPF, delay);
}

void GPU::VBlankCallback(std::uintptr_t user_data, s64 cycles_late) {
    if (vblank_hook)
        vblank_hook();
    // Signal to GSP that GPU interrupt has occurred
    impl->signal_interrupt(Service::GSP::InterruptId::PDC0, 0);
    impl->signal_interrupt(Service::GSP::InterruptId::PDC1, 0);

    // Present renderered frame. With the GPU thread on, the emulation runs at most two
    // presents ahead of it. The fence makes the interrupts of the work queued two frames back
    // deliverable at a fixed emulated time, whatever the GPU thread's speed.
    GpuThread::FrameFence();
    GpuThread::ThrottleSwaps();
    // The frame limiter's emulated time, read here: on the GPU thread it would race the timers
    const auto now_us = impl->timing.GetGlobalTimeUs();
    const u64 now_ticks = impl->timing.GetGlobalTicks();
    GpuThread::Push([this, now_us, now_ticks] {
        present_ticks = now_ticks;
        impl->renderer->SetFrameTime(now_us);
        impl->renderer->SwapBuffers();
    }, true);
    static u32 vblanks = 0;
    if (++vblanks % 300 == 0) {
        LOG_INFO(HW_GPU,
                 "P3CALLS per 300 vblanks: flush={} invalidate={} flush+inv={} execute={} "
                 "writereg={} readreg={} swap/fill={} cmdlists={}",
                 p3_calls[0].load(), p3_calls[1].load(), p3_calls[2].load(), p3_calls[3].load(),
                 p3_calls[4].load(), p3_calls[5].load(), p3_calls[6].load(), p3_calls[7].load());
        for (auto& c : p3_calls)
            c = 0;
    }

    // Reschedule recurrent event
    impl->timing.ScheduleEvent(FRAME_TICKS - cycles_late, impl->vblank_event);
}

void GPU::RecreateRenderer(Frontend::EmuWindow& emu_window, Frontend::EmuWindow* secondary_window) {
    // Reset the renderer (this will destroy OpenGL resources)
    impl->renderer.reset();

    // Create a new renderer
    impl->renderer =
        VideoCore::CreateRenderer(emu_window, secondary_window, impl->pica, impl->system);
    impl->rasterizer = impl->renderer->Rasterizer();

    // Rebind the rasterizer to the PICA GPU
    impl->pica.BindRasterizer(impl->rasterizer);

    // Update the sw_blitter with the new rasterizer
    impl->sw_blitter = std::make_unique<SwRenderer::SwBlitter>(impl->memory, impl->rasterizer);

    // Re-apply per-game configuration and reload disk shader cache
    u64 program_id{};
    impl->system.GetAppLoader().ReadProgramId(program_id);
    ApplyPerProgramSettings(program_id);
    if (Settings::values.use_disk_shader_cache) {
        impl->renderer->Rasterizer()->LoadDefaultDiskResources(false, nullptr);
    }

    // Mark ALL GPU registers as dirty so current state gets uploaded to new renderer
    impl->pica.dirty_regs.SetAllDirty();

    // Also mark shader setups as dirty so uniforms get re-uploaded and
    // stale pointers to the old rasterizer's JIT cache are cleared.
    impl->pica.vs_setup.uniforms_dirty = true;
    impl->pica.vs_setup.f_dirty = {~u64{0}, ~u64{0}};
    impl->pica.vs_setup.cached_shader = nullptr;
    impl->pica.gs_setup.uniforms_dirty = true;
    impl->pica.gs_setup.cached_shader = nullptr;

    // Mark all cached LUT/table state in pica as dirty
    impl->pica.lighting.lut_dirty = impl->pica.lighting.LutAllDirty;
    impl->pica.fog.lut_dirty = true;
    impl->pica.proctex.table_dirty = impl->pica.proctex.TableAllDirty;
}

void GPU::ReleaseRenderer() {
    // Just reset the renderer to release OpenGL resources
    // Don't null out rasterizer pointer as it will become dangling
    impl->renderer.reset();
    impl->sw_blitter.reset();
    LOG_INFO(HW_GPU, "Renderer released for context destroy");
}

template <class Archive>
void GPU::serialize(Archive& ar, const u32 file_version) {
    ar & impl->pica;
    irq_predictor.MarkStale();
}

SERIALIZE_IMPL(GPU)

} // namespace VideoCore
