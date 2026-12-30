// SPDX-License-Identifier: Apache-2.0
#pragma once

// Optional, pointer-free tail after the last boot extension, aligned like BOOT_CONFIG.
#define BOOT_FLAG_ENTROPY (1ULL << 15)
#define XJ_SEED_EFI 1
#define XJ_SEED_TPM 2
#define XJ_SEED_BYTES 44

typedef struct
{
    unsigned char version, length, source, reserved;
    unsigned char bytes[XJ_SEED_BYTES];
} XJ_BOOT_ENTROPY;

static inline void xj_seed_erase(void *data, __SIZE_TYPE__ count)
{
    volatile unsigned char *p = (volatile unsigned char *)data;
    while (count--) *p++ = 0;
}

static inline int xj_seed_valid(const XJ_BOOT_ENTROPY *seed)
{
    if (seed->version != 1 || seed->length != XJ_SEED_BYTES || seed->reserved ||
        (seed->source != XJ_SEED_EFI && seed->source != XJ_SEED_TPM))
        return 0;
    // Reject obvious broken firmware responses, including an untouched buffer.
    unsigned diff = 0;
    for (unsigned i = 1; i < XJ_SEED_BYTES; ++i) diff |= seed->bytes[i] ^ seed->bytes[0];
    return diff != 0;
}
