// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <SDL.h>
#include <coreinit/cache.h>
#include <gx2/event.h>
#include <gx2/texture.h>
#include <gx2/utils.h>
#include <fmt/format.h>
#include "azahar_wiiu/battery/battery.h"
#include "azahar_wiiu/output/emu_window_wiiu.h"
#include "azahar_wiiu/battery/input_script.h"
#include "azahar_wiiu/input/input_wiiu.h"
#include "azahar_wiiu/output/sdl_wiiu_internal.h"
#include "azahar_wiiu/ui/ui.h"
#include "video_core/renderer_gx2/core/util.h"
#include "video_core/renderer_gx2/core/renderer_gx2.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/wiiu/perf.h"
#include "core/arm/arm_interface.h"
#include "core/core.h"
#include "audio_core/hle/hle.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/thread.h"
#include "video_core/gpu.h"
#include "video_core/wiiu/gpu_thread/gpu_thread.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_software/renderer_software.h"

// The TV window; the layout (and touch coordinates) use its size
constexpr int WINDOW_WIDTH = 1280;
constexpr int WINDOW_HEIGHT = 720;
// The GamePad window shows the bottom screen at 2x, centred
constexpr int GAMEPAD_WIDTH = 854;
constexpr int GAMEPAD_HEIGHT = 480;
constexpr SDL_Rect GAMEPAD_BOTTOM{(GAMEPAD_WIDTH - 640) / 2, 0, 640, 480};


bool EmuWindow_WiiU::Output::Create(const char* title, int w, int h, u32 flags) {
    window = SDL_CreateWindow(title, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, w, h, flags);
    if (!window) {
        LOG_ERROR(Frontend, "SDL_CreateWindow({}) failed: {}", title, SDL_GetError());
        return false;
    }
    renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) {
        LOG_ERROR(Frontend, "SDL_CreateRenderer({}) failed: {}", title, SDL_GetError());
        return false;
    }
    top = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, 400,
                            240);
    bottom = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, 320,
                               240);
    return top && bottom;
}

void EmuWindow_WiiU::Output::Destroy() {
    for (auto& a : alias) {
        if (!a.texture)
            continue;
        if (auto* d = SdlWiiU::Data(a.texture, a.w, a.h); d && a.saved)
            std::memcpy(&d->texture, a.saved, sizeof(GX2Texture));
        std::free(a.saved);
        SDL_DestroyTexture(a.texture);
        a = {};
    }
    if (top)
        SDL_DestroyTexture(top);
    if (bottom)
        SDL_DestroyTexture(bottom);
    if (renderer)
        SDL_DestroyRenderer(renderer);
    if (window)
        SDL_DestroyWindow(window);
    *this = {};
}

EmuWindow_WiiU::EmuWindow_WiiU(Core::System& system_, bool tv_both_screens_)
    : system(system_), tv_both_screens(tv_both_screens_) {
    // Scripted input and audio snapshots follow emulated vblanks (both frontends: the GX2 one
    // returns early below)
    VideoCore::SetVBlankHook([this] { OnVBlank(); });
    native = GX2Output::Active();
    if (native) {
        native_top.Create(400, 240);
        native_bottom.Create(320, 240);
        LOG_INFO(Frontend, "Screens: TV {}, GamePad bottom (GX2 output, no SDL)",
                 tv_both_screens ? "top+bottom" : "top");
        UpdateCurrentFramebufferLayout(WINDOW_WIDTH, WINDOW_HEIGHT);
        return;
    }
    // TV: top screen (or both); GamePad: bottom screen. Without a GamePad window, one window
    // on both outputs shows both screens.
    const bool split = tv.Create("Azahar", WINDOW_WIDTH, WINDOW_HEIGHT, SDL_WINDOW_WIIU_TV_ONLY) &&
                       gamepad.Create("Azahar GamePad", GAMEPAD_WIDTH, GAMEPAD_HEIGHT,
                                      SDL_WINDOW_WIIU_GAMEPAD_ONLY);
    if (!split) {
        tv.Destroy();
        gamepad.Destroy();
        tv_both_screens = true;
        if (!tv.Create("Azahar", WINDOW_WIDTH, WINDOW_HEIGHT, 0)) {
            LOG_CRITICAL(Frontend, "No window");
            is_open = false;
            return;
        }
    }
    LOG_INFO(Frontend, "Screens: TV {}, GamePad {}", tv_both_screens ? "top+bottom" : "top",
             gamepad.window ? "bottom" : "none");
    UpdateCurrentFramebufferLayout(WINDOW_WIDTH, WINDOW_HEIGHT);
}

