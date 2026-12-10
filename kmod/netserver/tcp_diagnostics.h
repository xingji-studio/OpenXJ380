// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

// Diagnostic metadata only: never retain addresses, TCP options or payloads.
namespace netserver_diag
{
struct Sample
{
    uint32_t seq, ack;
    uint16_t window, bytes;
    uint8_t flags;
};

struct Frame
{
    Sample tcp;
    uint16_t local, remote;
    uint8_t family;
};

inline uint16_t be16(const uint8_t *p) { return uint16_t(p[0]) << 8 | p[1]; }
inline uint32_t be32(const uint8_t *p) { return uint32_t(be16(p)) << 16 | be16(p + 2); }

inline bool tcp_frame(const uint8_t *p, unsigned bytes, bool transmit, Frame &out)
{
    if (bytes < 14) return false;
    const auto type = be16(p + 12);
    p += 14;
    bytes -= 14;
    unsigned ip_header = 0, ip_length = 0;
    uint8_t family = 0;
    if (type == 0x0800)
    {
        if (bytes < 20 || p[0] >> 4 != 4 || p[9] != 6 || (be16(p + 6) & 0x3fff)) return false;
        ip_header = (p[0] & 15U) * 4U;
        if (ip_header < 20) return false;
        ip_length = be16(p + 2);
        family = 4;
    }
    else if (type == 0x86dd)
    {
        // Native HTTP sockets use direct TCP, with no IPv6 extension headers.
        if (bytes < 40 || p[0] >> 4 != 6 || p[6] != 6) return false;
        ip_header = 40;
        ip_length = ip_header + be16(p + 4);
        family = 6;
    }
    else return false;
    if (ip_length > bytes || ip_length < ip_header + 20) return false;
    p += ip_header;
    const unsigned tcp_header = (p[12] >> 4) * 4U;
    if (tcp_header < 20 || ip_length < ip_header + tcp_header) return false;
    out = {{be32(p + 4), be32(p + 8), be16(p + 14), uint16_t(ip_length - ip_header - tcp_header), p[13]},
           be16(p + (transmit ? 0 : 2)), be16(p + (transmit ? 2 : 0)), family};
    return true;
}
} // namespace netserver_diag
