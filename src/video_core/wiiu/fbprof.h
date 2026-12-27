// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// fbprof (Exp7 diag key, off by default; compiled out of release builds and off Wii U): the GPU thread's rasterizer
// cache and texture-runtime work by operation, inside the context that asked for it (the gx2_fb framebuffer lookup,
// the gx2_tex texture lookup, display transfers, flushes ...), and the gx2_wait waits by site. Counters and two time
// base reads per scope; logged once per PERF window as FBPROF lines (common/wiiu/op_prof.h has the format). Key off:
// one load of the key per scope, nothing else.

#include <cstdint>

namespace FbProf {

enum class Op : unsigned {
    // contexts (rows): the outermost scope decides where the time is counted
    Fb,       // RasterizerGX2::BeginDraw framebuffer lookup (the gx2_fb bucket: GetFramebufferSurfaces)
    Tex,      // BeginDraw texture lookups (the gx2_tex bucket: SyncTextureUnits)
    DispXfer, // AccelerateDisplayTransfer (PICA display transfer)
    TexCopy,  // AccelerateTextureCopy (PICA texture copy)
    MemFill,  // AccelerateFill (PICA memory fill)
    Flush,    // FlushRegion: GPU surfaces written back to guest memory (also nested, e.g. in a validation)
    Inval,    // InvalidateRegion: guest memory changed, surfaces marked invalid / dropped (also nested)
    Present,  // RendererGX2::SwapBuffers screens (AccelerateDisplay, CPU screen copy-out)
    Tick,     // RasterizerCache::TickFrame (garbage collection: freed surfaces wait for the GPU)
    // operations
    MemoHit,  // note: fbmemo hit (the lookup was skipped)
    Find,     // FindMatch (bytes = surfaces visited)
    Create,   // CreateSurface (bytes = guest size); a new GX2 surface allocates + clears (Memset, CpuFlush)
    Recycle,  // note: CreateSurface reused a sentenced surface
    Register, // RegisterSurface / UnregisterSurface (page table)
    Copy,     // CopySurface same scale: DrawQuad (GX2DrawEx, copy shader) (bytes = guest interval)
    Clear,    // CopySurface from a fill surface: DrawQuad fill shader / ClearDepth quad (bytes = guest interval)
    Blit,     // CopySurface scaled, BlitTextures (display transfer): DrawQuad (bytes = guest interval)
    Reinterp, // ValidateByReinterpretation (bytes = guest interval)
    CtxSwitch,// Context::MakeCurrent before a quad (GX2SetContextState)
    Download, // Surface::Download: GX2Invalidate(COLOR_BUFFER) + wait (WaitDownload) + DCInvalidate + row memcpy
    Encode,   // EncodeTexture: the CPU conversion of a download into the guest format / tiling (bytes = guest)
    FillDl,   // DownloadFillSurface: a fill surface written to guest memory by the CPU (bytes)
    Upload,   // UploadSurface: guest bytes into a surface (bytes = guest)
    Decode,   // DecodeTexture: CPU decode / untile into the staging buffer (bytes = guest)
    GpuDecode,// DecodeOnGpu / DecodeEtcOnGpu: raw bytes to the GPU, decoded by a quad (bytes = guest)
    TexWrite, // Surface::Upload: row memcpy into the GX2 surface + GX2Invalidate(CPU_TEXTURE | COLOR_BUFFER)
    Memset,   // Surface::Allocate: MEMAlloc + memset of a new GX2 surface (bytes)
    CpuFlush, // GX2Invalidate with CPU modes over a whole surface (Allocate, TexWrite) (bytes)
    Release,  // Surface::Release (MEMFree; its GPU wait is WaitRelease)
    // gx2_wait sites (bytes = draws and quads queued since the previous wait: what the GPU still had to do)
    WaitRing, WaitLutRing, WaitIdle, WaitUpload, WaitLut, WaitRelease, WaitDownload,
    Count
};
constexpr unsigned kOps = static_cast<unsigned>(Op::Count);
constexpr unsigned kContexts = static_cast<unsigned>(Op::Tick) + 1;
static_assert(kOps < 64);

inline constexpr const char* kNames[kOps] = {
    "fb", "tex", "dxfer", "tcopy", "mfill", "flush", "inval", "present", "tick",
    "memohit", "find", "create", "recycle", "register", "copy", "clear", "blit", "reinterp", "ctxswitch",
    "download", "encode", "filldl", "upload", "decode", "gpudecode", "texwrite", "memset", "cpuflush", "release",
    "w_ring", "w_lutring", "w_idle", "w_upload", "w_lut", "w_release", "w_download"};
static_assert(kNames[kOps - 1] != nullptr, "an operation without a name");

/// The wait op of a GX2::Census::WaitAt site (same order)
inline Op WaitOp(unsigned census_site) {
    return static_cast<Op>(static_cast<unsigned>(Op::WaitRing) + (census_site < 7 ? census_site : 2));
}

#if defined(__WIIU__) && !defined(CITRA_WIIU_RELEASE)

extern bool g_on;
/// Scopes count only on this thread (the GPU thread: set by the first FrameTick)
extern const void* g_owner;
bool OnOwner();
void Enter(Op op, std::uint64_t bytes);
void Exit();
void AddBytes(std::uint64_t bytes);
void Note(Op op, std::uint64_t bytes = 0);
/// A GX2 draw or quad queued (for the waits' queue depth)
extern std::uint32_t g_queued;
inline void NoteDraw() {
    g_queued++;
}
/// Once per frame on the GPU thread (RendererGX2::SwapBuffers): takes the thread, logs a window after each PERF report
void FrameTick();

class Scope {
public:
    explicit Scope(Op op, std::uint64_t bytes = 0) : live{g_on && OnOwner()} {
        if (live) [[unlikely]]
            Enter(op, bytes);
    }
    ~Scope() {
        if (live) [[unlikely]]
            Exit();
    }
    void Bytes(std::uint64_t bytes) {
        if (live) [[unlikely]]
            AddBytes(bytes);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    bool live;
};

/// A wait (GX2::Census::WaitScope): the queue depth since the previous wait as its bytes
inline std::uint32_t TakeQueued() {
    const std::uint32_t q = g_queued;
    g_queued = 0;
    return q;
}

#else

inline constexpr bool g_on = false;
inline void Note(Op, std::uint64_t = 0) {}
inline void NoteDraw() {}
inline void FrameTick() {}
inline std::uint32_t TakeQueued() {
    return 0;
}
class Scope {
public:
    explicit Scope(Op, std::uint64_t = 0) {}
    void Bytes(std::uint64_t) {}
};

#endif

} // namespace FbProf
