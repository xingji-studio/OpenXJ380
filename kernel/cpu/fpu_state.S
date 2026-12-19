// SPDX-License-Identifier: Apache-2.0
#include "../../include/cpu/fpu_layout.h"
.text
.global save_fpu_context
.type save_fpu_context,@function
save_fpu_context:
    // No compiler-generated SIMD may run before saving the interrupted state.
    // Clear the header/reserved bytes required by XRSTOR and unused YMM state.
    cld
    movq %rdi, %rsi
    leaq 512(%rdi), %rdi
    xorl %eax, %eax
    movl $40, %ecx
    rep stosq
    movl fpu_xsave_mask(%rip), %eax
    testl %eax, %eax
    jz .Lsave_legacy
    xorl %edx, %edx
    xsave64 (%rsi)
    ret
.Lsave_legacy:
    fxsave64 (%rsi)
    ret
.size save_fpu_context,.-save_fpu_context

.global restore_fpu_context
.type restore_fpu_context,@function
restore_fpu_context:
    movl fpu_xsave_mask(%rip), %eax
    testl %eax, %eax
    jz .Lrestore_legacy
    xorl %edx, %edx
    xrstor64 (%rdi)
    ret
.Lrestore_legacy:
    fxrstor64 (%rdi)
    ret
.size restore_fpu_context,.-restore_fpu_context
.section .note.GNU-stack,"",@progbits
