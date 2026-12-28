// SPDX-License-Identifier: Apache-2.0
#include "tkip.h"
#include "wpa2.h"

extern "C"
{
#include <mbedtls/constant_time.h>
}

namespace wifi
{
namespace
{
constexpr size_t MIC_BYTES = 8;

constexpr uint8_t gf_double(uint8_t value)
{
    return uint8_t((value << 1) ^ ((value & 0x80) ? 0x1b : 0));
}

constexpr uint8_t gf_multiply(uint8_t a, uint8_t b)
{
    uint8_t product = 0;
    while (b)
    {
        if (b & 1) product ^= a;
        a = gf_double(a);
        b >>= 1;
    }
    return product;
}

constexpr uint8_t aes_sub_byte(uint8_t x)
{
    // Exponent 254 gives the AES field inverse (zero maps to zero).
    uint8_t inverse = 1;
    for (unsigned i = 254; i; i >>= 1)
    {
        if (i & 1) inverse = gf_multiply(inverse, x);
        x = gf_multiply(x, x);
    }
    uint8_t value = inverse ^ 0x63;
    for (unsigned i = 1; i <= 4; ++i) value ^= uint8_t((inverse << i) | (inverse >> (8 - i)));
    return value;
}

constexpr auto make_sbox()
{
    struct { uint16_t words[256]; } table = {};
    for (unsigned i = 0; i < 256; ++i)
    {
        const uint8_t s = aes_sub_byte(uint8_t(i)), twice = gf_double(s);
        table.words[i] = uint16_t((twice << 8) | (twice ^ s));
    }
    return table;
}

constexpr auto SBOX = make_sbox();
static_assert(SBOX.words[0] == 0xc6a5 && SBOX.words[1] == 0xf884);

uint16_t substitute(uint16_t value)
{
    const uint16_t high = SBOX.words[value >> 8];
    return SBOX.words[uint8_t(value)] ^ uint16_t((high << 8) | (high >> 8));
}

uint16_t rotate_right_one(uint16_t value)
{
    return uint16_t((value >> 1) | (value << 15));
}

uint8_t weak_iv_mask(uint8_t tsc1)
{
    return (tsc1 | 0x20) & 0x7f;
}

// IEEE 802.11 TKIP two-phase mixing. The transmitter address is A2, even
// when the MSDU source (A3) is a host behind the AP.
void mix_seed(const uint8_t *tk, const uint8_t *transmitter, uint64_t tsc, uint8_t (&seed)[16])
{
    uint16_t p[6] = {uint16_t(tsc >> 16), uint16_t(tsc >> 32), get_le16(transmitter),
                     get_le16(transmitter + 2), get_le16(transmitter + 4), 0};
    for (unsigned round = 0; round < 8; ++round)
    {
        const unsigned offset = 2 * (round & 1);
        p[0] += substitute(p[4] ^ get_le16(tk + offset));
        p[1] += substitute(p[0] ^ get_le16(tk + offset + 4));
        p[2] += substitute(p[1] ^ get_le16(tk + offset + 8));
        p[3] += substitute(p[2] ^ get_le16(tk + offset + 12));
        p[4] += substitute(p[3] ^ get_le16(tk + offset)) + round;
    }

    p[5] = uint16_t(p[4] + uint16_t(tsc));
    for (unsigned i = 0; i < 6; ++i)
        p[i] += substitute(p[(i + 5) % 6] ^ get_le16(tk + 2 * i));
    for (unsigned i = 0; i < 6; ++i)
    {
        const uint16_t word = i < 2 ? get_le16(tk + 12 + 2 * i) : 0;
        p[i] += rotate_right_one(p[(i + 5) % 6] ^ word);
    }

    seed[0] = uint8_t(tsc >> 8);
    seed[1] = weak_iv_mask(seed[0]);
    seed[2] = uint8_t(tsc);
    seed[3] = uint8_t((p[5] ^ get_le16(tk)) >> 1);
    for (unsigned i = 0; i < 6; ++i) put_le16(seed + 4 + 2 * i, p[i]);
    erase_secret(p, sizeof(p));
}

constexpr auto make_crc_table()
{
    struct { uint32_t words[256]; } table = {};
    for (unsigned i = 0; i < 256; ++i)
    {
        uint32_t crc = i;
        for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
        table.words[i] = crc;
    }
    return table;
}
constexpr auto CRC_TABLE = make_crc_table();

uint32_t rotate_left(uint32_t value, unsigned bits)
{
    return (value << bits) | (value >> (32 - bits));
}

void michael_block(uint32_t &left, uint32_t &right, uint32_t word)
{
    left ^= word;
    right ^= rotate_left(left, 17);
    left += right;
    right ^= ((left & 0xff00ff00U) >> 8) | ((left & 0x00ff00ffU) << 8);
    left += right;
    right ^= rotate_left(left, 3);
    left += right;
    right ^= rotate_left(left, 30);
    left += right;
}

void michael(const uint8_t *key, const uint8_t *frame, size_t header, const uint8_t *plain, size_t bytes,
             uint8_t (&mic)[MIC_BYTES])
{
    uint8_t addresses_and_priority[16] = {};
    __builtin_memcpy(addresses_and_priority, frame + 4, 6);      // DA for From DS.
    __builtin_memcpy(addresses_and_priority + 6, frame + 16, 6); // SA for From DS.
    if (header > HEADER_80211) addresses_and_priority[12] = frame[HEADER_80211] & 0x0f;
    uint32_t left = get_le32(key), right = get_le32(key + 4);
    for (unsigned i = 0; i < sizeof(addresses_and_priority); i += 4)
        michael_block(left, right, get_le32(addresses_and_priority + i));
    while (bytes >= 4)
    {
        michael_block(left, right, get_le32(plain));
        plain += 4;
        bytes -= 4;
    }
    uint32_t last = 0x5aU << (8 * bytes);
    for (unsigned i = 0; i < bytes; ++i) last |= uint32_t(plain[i]) << (8 * i);
    michael_block(left, right, last);
    michael_block(left, right, 0);
    for (unsigned i = 0; i < 4; ++i)
    {
        mic[i] = uint8_t(left >> (8 * i));
        mic[i + 4] = uint8_t(right >> (8 * i));
    }
}
}

bool tkip_sequence(const uint8_t *iv, uint64_t &tsc)
{
    if (iv[1] != weak_iv_mask(iv[0])) return false;
    tsc = (uint64_t(get_le32(iv + 4)) << 16) | (uint64_t(iv[0]) << 8) | iv[2];
    return true;
}

bool tkip_decrypt_group(const uint8_t *gtk, const uint8_t *frame, size_t header, uint64_t tsc,
                        size_t payload_bytes, uint8_t *plain)
{
    uint8_t seed[16], state[256], trailer[TKIP_TRAILER_BYTES];
    mix_seed(gtk, frame + 10, tsc, seed);
    for (unsigned i = 0; i < sizeof(state); ++i) state[i] = uint8_t(i);
    for (unsigned i = 0, j = 0; i < sizeof(state); ++i)
    {
        j = uint8_t(j + state[i] + seed[i % sizeof(seed)]);
        uint8_t saved = state[i];
        state[i] = state[j];
        state[j] = saved;
    }
    erase_secret(seed, sizeof(seed));

    const uint8_t *encrypted = frame + header + TKIP_IV_BYTES;
    uint32_t crc = 0xffffffffU;
    for (size_t n = 0, i = 0, j = 0; n < payload_bytes + sizeof(trailer); ++n)
    {
        i = uint8_t(i + 1);
        j = uint8_t(j + state[i]);
        uint8_t saved = state[i];
        state[i] = state[j];
        state[j] = saved;
        uint8_t byte = encrypted[n] ^ state[uint8_t(state[i] + state[j])];
        if (n < payload_bytes) plain[n] = byte;
        else trailer[n - payload_bytes] = byte;
        if (n < payload_bytes + MIC_BYTES) crc = (crc >> 8) ^ CRC_TABLE.words[uint8_t(crc ^ byte)];
    }
    erase_secret(state, sizeof(state));

    bool valid = ~crc == get_le32(trailer + MIC_BYTES);
    if (valid)
    {
        uint8_t mic[MIC_BYTES];
        // The GTK carries the authenticator's TX Michael key at octets 16-23.
        michael(gtk + 16, frame, header, plain, payload_bytes, mic);
        valid = mbedtls_ct_memcmp(mic, trailer, sizeof(mic)) == 0;
        erase_secret(mic, sizeof(mic));
    }
    erase_secret(trailer, sizeof(trailer));
    if (!valid) erase_secret(plain, payload_bytes);
    return valid;
}
}
