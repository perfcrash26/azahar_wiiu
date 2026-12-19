// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <array>
#include <atomic>
#include <cstring>
#include <string>
#include <coreinit/cache.h>
#include <coreinit/foreground.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/memexpheap.h>
#include <coreinit/memfrmheap.h>
#include <coreinit/memheap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/display.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <gx2/swap.h>
#include <gx2/texture.h>
#include <gx2/utils.h>
#include <proc_ui/procui.h>
#include <sysapp/launch.h>
#include "azahar_wiiu/output/gx2_output.h"
#include "common/wiiu/udplog.h"
#include "common/logging/log.h"
#include "common/wiiu/perf.h"
#include "video_core/renderer_gx2/core/util.h"

namespace GX2Output {

bool g_release_blank = false;

namespace {

constexpr u32 TV_WIDTH = 1280, TV_HEIGHT = 720;
constexpr u32 DRC_WIDTH = 854, DRC_HEIGHT = 480;
constexpr u32 CMD_BUFFER_SIZE = 0x400000;
constexpr u32 FRAME_HEAP_TAG = 0x43545241; // "CTRA"
constexpr GX2SurfaceFormat SCAN_FORMAT = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;

bool active = false;
bool initialized = false;
bool in_foreground = false;
bool external_procui = false; // gx2core2 split: ProcUI belongs to the main thread
// gx2core2 HOME handshake (main thread <-> GX2 thread)
enum HomeState : int { HomeNone, HomeRequested, HomeReleased, HomeResumeNow, HomeQuitNow };
std::atomic<int> home_state{HomeNone};
bool exiting = false;
bool exiting_started = false;
bool shown = false;
OSTime start_time = 0;

void* cmd_buffer = nullptr;
GX2TVRenderMode tv_mode = GX2_TV_RENDER_MODE_WIDE_720P;
GX2ColorBuffer tv_buffer{}, drc_buffer{};
void* tv_scan = nullptr;
void* drc_scan = nullptr;
u32 tv_scan_size = 0, drc_scan_size = 0;
GX2ContextState* state = nullptr;

GX2::Program program;
s32 sampler_location = -1;
GX2Sampler sampler{};
bool program_tried = false;

// Quad vertices (x, y, u, v) and texture copies, a ring so the GPU can still read earlier ones
constexpr u32 RING = 32;
float* vertex_ring = nullptr;
std::array<GX2Texture, RING> texture_ring{};
u32 ring_pos = 0;

GX2ColorBuffer* current = nullptr;
u32 current_w = 0, current_h = 0;

constexpr const char* VERTEX_SHADER = R"(#version 430 core
layout(location = 0) in vec2 position;
layout(location = 1) in vec2 texcoord;
out vec2 frag_texcoord;
void main() {
    frag_texcoord = texcoord;
    gl_Position = vec4(position, 0.0, 1.0);
}
)";

constexpr const char* PIXEL_SHADER = R"(#version 430 core
in vec2 frag_texcoord;
out vec4 color;
layout(binding = 0) uniform sampler2D source;
void main() {
    color = vec4(texture(source, frag_texcoord).rgb, 1.0);
}
)";

constexpr GX2::VertexAttrib ATTRIBS[] = {
    {"position", 0, 2},
    {"texcoord", 8, 2},
};

void InitColorBuffer(GX2ColorBuffer& buffer, u32 width, u32 height) {
    std::memset(&buffer, 0, sizeof(buffer));
    GX2Surface& s = buffer.surface;
    s.use = GX2_SURFACE_USE_TEXTURE_COLOR_BUFFER_TV;
    s.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    s.width = width;
    s.height = height;
    s.depth = 1;
    s.mipLevels = 1;
    s.format = SCAN_FORMAT;
    s.aa = GX2_AA_MODE1X;
    s.tileMode = GX2_TILE_MODE_DEFAULT;
    buffer.viewNumSlices = 1;
    GX2CalcSurfaceSizeAndAlignment(&s);
    GX2InitColorBufferRegs(&buffer);
}

