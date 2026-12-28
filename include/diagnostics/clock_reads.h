// SPDX-License-Identifier: Apache-2.0
#pragma once

// Opt-in callsite counts for a diagnostic kernel. This does not change the
// clock source, time conversion, scheduler policy or application arguments.
#ifndef CONFIG_PROFILE_CLOCK_READS
#define CONFIG_PROFILE_CLOCK_READS 0
#endif

#if CONFIG_PROFILE_CLOCK_READS
// Call once after the BSP's idle task and SMP run queues are initialized.
void clock_read_profile_start();
#endif