EmuWindow_WiiU::~EmuWindow_WiiU() {
    VideoCore::SetVBlankHook(nullptr);
    native_top.Destroy();
    native_bottom.Destroy();
    gamepad.Destroy();
    tv.Destroy();
}

// ScreenInfo pixels are already rotated to landscape, RGBA byte order
void EmuWindow_WiiU::BlitScreen(int id, SDL_Texture* texture) {
    u32 height = 0;
    if (const auto* pixels = Battery::ScreenPixels(system, id, &height))
        SDL_UpdateTexture(texture, nullptr, pixels->data(), height * 4);
}

// GPU present orientation (frontend setting; "gx2present" content file: "<angle> <flip>")
int gpu_present_angle = -90;
int gpu_present_flip = 0; // SDL_RendererFlip
static double GpuPresentAngle() {
    return gpu_present_angle;
}
static SDL_RendererFlip GpuPresentFlip() {
    return static_cast<SDL_RendererFlip>(gpu_present_flip);
}

bool EmuWindow_WiiU::DrawGpuScreen(Output& out, int id, const SDL_Rect& dst) {
    if (!GX2::RendererGX2::GpuPresent() ||
        Settings::values.graphics_api.GetValue() != Settings::GraphicsAPI::GX2)
        return false;
    auto& renderer = static_cast<GX2::RendererGX2&>(system.GPU().Renderer());
    const auto& gpu = renderer.GpuScreenInfo(static_cast<VideoCore::ScreenId>(id));
    if (!gpu.texture)
        return false;
    const int sw = static_cast<int>(gpu.texture->surface.width);
    const int sh = static_cast<int>(gpu.texture->surface.height);
    if (sw <= 0 || sh <= 0 || sw > 1024 || sh > 1024) {
        static u32 bad = 0;
        if (bad++ < 4)
            LOG_WARNING(Frontend, "GPU present: screen {} texture {}x{} is not valid, CPU path", id, sw, sh);
        return false;
    }
    auto& a = out.alias[id];
    if (!a.texture || a.w != sw || a.h != sh) {
        if (a.texture) {
            if (auto* d = SdlWiiU::Data(a.texture, a.w, a.h); d && a.saved)
                std::memcpy(&d->texture, a.saved, sizeof(GX2Texture));
            std::free(a.saved);
            SDL_DestroyTexture(a.texture);
            a = {};
        }
        a.texture = SDL_CreateTexture(out.renderer, SDL_PIXELFORMAT_RGBA32,
                                      SDL_TEXTUREACCESS_STATIC, sw, sh);
        // The 3DS screens ignore alpha, but the GPU surface keeps what the shaders wrote, and
        // SDL blends RGBA textures by default: low alpha came out black on the console
        if (a.texture && !(GX2::DebugMask() & 0x4000000))
            SDL_SetTextureBlendMode(a.texture, SDL_BLENDMODE_NONE);
        a.w = sw;
        a.h = sh;
        auto* d = SdlWiiU::Data(a.texture, sw, sh);
        if (!d) {
            static bool warned = false;
            if (!warned) {
                warned = true;
                const auto* t = reinterpret_cast<const SdlWiiU::Texture*>(a.texture);
                const auto* td = t ? static_cast<const SdlWiiU::TextureData*>(t->driverdata) : nullptr;
                LOG_WARNING(Frontend,
                            "GPU present: SDL texture layout not as expected, CPU path (screen {} "
                            "want {}x{}, sdl {} {}x{} driverdata {} surface {}x{}: {})",
                            id, sw, sh, static_cast<const void*>(t), t ? t->w : -1, t ? t->h : -1,
                            static_cast<const void*>(td), td ? int(td->texture.surface.width) : -1,
                            td ? int(td->texture.surface.height) : -1, SDL_GetError());
            }
            GX2::RendererGX2::SetGpuPresent(false);
            return false;
        }
        a.saved = std::malloc(sizeof(GX2Texture));
        std::memcpy(a.saved, &d->texture, sizeof(GX2Texture));
    }
    auto* d = SdlWiiU::Data(a.texture, sw, sh);
    if (!d)
        return false;
    // Same dimensions; SDL samples whatever image/format the GX2Texture describes
    std::memcpy(&d->texture, gpu.texture, sizeof(GX2Texture));
    // The 3DS screens have no alpha, but the GX2 surface keeps what the shaders wrote (MK7's
    // characters: 0) and SDL's output still came out black there even with blending off
    // ("black models"): sample alpha as 1. gx2dbg 0x8000000 keeps the surface's alpha (A/B).
    if (!(GX2::DebugMask() & 0x8000000)) {
        d->texture.compMap = (d->texture.compMap & 0xFFFFFF00u) | GX2_SQ_SEL_1;
        GX2InitTextureRegs(&d->texture);
    }

    // Black-models check: how much of the shown surface has alpha below 255 (a few samples a run)
    static u32 alpha_frames = 0;
    if (id == 0 && (alpha_frames++ % 300) == 150 && alpha_frames < 3000) {
        GX2DrawDone();
        const auto& s = gpu.texture->surface;
        DCInvalidateRange(s.image, s.imageSize);
        const auto* px = static_cast<const u8*>(s.image);
        u32 low = 0, zero = 0, total = 0;
        for (u32 y = 0; y < s.height; y++) {
            for (u32 x = 0; x < s.width; x++) {
                const u8 alpha = px[(y * s.pitch + x) * 4 + 3];
                low += alpha < 255;
                zero += alpha == 0;
                total++;
            }
        }
        LOG_INFO(Frontend, "GPU present alpha: {:.1f}% below 255, {:.1f}% zero ({}x{}, blend {})",
                 100.0 * low / total, 100.0 * zero / total, s.width, s.height,
                 (GX2::DebugMask() & 0x4000000) ? "on" : "off");
    }

    // The 3DS framebuffer is portrait (240 wide): draw it rotated into the landscape rectangle
    const auto& r = gpu.rect;
    const SDL_Rect src{static_cast<int>(r.left), static_cast<int>(std::min(r.top, r.bottom)),
                       static_cast<int>(r.right - r.left),
                       static_cast<int>(r.top > r.bottom ? r.top - r.bottom : r.bottom - r.top)};
    const SDL_Rect rot{dst.x + (dst.w - dst.h) / 2, dst.y + (dst.h - dst.w) / 2, dst.h, dst.w};
    SDL_RenderCopyEx(out.renderer, a.texture, &src, &rot, GpuPresentAngle(), nullptr,
                     GpuPresentFlip());
    return true;
}