// Foreground memory: colour buffers in MEM1, scan buffers in the foreground bucket. Both are
// only ours while the app is in the foreground.
bool AcquireForeground() {
    MEMHeapHandle mem1 = MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM1);
    MEMHeapHandle fg = MEMGetBaseHeapHandle(MEM_BASE_HEAP_FG);
    MEMRecordStateForFrmHeap(mem1, FRAME_HEAP_TAG);
    MEMRecordStateForFrmHeap(fg, FRAME_HEAP_TAG);
    tv_scan = MEMAllocFromFrmHeapEx(fg, tv_scan_size, GX2_SCAN_BUFFER_ALIGNMENT);
    drc_scan = MEMAllocFromFrmHeapEx(fg, drc_scan_size, GX2_SCAN_BUFFER_ALIGNMENT);
    tv_buffer.surface.image = MEMAllocFromFrmHeapEx(mem1, tv_buffer.surface.imageSize,
                                                    tv_buffer.surface.alignment);
    drc_buffer.surface.image = MEMAllocFromFrmHeapEx(mem1, drc_buffer.surface.imageSize,
                                                     drc_buffer.surface.alignment);
    if (!tv_scan || !drc_scan || !tv_buffer.surface.image || !drc_buffer.surface.image) {
        LOG_CRITICAL(Frontend, "GX2 output: out of foreground memory");
        return false;
    }
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU, tv_scan, tv_scan_size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU, drc_scan, drc_scan_size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU, tv_buffer.surface.image, tv_buffer.surface.imageSize);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU, drc_buffer.surface.image,
                  drc_buffer.surface.imageSize);
    GX2SetTVBuffer(tv_scan, tv_scan_size, tv_mode, SCAN_FORMAT, GX2_BUFFERING_MODE_DOUBLE);
    GX2SetTVScale(TV_WIDTH, TV_HEIGHT);
    GX2SetDRCBuffer(drc_scan, drc_scan_size, GX2_DRC_RENDER_MODE_SINGLE, SCAN_FORMAT,
                    GX2_BUFFERING_MODE_DOUBLE);
    GX2SetDRCScale(DRC_WIDTH, DRC_HEIGHT);
    in_foreground = true;
    shown = false;
    return true;
}

void ReleaseForeground() {
    if (!in_foreground)
        return;
    GX2DrawDone();
    if (g_release_blank) {
        // relblank=1 (A/B, exit-screen line): stop scanning out of the scan buffers before their
        // foreground memory goes back (Swap enables the outputs again after the next acquire)
        GX2SetTVEnable(FALSE);
        GX2SetDRCEnable(FALSE);
    }
    MEMFreeByStateToFrmHeap(MEMGetBaseHeapHandle(MEM_BASE_HEAP_FG), FRAME_HEAP_TAG);
    MEMFreeByStateToFrmHeap(MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM1), FRAME_HEAP_TAG);
    tv_scan = drc_scan = nullptr;
    tv_buffer.surface.image = drc_buffer.surface.image = nullptr;
    in_foreground = false;
}

u32 OnAcquire(void*) {
    if (!exiting_started)
        LOG_INFO(Frontend, "GX2 output: foreground acquired");
    AcquireForeground();
    return 0;
}

u32 OnRelease(void*) {
    if (exiting_started) // the logger is stopped by now
        WiiUPerf::SetPhase("exitto-release");
    else
        LOG_INFO(Frontend, "GX2 output: foreground released");
    ReleaseForeground();
    return 0;
}

void MakeCurrent() {
    GX2SetContextState(state);
    GX2::ContextLost(); // the backend's cached binds are not ours (and ours are not its)
}

} // namespace

bool Active() {
    return active;
}

void SetActive(bool on) {
    active = on;
}

void SetExternalProcUI(bool on) {
    external_procui = on;
}

bool HomeRelease(u32 timeout_ms) {
    int expected = HomeNone;
    home_state.compare_exchange_strong(expected, HomeRequested);
    for (u32 waited = 0; home_state.load() != HomeReleased; waited += 10) {
        if (waited >= timeout_ms)
            return false;
        OSSleepTicks(OSMillisecondsToTicks(10));
    }
    return true;
}

