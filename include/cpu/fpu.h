#pragma once

#include <cpu/fpu_layout.h>
#include <stdint.h>

typedef struct
{
    uint8_t fxsave_area[FPU_CONTEXT_BYTES] __attribute__((aligned(FPU_CONTEXT_ALIGNMENT)));
} fpu_context_t;

extern "C" uint32_t fpu_xsave_mask;
extern "C" void     save_fpu_context(fpu_context_t *ctx);
extern "C" void     restore_fpu_context(fpu_context_t *ctx);
bool                init_fpu_cpu();
void                initialize_fpu_context(fpu_context_t *ctx);

static inline fpu_context_t *entry_fpu_context(const void *registers)
{
    return reinterpret_cast<fpu_context_t *>((reinterpret_cast<uint64_t>(registers) - FPU_CONTEXT_BYTES) &
                                             ~uint64_t(FPU_CONTEXT_ALIGNMENT - 1));
}
