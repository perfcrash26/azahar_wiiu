// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Guest registers and N/Z/C/V cached in host registers r14-r25 within a region

#include "core/arm/dyncom/jit_ppc/fastmem/fastmem.h"
#include "core/arm/dyncom/jit_ppc/translate/compiler.h"

namespace ArmJitPPC {

Compiler::CacheState Compiler::SaveCache() const {
    CacheState c;
    std::copy(std::begin(host), std::end(host), std::begin(c.host));
    std::copy(std::begin(dirty), std::end(dirty), std::begin(c.dirty));
    std::copy(std::begin(owner), std::end(owner), std::begin(c.owner));
    c.victim = victim;
    return c;
}

void Compiler::RestoreCache(const CacheState& c) {
    std::copy(std::begin(c.host), std::end(c.host), std::begin(host));
    std::copy(std::begin(c.dirty), std::end(c.dirty), std::begin(dirty));
    std::copy(std::begin(c.owner), std::end(c.owner), std::begin(owner));
    victim = c.victim;
}

void Compiler::Forget() {
    fm_reg = g_fm_reg == 1 && Fastmem::g_base != 0;
    pool = fm_reg || g_fm_reg == 2 ? PoolMax - 1 : PoolMax;
    victim %= pool;
    std::fill(std::begin(host), std::end(host), -1);
    std::fill(std::begin(dirty), std::end(dirty), false);
    std::fill(std::begin(owner), std::end(owner), -1);
    s8 slot = 0;
    for (u32 g = 0; g < GuestCount; g++) {
        if (!IsFixed(g))
            continue;
        owner[slot] = static_cast<s8>(g);
        host[g] = slot++;
        dirty[g] = true; // a linked region may have changed it: stored on every way out
    }
}

void Compiler::LoadFixed() {
    for (u32 g = 0; g < GuestCount; g++)
        if (IsFixed(g))
            e.LWZ(R14 + host[g], CPU, Off(g));
}

void Compiler::StoreFixed() {
    for (u32 g = 0; g < GuestCount; g++)
        if (IsFixed(g))
            e.STW(R14 + host[g], CPU, Off(g));
}

void Compiler::Preload(const u8* regs, u32 count) {
    const u32 room = pool - kfixed > 3 ? pool - kfixed - 3 : 0;
    u32 done = 0;
    for (u32 i = 0; i < count && done < room; i++) {
        if (IsFixed(regs[i]) || host[regs[i]] >= 0)
            continue;
        HostReg(regs[i], true);
        done++;
    }
}

u32 Compiler::HostReg(u32 g, bool load) {
    if (recording) {
        used |= 1u << g;
        return R14;
    }
    if (host[g] >= 0)
        return R14 + host[g];
    s32 slot = -1;
    for (u32 i = 0; i < pool && slot < 0; i++)
        if (owner[i] < 0)
            slot = static_cast<s32>(i);
    while (slot < 0) {
        if (victim >= kfixed && !(pinned & (1u << owner[victim])))
            slot = static_cast<s32>(victim);
        victim = (victim + 1) % pool;
    }
    if (owner[slot] >= 0) {
        const u32 old = static_cast<u32>(owner[slot]);
        if (dirty[old])
            e.STW(R14 + slot, CPU, Off(old));
        host[old] = -1;
        dirty[old] = false;
    }
    owner[slot] = static_cast<s8>(g);
    host[g] = static_cast<s8>(slot);
    dirty[g] = false;
    if (load)
        e.LWZ(R14 + slot, CPU, Off(g));
    return R14 + slot;
}

void Compiler::Load(u32 g, u32 dst) {
    if (!caching) {
        e.LWZ(dst, CPU, Off(g));
        return;
    }
    const u32 h = HostReg(g, true);
    if (h != dst)
        e.MR(dst, h);
}

void Compiler::Store(u32 src, u32 g) {
    if (!caching) {
        e.STW(src, CPU, Off(g));
        return;
    }
    const u32 h = HostReg(g, false);
    if (recording)
        return;
    if (h != src)
        e.MR(h, src);
    dirty[g] = true;
}

void Compiler::WriteBack(bool all) {
    for (u32 g = 0; g < GuestCount; g++)
        if (host[g] >= 0 && dirty[g] && (all || !IsFixed(g)))
            e.STW(R14 + host[g], CPU, Off(g));
}

void Compiler::Flush() {
    WriteBack(true);
    Forget();
}

void Compiler::LoadReg(u32 dst, u32 r, u32 pc) {
    if (r == 15)
        e.LoadImm(dst, PcRead(pc));
    else
        Load(r, dst);
}

u32 Compiler::Src(u32 r, u32 pc, u32 tmp, bool pin) {
    if (!Fwd() || r == 15) {
        LoadReg(tmp, r, pc);
        return tmp;
    }
    const u32 h = HostReg(r, true);
    if (!recording && pin)
        pinned |= 1u << r;
    return h;
}

u32 Compiler::Dst(u32 g, u32 tmp, bool load, bool pin) {
    if (!Fwd())
        return tmp;
    const u32 h = HostReg(g, load);
    if (!recording) {
        dirty[g] = true;
        if (pin)
            pinned |= 1u << g;
    }
    return h;
}

void Compiler::Done(u32 g, u32 reg) {
    if (!Fwd())
        Store(reg, g);
}

} // namespace ArmJitPPC
