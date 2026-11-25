// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include_next <netinet/in.h>

// wut has no IPv6. Declare the types so code compiles; nsysnet rejects AF_INET6 sockets at runtime.
#ifndef AF_INET6
#define AF_INET6 10
#define PF_INET6 AF_INET6
struct in6_addr {
    unsigned char s6_addr[16];
};
struct sockaddr_in6 {
    unsigned char sin6_len;
    unsigned char sin6_family;
    unsigned short sin6_port;
    unsigned int sin6_flowinfo;
    struct in6_addr sin6_addr;
    unsigned int sin6_scope_id;
};
#define INET6_ADDRSTRLEN 46
#define IPPROTO_IPV6 41
#define IPV6_V6ONLY 26
#define IN6_IS_ADDR_LINKLOCAL(a) ((a)->s6_addr[0] == 0xfe && ((a)->s6_addr[1] & 0xc0) == 0x80)
#endif
