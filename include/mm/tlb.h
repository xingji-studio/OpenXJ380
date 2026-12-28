// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

// Reserved independently of device IRQ allocation and the LAPIC spurious vector.
#define TLB_SHOOTDOWN_VECTOR 0xf1

// Bound the number of INVLPGs performed with IRQs masked per request.
constexpr uint32_t TLB_BATCH_PAGES = 64;

// Synchronous user-page invalidation. Call after publishing the PTE and before
// reusing its old frame, outside spin locks and allocator critical sections.
// The caller retains the address-space lifetime and serializes PTE writers.
void tlb_invalidate_user_page(uint64_t address);
// The address range must consist of consecutive, aligned user pages.
void tlb_invalidate_user_range(uint64_t address, uint32_t pages);
