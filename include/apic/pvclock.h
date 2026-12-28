#pragma once
// SPDX-License-Identifier: Apache-2.0
#include <stdint.h>

// The stable KVM clock permits a shorter scheduler timer period.
bool kvm_clock_supported();

// Register independent KVM facilities on each AP before it publishes readiness.
void prepare_kvm_cpu(size_t index);
void prepare_kvm_eoi_cpu(size_t index);
// BSP only, after all APs have published readiness.
void start_kvm_clock();
