// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include "common/logging/log.h"
#include "core/arm/dyncom/jit_ppc/emitter/code_memory.h"

#ifdef __WIIU__
#include <coreinit/cache.h>
#include <coreinit/codegen.h>
#include <coreinit/core.h>
#else
#include <cerrno>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace ArmJitPPC::CodeMemory {
namespace {
std::uint8_t* area = nullptr;
std::uint8_t* next = nullptr;
std::uint8_t* end = nullptr;
bool writable = false;
unsigned switches = 0;
unsigned live = 0;

void Init() {
    if (area)
        return;
#ifdef __WIIU__
    void* a = nullptr;
    std::uint32_t s = 0;
    OSGetCodegenVirtAddrRange(&a, &s);
    area = static_cast<std::uint8_t*>(a);
    end = area + s;
    writable = true; // the area starts out writable on hardware
    LOG_INFO(Core_ARM11, "JIT code area {} ({} KB), codegen core {}, set up on core {}", a, s / 1024,
             OSGetCodegenCore(), OSGetCoreId());
#else
    constexpr std::size_t size = 32 * 1024 * 1024;
    // The raw syscall: ENABLE_WIIU builds see azahar_wiiu/compat/sys/mman.h, whose mmap is a stub
    constexpr long prot_rwx = 7, map_private_anonymous = 0x02 | 0x20;
    void* a = reinterpret_cast<void*>(
        syscall(SYS_mmap, nullptr, size, prot_rwx, map_private_anonymous, -1, 0));
    if (a == reinterpret_cast<void*>(-1)) {
        LOG_ERROR(Core_ARM11, "JIT: mmap of {} bytes RWX failed: errno {}", size, errno);
        return;
    }
    area = static_cast<std::uint8_t*>(a);
    end = area + size;
    writable = true;
#endif
    next = area;
}
} // namespace

void* Alloc(std::size_t size, const char* who) {
    Init();
    next = reinterpret_cast<std::uint8_t*>((reinterpret_cast<std::uintptr_t>(next) + 31) & ~31u);
    if (!area || next + size > end) {
        LOG_ERROR(Core_ARM11, "JIT: no code memory for {} ({} bytes)", who, size);
        return nullptr;
    }
    void* p = next;
    next += size;
    live++;
    LOG_INFO(Core_ARM11, "JIT: {} gets {} KB at {}", who, size / 1024, p);
    return p;
}

void Free(void* p) {
    if (!p || !live)
        return;
    if (--live == 0) {
        next = area;
        LOG_INFO(Core_ARM11, "JIT: code memory free again");
    }
}

std::size_t Capacity() {
    Init();
    return area ? static_cast<std::size_t>(end - area) : 0;
}

// writable is kept on every platform, so the PC and Cemu builds catch code run while it is set
void BeginWrite() {
    if (!writable) {
#ifdef __WIIU__
        OSSwitchSecCodeGenMode(CODEGEN_RW_);
        switches++;
#endif
        writable = true;
    }
}

void EndWrite(const void* addr, std::size_t size) {
    const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(addr) & ~31u;
    const std::size_t len = ((reinterpret_cast<std::uintptr_t>(addr) + size + 31) & ~31u) - start;
#ifdef __WIIU__
    if (len)
        DCFlushRange(reinterpret_cast<void*>(start), len);
    if (writable) {
        OSSwitchSecCodeGenMode(CODEGEN_R_X);
        switches++;
        writable = false;
    }
    if (len)
        ICInvalidateRange(reinterpret_cast<void*>(start), len);
#else
    if (len)
        __builtin___clear_cache(reinterpret_cast<char*>(start), reinterpret_cast<char*>(start + len));
    writable = false;
#endif
}

bool Writable() {
    return writable;
}

unsigned Switches() {
    return switches;
}

int ExecCore() {
#ifdef __WIIU__
    return static_cast<int>(OSGetCodegenCore());
#else
    return -1;
#endif
}

} // namespace ArmJitPPC::CodeMemory