// The 3DS framebuffer is portrait (240 wide): it goes into the landscape rectangle turned the
// way SDL_RenderCopyEx turns it (angle -90, then the flip), from the texel rectangle the cache
// gave (rows counted from rect.bottom as in memory)
bool EmuWindow_WiiU::DrawGpuScreenNative(int id, int x, int y, int w, int h) {
    if (!GX2::RendererGX2::GpuPresent() ||
        Settings::values.graphics_api.GetValue() != Settings::GraphicsAPI::GX2)
        return false;
    auto& renderer = static_cast<GX2::RendererGX2&>(system.GPU().Renderer());
    const auto& gpu = renderer.GpuScreenInfo(static_cast<VideoCore::ScreenId>(id));
    if (!gpu.texture)
        return false;
    const float tw = static_cast<float>(gpu.texture->surface.width);
    const float th = static_cast<float>(gpu.texture->surface.height);
    if (tw <= 0 || th <= 0 || tw > 1024 || th > 1024) {
        static u32 bad = 0;
        if (bad++ < 4)
            LOG_WARNING(Frontend, "GPU present: screen {} texture {}x{} is not valid, CPU path", id,
                        tw, th);
        return false;
    }
    if (gpu_present_angle != -90) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOG_WARNING(Frontend, "GPU present: the GX2 output only turns by -90 (asked {})",
                        gpu_present_angle);
        }
    }
    const auto& r = gpu.rect;
    const float xmin = static_cast<float>(r.left), xmax = static_cast<float>(r.right);
    const float ymin = static_cast<float>(std::min(r.top, r.bottom));
    const float ymax = static_cast<float>(std::max(r.top, r.bottom));
    // Landscape corners TL, TR, BR, BL as (s, t) in 0-1
    static constexpr float S[4] = {0, 1, 1, 0}, T[4] = {0, 0, 1, 1};
    float u[4], v[4];
    for (int i = 0; i < 4; i++) {
        float sx = xmax - T[i] * (xmax - xmin);
        float sy = ymin + S[i] * (ymax - ymin);
        if (gpu_present_flip & 1) // SDL_FLIP_HORIZONTAL
            sx = xmin + xmax - sx;
        if (gpu_present_flip & 2) // SDL_FLIP_VERTICAL
            sy = ymin + ymax - sy;
        u[i] = sx / tw;
        v[i] = sy / th;
    }
    GX2Output::Draw(*gpu.texture, x, y, w, h, u, v);
    return true;
}