void HomeResume() {
    home_state = HomeResumeNow;
}

void HomeQuit() {
    home_state = HomeQuitNow;
}

u32 Ticks() {
    if (!start_time)
        start_time = OSGetSystemTime();
    return static_cast<u32>(OSTicksToMilliseconds(OSGetSystemTime() - start_time));
}

bool Init() {
    Ticks();
    if (!external_procui)
        ProcUIInit(&OSSavesDone_ReadyToRelease);

    cmd_buffer = MEMAllocFromDefaultHeapEx(CMD_BUFFER_SIZE, 0x100);
    if (!cmd_buffer) {
        LOG_CRITICAL(Frontend, "GX2 output: no command buffer");
        return false;
    }
    u32 attributes[] = {GX2_INIT_CMD_BUF_BASE, reinterpret_cast<u32>(cmd_buffer),
                        GX2_INIT_CMD_BUF_POOL_SIZE, CMD_BUFFER_SIZE,
                        GX2_INIT_ARGC, 0,
                        GX2_INIT_ARGV, 0,
                        GX2_INIT_END};
    GX2Init(attributes);

    switch (GX2GetSystemTVScanMode()) {
    case GX2_TV_SCAN_MODE_480I:
    case GX2_TV_SCAN_MODE_480P:
        tv_mode = GX2GetSystemTVAspectRatio() == GX2_ASPECT_RATIO_4_3
                      ? GX2_TV_RENDER_MODE_STANDARD_480P
                      : GX2_TV_RENDER_MODE_WIDE_480P;
        break;
    default:
        // Also on a 1080 TV: the colour buffer is 1280x720 and the scaler takes 720p up (a
        // 1080p scan buffer showed the 720p copy zoomed in on the console; Cemu scales it)
        tv_mode = GX2_TV_RENDER_MODE_WIDE_720P;
        break;
    }
    u32 unused = 0;
    GX2CalcTVSize(tv_mode, SCAN_FORMAT, GX2_BUFFERING_MODE_DOUBLE, &tv_scan_size, &unused);
    GX2CalcDRCSize(GX2_DRC_RENDER_MODE_SINGLE, SCAN_FORMAT, GX2_BUFFERING_MODE_DOUBLE,
                   &drc_scan_size, &unused);
    InitColorBuffer(tv_buffer, TV_WIDTH, TV_HEIGHT);
    InitColorBuffer(drc_buffer, DRC_WIDTH, DRC_HEIGHT);
    if (!AcquireForeground())
        return false;
    if (!external_procui) {
        ProcUIRegisterCallback(PROCUI_CALLBACK_ACQUIRE, OnAcquire, nullptr, 100);
        ProcUIRegisterCallback(PROCUI_CALLBACK_RELEASE, OnRelease, nullptr, 100);
    }

    state = static_cast<GX2ContextState*>(
        GX2::AllocGPU(sizeof(GX2ContextState), GX2_CONTEXT_STATE_ALIGNMENT));
    std::memset(state, 0, sizeof(GX2ContextState));
    GX2SetupContextStateEx(state, TRUE);

    vertex_ring = static_cast<float*>(
        GX2::AllocGPU(RING * 16 * sizeof(float), GX2_VERTEX_BUFFER_ALIGNMENT));
    GX2InitSampler(&sampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
    initialized = true;
    LOG_INFO(Frontend, "GX2 output: TV mode {} ({} bytes), GamePad {} bytes, SDL off",
             static_cast<int>(tv_mode), tv_scan_size, drc_scan_size);
    return true;
}

void Shutdown() {
    if (!initialized)
        return;
    // After ProcUI's EXITING the foreground is already gone (OnRelease freed it): the display
    // isn't ours to touch (the console stopped here in p15b)
    if (in_foreground) {
        GX2DrawDone();
        GX2SetTVEnable(FALSE);
        GX2SetDRCEnable(FALSE);
        ReleaseForeground();
    }
    WiiUPerf::SetPhase("gx2out-display-off");
    if (program)
        program.Release();
    WiiUPerf::SetPhase("gx2out-gx2shutdown");
    GX2Shutdown();
    WiiUPerf::SetPhase("gx2out-procuishutdown");
    if (!external_procui)
        ProcUIShutdown();
    initialized = false;
}

void Begin(Target target) {
    current = target == Target::TV ? &tv_buffer : &drc_buffer;
    current_w = target == Target::TV ? TV_WIDTH : DRC_WIDTH;
    current_h = target == Target::TV ? TV_HEIGHT : DRC_HEIGHT;
    if (!in_foreground)
        return;
    if (!program && !program_tried) {
        program_tried = true;
        std::string log;
        program = GX2::CompileProgram(VERTEX_SHADER, PIXEL_SHADER, ATTRIBS, log);
        if (program)
            sampler_location = GX2::SamplerLocation(program.pixel, "source");
        else
            LOG_CRITICAL(Frontend, "GX2 output: present shader failed: {}", log);
    }
    MakeCurrent();
    GX2ClearColor(current, 0.0f, 0.0f, 0.0f, 1.0f);
    MakeCurrent();
    GX2SetColorBuffer(current, GX2_RENDER_TARGET_0);
    GX2SetViewport(0.0f, 0.0f, static_cast<float>(current_w), static_cast<float>(current_h), 0.0f,
                   1.0f);
    GX2SetScissor(0, 0, current_w, current_h);
    GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
    GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                             GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                             GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
    GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
    if (program)
        program.Bind();
}

void Draw(const GX2Texture& texture, int x, int y, int w, int h, const float u[4],
          const float v[4]) {
    if (!in_foreground || !program || !current)
        return;
    const float fw = static_cast<float>(current_w), fh = static_cast<float>(current_h);
    const float x0 = 2.0f * x / fw - 1.0f, x1 = 2.0f * (x + w) / fw - 1.0f;
    const float y0 = 1.0f - 2.0f * y / fh, y1 = 1.0f - 2.0f * (y + h) / fh;
    float* vertices = vertex_ring + ring_pos * 16;
    const float data[16] = {x0, y0, u[0], v[0], x1, y0, u[1], v[1],
                            x1, y1, u[2], v[2], x0, y1, u[3], v[3]};
    std::memcpy(vertices, data, sizeof(data));
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, sizeof(data));

    // The 3DS screens have no alpha (and the shader writes 1): copy the descriptor so the
    // emulated surface's own texture setup is left alone
    GX2Texture& tex = texture_ring[ring_pos];
    tex = texture;
    tex.compMap = (tex.compMap & 0xFFFFFF00u) | GX2_SQ_SEL_1;
    GX2InitTextureRegs(&tex);
    ring_pos = (ring_pos + 1) % RING;

    GX2SetPixelTexture(&tex, sampler_location);
    GX2SetPixelSampler(&sampler, sampler_location);
    GX2SetAttribBuffer(0, sizeof(data), 4 * sizeof(float), vertices);
    GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
}

