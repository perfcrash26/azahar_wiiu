// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <cerrno>
#include <sys/socket.h>

// wut has no interface enumeration
struct ifaddrs {
    struct ifaddrs* ifa_next;
    char* ifa_name;
    unsigned int ifa_flags;
    struct sockaddr* ifa_addr;
    struct sockaddr* ifa_netmask;
    struct sockaddr* ifa_dstaddr;
    void* ifa_data;
};

inline int getifaddrs(struct ifaddrs** ifap) {
    *ifap = nullptr;
    errno = ENOSYS;
    return -1;
}

inline void freeifaddrs(struct ifaddrs*) {}

// glibc spelling
#define ifa_broadaddr ifa_dstaddr
