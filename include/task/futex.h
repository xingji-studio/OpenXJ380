#pragma once

#include <mm/page.h>
#include <stdint.h>

typedef struct thread_control_block *tcb_t;

int futex_wait_user(page_directory_t *directory, uint32_t *address, uint32_t expected,
                    bool private_key, uint32_t bitset, uint64_t deadline);
int futex_wake_user(page_directory_t *directory, uint32_t *address, bool private_key,
                    uint32_t count, uint32_t bitset);
// Called only after a terminal thread has no CPU scheduler references.
void futex_thread_exit(tcb_t task);

// Trusted kernel words only; the word must outlive every waiter/notifier.
// Notification increments it before waking all matching waiters. Kernel keys
// cannot alias user futex keys. Deadlines use bootNanoTime.
int futex_wait_kernel(uint32_t *word, uint32_t expected, uint64_t deadline);
void futex_notify_kernel(uint32_t *word);
// For a single-waiter handoff, also prompt the woken CPU to schedule.
void futex_notify_kernel_reschedule(uint32_t *word);
// All masks share the compare-and-publish generation. An overlapping mask
// is required to wake an already published waiter. Plain notifications match all.
int futex_wait_kernel_masked(uint32_t *word, uint32_t expected, uint64_t deadline, uint32_t mask);
void futex_notify_kernel_masked(uint32_t *word, uint32_t mask, bool reschedule);