// The loading screen's signal: the game has drawn (the GX2 rasterizer's draw count is past 0; boot
// frames are CPU-written or filled framebuffers, usually black) and, with the GPU present path, a
// screen it rendered is up (a GPU surface behind the display framebuffer, no LCD colour fill, at the
// renderer's last swap). Other renderers give no signal: true, the first present ends it as before.
bool EmuWindow_WiiU::GameDrawn() {
    if (Settings::values.graphics_api.GetValue() != Settings::GraphicsAPI::GX2)
        return true;
    const auto& renderer = static_cast<GX2::RendererGX2&>(system.GPU().Renderer());
    if (renderer.DrawCount() == 0)
        return false;
    return !GX2::RendererGX2::GpuPresent() ||
           renderer.GpuScreenInfo(VideoCore::ScreenId::TopLeft).texture ||
           renderer.GpuScreenInfo(VideoCore::ScreenId::Bottom).texture;
}

void EmuWindow_WiiU::DrawCpuScreenNative(int id, GX2Output::CpuTexture& texture, int x, int y,
                                         int w, int h) {
    u32 height = 0;
    const auto* pixels = Battery::ScreenPixels(system, id, &height);
    // ScreenInfo rows are landscape already: `height` pixels each
    if (!pixels || height != texture.width || pixels->size() < texture.width * texture.height * 4)
        return;
    texture.Upload(pixels->data());
    static constexpr float U[4] = {0, 1, 1, 0}, V[4] = {0, 0, 1, 1};
    GX2Output::Draw(*texture.texture, x, y, w, h, U, V);
}

void EmuWindow_WiiU::PresentNative() {
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Present);
    WiiUPerf::Spin(WiiUPerf::g_spin_c2_us); // pa16 sensitivity test
    const auto& layout = GetFramebufferLayout();
    const int top_id = static_cast<int>(VideoCore::ScreenId::TopLeft);
    const int bottom_id = static_cast<int>(VideoCore::ScreenId::Bottom);
    auto draw = [&](int id, GX2Output::CpuTexture& texture, int x, int y, int w, int h) {
        if (!DrawGpuScreenNative(id, x, y, w, h))
            DrawCpuScreenNative(id, texture, x, y, w, h);
    };
    auto draw_rect = [&](int id, GX2Output::CpuTexture& texture,
                         const Common::Rectangle<u32>& r) {
        draw(id, texture, static_cast<int>(r.left), static_cast<int>(r.top),
             static_cast<int>(r.GetWidth()), static_cast<int>(r.GetHeight()));
    };
    GX2Output::Begin(GX2Output::Target::TV);
    if (tv_both_screens) {
        draw_rect(top_id, native_top, layout.top_screen);
        draw_rect(bottom_id, native_bottom, layout.bottom_screen);
    } else {
        // 400x240 scaled to the full TV height
        draw(top_id, native_top, (WINDOW_WIDTH - 1200) / 2, 0, 1200, 720);
    }
    GX2Output::End();
    GX2Output::Begin(GX2Output::Target::GamePad);
    draw(bottom_id, native_bottom, GAMEPAD_BOTTOM.x, GAMEPAD_BOTTOM.y, GAMEPAD_BOTTOM.w,
         GAMEPAD_BOTTOM.h);
    GX2Output::End();
    WiiUPerf::Scope wait_scope(WiiUPerf::Sub::PresentWait);
    GX2Output::Swap();
}

