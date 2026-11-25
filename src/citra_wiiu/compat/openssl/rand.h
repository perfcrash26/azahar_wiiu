// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <random>

// The only OpenSSL function the core needs without HTTPS
inline int RAND_bytes(unsigned char* buf, int num) {
    static std::mt19937 engine{std::random_device{}()};
    for (int i = 0; i < num; i++) {
        buf[i] = static_cast<unsigned char>(engine());
    }
    return 1;
}
