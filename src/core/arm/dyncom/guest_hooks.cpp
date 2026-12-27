// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include "core/arm/dyncom/guest_hooks.h"
#include "core/arm/dyncom/arm_dyncom_trans.h"

namespace AzaharGuestHooks {

Table g_table;
u32 g_slice_instrs = 0;

bool Install(u32 pc, Fn fn, void* user) {
    if ((pc & 3) || !fn)
        return false;
    int i = Find(pc);
    if (i < 0) {
        if (g_table.count >= MaxHooks)
            return false;
        i = static_cast<int>(g_table.count);
        g_table.pc[i] = pc;
        g_table.calls[i] = 0;
        g_table.count++;
    }
    g_table.fn[i] = fn;
    g_table.user[i] = user;
    // a new translation generation: every core drops its blocks and JIT regions at its next DISPATCH
    ResetTranslationBuffer();
    return true;
}

void Clear() {
    if (g_table.count == 0)
        return;
    g_table = Table{};
    ResetTranslationBuffer();
}

} // namespace AzaharGuestHooks
