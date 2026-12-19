#pragma once

#include <proto.hpp>
#include <task/pcb.h>

static inline void syscall_log_unknown(uint64_t number)
{
    // Keep Linux syscall counts independent. Private/out-of-range numbers
    // share one bounded bucket, explicitly identified in each record.
    static uint64_t counts[1025] = {};
    const size_t bucket = number < 1024 ? size_t(number) : 1024;
    const uint64_t count = __atomic_add_fetch(&counts[bucket], 1ULL, __ATOMIC_RELAXED);
    if (!count || (count & (count - 1))) return;
    tcb_t task = get_current_task();
    pcb_t process = task ? task->parent_group : NULL;
    // One serial record avoids partial prefixes/numbers interleaving on SMP.
    // Log the first call and powers of two, preserving evidence of hot loops.
    write_serial_fmt("Unknown syscall index: nr=%llu pid=%llu tid=%llu task=%s count=%llu scope=%s\n",
                     (unsigned long long)number, process ? (unsigned long long)process->pid : 0ULL,
                     task ? (unsigned long long)task->tid : 0ULL, task ? task->name : "(none)",
                     (unsigned long long)count, bucket == 1024 ? "other" : "nr");
}
