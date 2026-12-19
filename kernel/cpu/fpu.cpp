// SPDX-License-Identifier: Apache-2.0
#include <cpu/fpu.h>
#include <krlibc.h>

extern "C" {
uint32_t fpu_xsave_mask = 0;
}
static bool configured;

static void cpuid(uint32_t leaf, uint32_t subleaf, uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d)
{ asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(subleaf)); }

bool init_fpu_cpu()
{
    uint32_t a, b, c, d;
    cpuid(0, 0, a, b, c, d);
    uint32_t max_leaf = a;
    cpuid(1, 0, a, b, c, d);
    uint32_t available = 0;
    if ((c & (1U << 26)) && max_leaf >= 0xd)
    {
        bool avx = c & (1U << 28);
        cpuid(0xd, 0, a, b, c, d);
        if ((a & 3) == 3) available = 3;
        if (available && avx && (a & 4))
        {
            cpuid(0xd, 2, a, b, c, d);
            if (a == 256 && b == 576 && !(c & 1)) available |= 4;
        }
    }
    // BSP selects one format. APs cannot silently downgrade migrating tasks.
    if (!configured)
    {
        fpu_xsave_mask = available;
        configured     = true;
    }
    if ((available & fpu_xsave_mask) != fpu_xsave_mask) return false;
    if (fpu_xsave_mask)
    {
        uint64_t cr4;
        asm volatile("mov %%cr4, %0" : "=r"(cr4));
        cr4 |= 1ULL << 18;
        asm volatile("mov %0, %%cr4" ::"r"(cr4) : "memory");
        asm volatile("xsetbv" ::"c"(0), "a"(fpu_xsave_mask), "d"(0) : "memory");
        cpuid(0xd, 0, a, b, c, d);
        if (b > FPU_CONTEXT_BYTES) return false;
    }
    fpu_context_t initial;
    initialize_fpu_context(&initial);
    restore_fpu_context(&initial);
    return true;
}

void initialize_fpu_context(fpu_context_t *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    *reinterpret_cast<uint16_t *>(ctx->fxsave_area)      = 0x37f;
    *reinterpret_cast<uint32_t *>(ctx->fxsave_area + 24) = 0x1f80;
    *reinterpret_cast<uint32_t *>(ctx->fxsave_area + 28) = 0xffbf;
}
