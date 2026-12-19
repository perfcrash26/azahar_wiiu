// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The GX2 calls that may not run while a display list is being recorded (GPU syncs, context
// switches, clears, depth conversion, present): linker --wrap wrappers that end the GPU thread's
// open I8 display list first (GX2DL_SyncHook: no-op when none is open or on any other thread), so
// the GPU sees every command in the immediate order.

#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/surface.h>
#include <gx2/swap.h>

extern "C" {
void GX2DL_SyncHook();
void __real_GX2Flush();
BOOL __real_GX2DrawDone();
void __real_GX2ClearColor(GX2ColorBuffer* b, float r, float g, float bl, float a);
void __real_GX2ClearDepthStencilEx(GX2DepthBuffer* d, float depth, uint8_t stencil, GX2ClearFlags f);
void __real_GX2CopyColorBufferToScanBuffer(const GX2ColorBuffer* b, GX2ScanTarget t);
void __real_GX2SetContextState(GX2ContextState* s);
BOOL __real_GX2WaitTimeStamp(OSTime t);
void __real_GX2SwapScanBuffers();
void __real_GX2ConvertDepthBufferToTextureSurface(GX2DepthBuffer* src, GX2Surface* dst, uint32_t mip,
                                                  uint32_t slice);

void __wrap_GX2Flush() {
    GX2DL_SyncHook();
    __real_GX2Flush();
}
BOOL __wrap_GX2DrawDone() {
    GX2DL_SyncHook();
    return __real_GX2DrawDone();
}
void __wrap_GX2ClearColor(GX2ColorBuffer* b, float r, float g, float bl, float a) {
    GX2DL_SyncHook();
    __real_GX2ClearColor(b, r, g, bl, a);
}
void __wrap_GX2ClearDepthStencilEx(GX2DepthBuffer* d, float depth, uint8_t stencil, GX2ClearFlags f) {
    GX2DL_SyncHook();
    __real_GX2ClearDepthStencilEx(d, depth, stencil, f);
}
void __wrap_GX2CopyColorBufferToScanBuffer(const GX2ColorBuffer* b, GX2ScanTarget t) {
    GX2DL_SyncHook();
    __real_GX2CopyColorBufferToScanBuffer(b, t);
}
void __wrap_GX2SetContextState(GX2ContextState* s) {
    GX2DL_SyncHook();
    __real_GX2SetContextState(s);
}
BOOL __wrap_GX2WaitTimeStamp(OSTime t) {
    GX2DL_SyncHook();
    return __real_GX2WaitTimeStamp(t);
}
void __wrap_GX2SwapScanBuffers() {
    GX2DL_SyncHook();
    __real_GX2SwapScanBuffers();
}
void __wrap_GX2ConvertDepthBufferToTextureSurface(GX2DepthBuffer* src, GX2Surface* dst, uint32_t mip,
                                                  uint32_t slice) {
    GX2DL_SyncHook();
    __real_GX2ConvertDepthBufferToTextureSurface(src, dst, mip, slice);
}
}
