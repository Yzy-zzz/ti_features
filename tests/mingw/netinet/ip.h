#pragma once

// Field-only fixtures for the standalone MinGW tests. Never overlay wire data.
#include <winsock2.h>
struct iphdr {
    unsigned char ttl, tos;
    unsigned short frag_off;
    unsigned int saddr, daddr;
};
