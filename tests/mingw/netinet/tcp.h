#pragma once

struct tcphdr {
    unsigned char syn, ack, fin, rst, psh, urg;
};
