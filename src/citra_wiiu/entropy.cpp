// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstring>
#include <reent.h>
#include <coreinit/time.h>

// newlib's getentropy/arc4random need this syscall, which wut doesn't provide. Not
// cryptographically strong: mixes the time base through splitmix64.
// wiiu_entropy_fixed (battery runs): a fixed sequence instead, so runs repeat exactly.
bool wiiu_entropy_fixed = false;

extern "C" int _getentropy_r(struct _reent*, void* buffer, size_t length) {
    static unsigned long long state = 0;
    if (!wiiu_entropy_fixed)
        state ^= static_cast<unsigned long long>(OSGetTime()) ^
                 (static_cast<unsigned long long>(OSGetTick()) << 32);
    auto* out = static_cast<unsigned char*>(buffer);
    while (length > 0) {
        unsigned long long z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z ^= z >> 31;
        const size_t n = length < sizeof(z) ? length : sizeof(z);
        std::memcpy(out, &z, n);
        out += n;
        length -= n;
    }
    return 0;
}
