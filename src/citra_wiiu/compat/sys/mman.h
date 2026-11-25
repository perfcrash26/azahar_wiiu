// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <cerrno>
#include <sys/types.h>

// No memory mapping on Wii U; callers fall back to reading files
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 0x20
#define MAP_FAILED ((void*)-1)

inline void* mmap(void*, size_t, int, int, int, off_t) {
    errno = ENOSYS;
    return MAP_FAILED;
}

inline int munmap(void*, size_t) {
    return 0;
}
