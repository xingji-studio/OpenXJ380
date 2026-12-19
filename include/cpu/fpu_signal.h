// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cpu/fpu.h>

constexpr unsigned FPU_SIGNAL_MAX_BYTES = FPU_CONTEXT_BYTES + 4;
// A zero size means invalid Linux software metadata. Legacy frames use 512.
unsigned           fpu_signal_frame_size(const uint8_t *legacy);
unsigned           export_fpu_signal(uint8_t *destination, const fpu_context_t *source);
bool               import_fpu_signal(fpu_context_t *destination, const uint8_t *source, unsigned size);
