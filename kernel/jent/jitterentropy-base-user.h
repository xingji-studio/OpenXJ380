// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <errno.h>
#include <stdint.h>

#ifndef UINT32_C
#define UINT32_C(v) v##U
#define UINT64_C(v) v##ULL
#define UINT32_MAX __UINT32_MAX__
#define UINT64_MAX __UINT64_MAX__
#endif

void *malloc(size_t);
void free(void *);
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);

static inline void jent_get_nstime(uint64_t *out)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    *out = ((uint64_t)hi << 32) | lo;
}

static inline void jent_memset_secure(void *ptr, size_t len)
{
    volatile unsigned char *p = ptr;
    while (len--) *p++ = 0;
}

static inline void *jent_zalloc(size_t len)
{
    void *p = malloc(len);
    return p ? memset(p, 0, len) : NULL;
}

static inline void jent_zfree(void *ptr, size_t len)
{
    if (!ptr) return;
    jent_memset_secure(ptr, len);
    free(ptr);
}

static inline int jent_fips_enabled(void) { return 0; }
static inline uint32_t jent_cache_size_roundup(int all)
{
    (void)all;
    return 0; // Use the library default when cache sizes are unknown.
}

static inline uint64_t rol64(uint64_t x, int n)
{
    return (x << (n & 63)) | (x >> ((64 - n) & 63));
}