void EmuWindow_WiiU::Present() {
    // loadscreen: held up (this present skipped) until the game shows a rendered screen
    if (native && AzaharUi::LoadScreen::Holding() && AzaharUi::LoadScreen::Hold(GameDrawn()))
        return;
    if (native) {
        PresentNative();
        return;
    }
    if (!tv.renderer)
        return;
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Present);
    // SDL draws with its own GX2 context: the backend sets its own again on its next draw
    GX2::ContextLost();
    const auto& layout = GetFramebufferLayout();
    auto to_rect = [](const Common::Rectangle<u32>& r) {
        return SDL_Rect{static_cast<int>(r.left), static_cast<int>(r.top),
                        static_cast<int>(r.GetWidth()), static_cast<int>(r.GetHeight())};
    };
    const int top_id = static_cast<int>(VideoCore::ScreenId::TopLeft);
    const int bottom_id = static_cast<int>(VideoCore::ScreenId::Bottom);

    SDL_SetRenderDrawColor(tv.renderer, 0, 0, 0, 255);
    SDL_RenderClear(tv.renderer);
    // GPU present draws the emulated surface directly; else upload the CPU screen and draw it
    auto draw = [&](Output& out, int id, SDL_Texture* texture, const SDL_Rect& rect) {
        if (DrawGpuScreen(out, id, rect))
            return;
        BlitScreen(id, texture);
        SDL_RenderCopy(out.renderer, texture, nullptr, &rect);
    };
    if (tv_both_screens) {
        draw(tv, top_id, tv.top, to_rect(layout.top_screen));
        draw(tv, bottom_id, tv.bottom, to_rect(layout.bottom_screen));
    } else {
        // 400x240 scaled to the full TV height
        draw(tv, top_id, tv.top, SDL_Rect{(WINDOW_WIDTH - 1200) / 2, 0, 1200, 720});
    }
    {
        WiiUPerf::Scope wait_scope(WiiUPerf::Sub::PresentWait);
        SDL_RenderPresent(tv.renderer);
    }

    if (gamepad.renderer) {
        SDL_SetRenderDrawColor(gamepad.renderer, 0, 0, 0, 255);
        SDL_RenderClear(gamepad.renderer);
        draw(gamepad, bottom_id, gamepad.bottom, GAMEPAD_BOTTOM);
        WiiUPerf::Scope wait_scope(WiiUPerf::Sub::PresentWait);
        SDL_RenderPresent(gamepad.renderer);
    }
}

// Battery ffwd=N: nothing is drawn before frame N except the 8 frames before a checkpoint (the
// emulation is unchanged, so the hashes are too). fps_play counts frames from N (or play_from)
void EmuWindow_WiiU::UpdatePlayWindow() {
    if (play_from && emulated_frames == play_from) {
        play_ticks = GX2Output::Ticks();
        play_start_frame = emulated_frames;
    }
    // fps_steady: the play window after its first steady= seconds (default 10: JIT and shader
    // compiles are mostly done by then)
    if (play_ticks && !steady_ticks) {
        static const u32 steady_ms = [] {
            const std::string v = Battery::Active() ? Battery::Get("steady") : std::string();
            return v.empty() ? 10000u : static_cast<u32>(std::atoi(v.c_str())) * 1000u;
        }();
        if (GX2Output::Ticks() - play_ticks >= steady_ms) {
            steady_ticks = GX2Output::Ticks();
            steady_start_frame = emulated_frames;
        }
    }
    if (!ffwd_until)
        return;
    bool draw = emulated_frames + 1 >= ffwd_until;
    for (const u32 h : hash_frames)
        draw = draw || (h > emulated_frames && h - emulated_frames <= 8);
    if (draw == !ffwd_on)
        return;
    ffwd_on = !draw;
    auto& pica = system.GPU().PicaCore();
    const bool on = ffwd_on;
    if (VideoCore::GpuThread::Enabled())
        VideoCore::GpuThread::Push([&pica, on] { pica.ffwd = on; });
    else
        pica.ffwd = on;
}

std::string EmuWindow_WiiU::PlayFps() const {
    if (!play_ticks)
        return "fps_play=-";
    const double s = (GX2Output::Ticks() - play_ticks) / 1000.0;
    std::string out = fmt::format("fps_play={:.2f} play_frames={}",
                                  s > 0 ? (emulated_frames - play_start_frame) / s : 0.0,
                                  emulated_frames - play_start_frame);
    if (steady_ticks) {
        const double ss = (GX2Output::Ticks() - steady_ticks) / 1000.0;
        out += fmt::format(" fps_steady={:.2f} steady_frames={}",
                           ss > 0 ? (emulated_frames - steady_start_frame) / ss : 0.0,
                           emulated_frames - steady_start_frame);
    } else {
        out += " fps_steady=-";
    }
    return out;
}

