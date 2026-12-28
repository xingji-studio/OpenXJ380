// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>

// Linux x86-64 wire layout; independent of XJ380's native 20-byte c_cc ABI.
constexpr int linux_tcgets2 = int(0x802c542aU);
constexpr int linux_tcsets2 = 0x402c542b;
constexpr int linux_tcsetsw2 = 0x402c542c;
constexpr int linux_tcsetsf2 = 0x402c542d;
struct LinuxTermios2
{
    uint32_t input, output, control, local;
    uint8_t line, characters[19];
    uint32_t input_speed, output_speed;
};
static_assert(sizeof(LinuxTermios2) == 44, "Linux termios2 ABI");

inline uint32_t linux_termios_speed(uint32_t code, uint32_t custom)
{
    static constexpr uint32_t speeds[] = {0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400,
        4800, 9600, 19200, 38400, 57600, 115200, 230400, 460800, 500000, 576000, 921600,
        1000000, 1152000, 1500000, 2000000, 2500000, 3000000, 3500000, 4000000};
    code &= 0x100f;
    if (code == 0x1000) return custom;
    return speeds[code & 0x1000 ? 15 + (code & 15) : code];
}