void End() {
    if (in_foreground && current)
        GX2CopyColorBufferToScanBuffer(current, current == &tv_buffer ? GX2_SCAN_TARGET_TV
                                                                      : GX2_SCAN_TARGET_DRC);
    current = nullptr;
}

void Swap() {
    if (!in_foreground)
        return;
    GX2SwapScanBuffers();
    GX2Flush();
    if (!shown) {
        GX2SetTVEnable(TRUE);
        GX2SetDRCEnable(TRUE);
        shown = true;
    }
    GX2::ContextLost();
}

void CpuTexture::Create(u32 w, u32 h) {
    texture = static_cast<GX2Texture*>(GX2::AllocGPU(sizeof(GX2Texture), 64));
    std::memset(texture, 0, sizeof(GX2Texture));
    GX2Surface& s = texture->surface;
    s.use = GX2_SURFACE_USE_TEXTURE;
    s.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    s.width = w;
    s.height = h;
    s.depth = 1;
    s.mipLevels = 1;
    s.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    s.aa = GX2_AA_MODE1X;
    s.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    texture->viewNumSlices = 1;
    texture->viewNumMips = 1;
    texture->compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);
    GX2CalcSurfaceSizeAndAlignment(&s);
    s.image = GX2::AllocGPU(s.imageSize, s.alignment);
    std::memset(s.image, 0, s.imageSize);
    GX2InitTextureRegs(texture);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, s.image, s.imageSize);
    width = w;
    height = h;
}