void EmuWindow_WiiU::Checkpoint() {
    const std::string h = Battery::Checkpoint(system, emulated_frames);
    hashes += (hashes.empty() ? "" : " ") + h;
}

// Bottom-screen pixel (0-319, 0-239) -> framebuffer-layout coordinates for TouchPressed
std::pair<unsigned, unsigned> EmuWindow_WiiU::BottomToLayout(int x, int y) const {
    const auto& r = GetFramebufferLayout().bottom_screen;
    return {r.left + static_cast<unsigned>(x) * r.GetWidth() / 320,
            r.top + static_cast<unsigned>(y) * r.GetHeight() / 240};
}

void EmuWindow_WiiU::SetTouch(bool down, int x, int y) {
    if (down) {
        const auto [fx, fy] = BottomToLayout(x, y);
        if (touching)
            TouchMoved(fx, fy);
        else
            touching = TouchPressed(fx, fy);
    } else if (touching) {
        TouchReleased();
        touching = false;
    }
}

void EmuWindow_WiiU::PollEvents() {
    polled_at = input_frames.load();
    // The software renderer fills its screen buffers right before EndFrame polls us
    Present();

    frame_count++;
    emulated_frames++;
    if (std::find(hash_frames.begin(), hash_frames.end(), emulated_frames) != hash_frames.end())
        Checkpoint();
    if (save_at && emulated_frames == save_at)
        save_requested = true;
    if (InputWiiU::SaveHotkeyHeld()) {
        if (++hotkey_frames == 60 && !save_requested) { // held ~1 s: once per press
            save_requested = true;
            hotkey_save = true;
        }
    } else {
        hotkey_frames = 0;
    }
    if (InputWiiU::SaveHotkeyPressed() && !save_requested) { // GamePad TV: one save per press
        save_requested = true;
        hotkey_save = true;
    }
    // GPU present skips the CPU screens; the frame before a checkpoint asks for them
    if (GX2::RendererGX2::GpuPresent() &&
        Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::GX2 &&
        std::find(hash_frames.begin(), hash_frames.end(), emulated_frames + 1) != hash_frames.end())
        static_cast<GX2::RendererGX2&>(system.GPU().Renderer()).RequestCpuScreens();
    UpdatePlayWindow();
    if (ReachedStopFrame())
        is_open = false;
    WiiUPerf::FrameEnd();
    const u32 now = GX2Output::Ticks();
    if (now - perf_ticks >= 10000) {
        WiiUPerf::Report(emulated_frames, false);
        perf_ticks = now;
    }
    if (!WiiUPerf::kRelease && now - fps_ticks >= 5000) { // release builds: no fps/thread lines
        const auto& core = system.GetCore(0);
        LOG_INFO(Frontend, "frame {}: {} frames in {} ms ({:.2f} fps), core0 pc={:08X} lr={:08X}",
                 emulated_frames, frame_count, now - fps_ticks,
                 frame_count * 1000.0 / (now - fps_ticks),
                 core.GetPC(), core.GetReg(14));
        for (const auto& thread : system.Kernel().GetThreadManager(0).GetThreadList()) {
            LOG_DEBUG(Frontend, "  thread {} prio {} status {} pc={:08X} lr={:08X}",
                     thread->GetThreadId(), thread->current_priority,
                     static_cast<int>(thread->status), thread->context.GetProgramCounter(),
                     thread->context.GetLinkRegister());
        }
        frame_count = 0;
        fps_ticks = now;
    }

    PollInput();
}

