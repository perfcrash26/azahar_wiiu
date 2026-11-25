// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// No dynamic loading on Wii U
#define RTLD_LAZY 1
#define RTLD_NOW 2

inline void* dlopen(const char*, int) {
    return nullptr;
}
inline void* dlsym(void*, const char*) {
    return nullptr;
}
inline int dlclose(void*) {
    return 0;
}
inline char* dlerror() {
    return const_cast<char*>("dynamic libraries are not supported");
}
