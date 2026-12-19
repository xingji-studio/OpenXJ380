// SPDX-License-Identifier: Apache-2.0
#pragma once

// Standard XSAVE: legacy 512, header 64, YMM_Hi128 256. AVX-512/AMX stay disabled.
#define FPU_CONTEXT_BYTES 832
#define FPU_CONTEXT_ALIGNMENT 64