void CpuTexture::Upload(const u8* pixels) {
    if (!texture)
        return;
    GX2Surface& s = texture->surface;
    auto* dest = static_cast<u8*>(s.image);
    for (u32 row = 0; row < height; row++)
        std::memcpy(dest + row * s.pitch * 4, pixels + row * width * 4, width * 4);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, s.image, s.imageSize);
}

void CpuTexture::Destroy() {
    if (!texture)
        return;
    GX2DrawDone();
    GX2::FreeGPU(texture->surface.image);
    GX2::FreeGPU(texture);
    *this = {};
}

bool ProcessMessages() {
    if (exiting)
        return false;
    if (external_procui) {
        // The main thread pumps ProcUI; HOME reaches us through home_state
        if (home_state.load() != HomeRequested)
            return true;
        LOG_INFO(Frontend, "Entering background (HOME menu), emulation paused");
        ReleaseForeground(); // GX2DrawDone, then the foreground memory goes back
        home_state = HomeReleased;
        int state;
        while ((state = home_state.load()) == HomeReleased)
            OSSleepTicks(OSMillisecondsToTicks(10));
        if (state == HomeQuitNow) {
            exiting = true;
            LOG_INFO(Frontend, "Quit from the HOME menu");
            // The foreground (and the MEM1 our buffers lived in) belongs to the system now: one
            // more GX2 call from this thread froze the console (p94: a fill right after Close).
            // This thread stops here for good; main() ends the process (QuickExit)
            udplog_raw("[azahar procui] gx2 thread parked", 33);
            for (;;)
                OSSleepTicks(OSSecondsToTicks(1));
        }
        AcquireForeground();
        home_state = HomeNone;
        LOG_INFO(Frontend, "Back in the foreground");
        GX2::ContextLost();
        return true;
    }
    ProcUIStatus status = ProcUIProcessMessages(TRUE);
    if (status == PROCUI_STATUS_EXITING) {
        exiting = true;
        return false;
    }
    if (status != PROCUI_STATUS_RELEASE_FOREGROUND)
        return true;
    // HOME menu: the release callback has freed the foreground memory
    LOG_INFO(Frontend, "Entering background (HOME menu), emulation paused");
    ProcUIDrawDoneRelease();
    for (;;) {
        status = ProcUIProcessMessages(TRUE);
        if (status == PROCUI_STATUS_EXITING) {
            exiting = true;
            LOG_INFO(Frontend, "Quit from the HOME menu");
            return false;
        }
        if (status == PROCUI_STATUS_IN_FOREGROUND)
            break;
        if (status == PROCUI_STATUS_RELEASE_FOREGROUND)
            ProcUIDrawDoneRelease();
        OSSleepTicks(OSMillisecondsToTicks(10));
    }
    LOG_INFO(Frontend, "Back in the foreground");
    GX2::ContextLost();
    return true;
}

void ExitTo(bool relaunch) {
    // The logger is stopped: the watchdog's UDP phases show where an exit stops
    exiting_started = true;
    if (!exiting) {
        if (relaunch)
            SYSRelaunchTitle(0, nullptr);
        else
            SYSLaunchMenu();
        WiiUPerf::SetPhase("exitto-pump");
        for (;;) {
            const ProcUIStatus status = ProcUIProcessMessages(TRUE);
            if (status == PROCUI_STATUS_EXITING)
                break;
            if (status == PROCUI_STATUS_RELEASE_FOREGROUND) {
                ProcUIDrawDoneRelease();
                WiiUPerf::SetPhase("exitto-drawdone");
            } else {
                OSSleepTicks(OSMillisecondsToTicks(5));
            }
        }
        WiiUPerf::SetPhase("exitto-exiting");
        exiting = true;
    }
    Shutdown();
    WiiUPerf::SetPhase("exitto-shutdown-done");
}

} // namespace GX2Output