void EmuWindow_WiiU::PollInput() {
    if (native) {
        // ProcUI (HOME menu pauses inside, as the SDL path's background wait does)
        const u32 before = GX2Output::Ticks();
        if (!GX2Output::ProcessMessages())
            is_open = false;
        if (GX2Output::Ticks() - before > 1000) {
            fps_ticks = perf_ticks = GX2Output::Ticks();
            frame_count = 0;
        }
        // GamePad touch (read by the last Poll), through the GamePad's bottom-screen rectangle
        int tx = 0, ty = 0;
        finger_down = false;
        if (InputWiiU::Touch(&tx, &ty)) {
            const int x = (tx - GAMEPAD_BOTTOM.x) * 320 / GAMEPAD_BOTTOM.w;
            const int y = (ty - GAMEPAD_BOTTOM.y) * 240 / GAMEPAD_BOTTOM.h;
            finger_down = x >= 0 && x < 320 && y >= 0 && y < 240;
            finger_x = x;
            finger_y = y;
        }
    }
    SDL_Event event;
    while (!native && SDL_PollEvent(&event)) {
        switch (event.type) {
        case SDL_QUIT:
            is_open = false;
            break;
        case SDL_FINGERDOWN:
        case SDL_FINGERMOTION: {
            // Touch is GamePad-only: map it through the GamePad's bottom-screen rectangle
            const int px = static_cast<int>(event.tfinger.x * GAMEPAD_WIDTH);
            const int py = static_cast<int>(event.tfinger.y * GAMEPAD_HEIGHT);
            const int x = (px - GAMEPAD_BOTTOM.x) * 320 / GAMEPAD_BOTTOM.w;
            const int y = (py - GAMEPAD_BOTTOM.y) * 240 / GAMEPAD_BOTTOM.h;
            finger_down = x >= 0 && x < 320 && y >= 0 && y < 240;
            finger_x = x;
            finger_y = y;
            break;
        }
        case SDL_FINGERUP:
            finger_down = false;
            break;
        case SDL_APP_WILLENTERBACKGROUND: {
            // HOME menu: stop emulating and drawing until we're back (or told to quit)
            LOG_INFO(Frontend, "Entering background (HOME menu), emulation paused");
            SDL_Event wait;
            bool back = false;
            while (!back && is_open && SDL_WaitEvent(&wait)) {
                if (wait.type == SDL_QUIT)
                    is_open = false;
                else if (wait.type == SDL_APP_DIDENTERFOREGROUND)
                    back = true;
            }
            LOG_INFO(Frontend, "{}", is_open ? "Back in the foreground" : "Quit from the HOME menu");
            fps_ticks = perf_ticks = GX2Output::Ticks();
            frame_count = 0;
            break;
        }
        default:
            break;
        }
    }

    // Script-only (deterministic battery) input follows emulated time: OnVBlank
    if (!InputWiiU::ScriptOnly())
        StepInput(emulated_frames, finger_down);
}

void EmuWindow_WiiU::StepInput(u32 frame, bool finger) {
    u32 script_buttons = 0;
    bool touch = finger && !InputWiiU::ScriptOnly();
    int touch_x = finger_x, touch_y = finger_y;
    if (InputScript::Active()) {
        const InputScript::State state = InputScript::Step(frame);
        script_buttons = state.buttons;
        if (state.touch) {
            touch = true;
            touch_x = state.x;
            touch_y = state.y;
        }
        if (state.exit)
            is_open = false;
    }
    SetTouch(touch, touch_x, touch_y);
    InputWiiU::Poll(script_buttons);
}

// Emulation thread, at each vblank (VideoCore::SetVBlankHook), where PollEvents runs without the
// GPU thread. With it PollEvents runs 0-2 frames late on the GPU thread, so a scripted press
// reached the game at an emulated time that depended on the GPU thread's progress, and the audio
// hash was read while the DSP ran on.
void EmuWindow_WiiU::OnVBlank() {
    input_frames++;
    AudioCore::DspSync(); // dspasync: the frame in flight belongs to this vblank's hash
    Battery::SnapAudio(input_frames);
    if (audio_from && input_frames == audio_from)
        ResetAudioHash();
    if (InputWiiU::ScriptOnly())
        StepInput(input_frames, false);
    // Plain app: no frame for 6 vblanks (~0.1 s): read the controllers and answer HOME anyway, on
    // the thread that normally polls (the GPU thread's queue, or here without it)
    else if (input_frames - polled_at >= 6 && !idle_poll_queued.exchange(true)) {
        auto poll = [this] {
            polled_at = input_frames.load();
            PollInput();
            idle_poll_queued = false;
        };
        if (VideoCore::GpuThread::Enabled())
            VideoCore::GpuThread::Push(poll);
        else
            poll();
    }
}

namespace AudioCore {
extern u32 wiiu_audio_hash;
extern u64 wiiu_audio_frames;
extern u64 wiiu_audio_nonzero;
} // namespace AudioCore

void EmuWindow_WiiU::ResetAudioHash() {
    AudioCore::wiiu_audio_hash = 0x811C9DC5u;
    AudioCore::wiiu_audio_frames = 0;
    AudioCore::wiiu_audio_nonzero = 0;
}
