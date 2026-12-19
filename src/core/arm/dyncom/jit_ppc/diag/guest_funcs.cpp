// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// threadtime: the SVC hook the guest-thread timing installs

#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/diag/hooks.h"

namespace ArmJitPPC {

bool g_thread_time = false;
void (*g_thread_svc_hook)(u32 svc) = nullptr;
void ThreadSvc(u32, u32 svc) {
    if (g_thread_svc_hook)
        g_thread_svc_hook(svc);
}

} // namespace ArmJitPPC
