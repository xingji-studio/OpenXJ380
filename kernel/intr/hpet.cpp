// SPDX-License-Identifier: Apache-2.0
#include <apic/hpet.h>
#include <dlinker.h>
#include <proto.hpp>
#include <stdint.h>
#include <boot_poll.h>
#include <diagnostics/clock_reads.h>

#if CONFIG_PROFILE_CLOCK_READS
#include "clock_read_counters.h"
#include <task/kernel_worker.h>
#include <task/scheduler.h>

static ClockReadCounters clock_read_counters;

static void clock_read_profile_emit(uint64_t epoch, uint64_t now,
                                    uint64_t previous[ClockReadCounters::slots], uint64_t &previous_dropped)
{
    uint64_t dropped = clock_read_counters.dropped_calls();
    unsigned emitted = 0, rejected = 0, batch_rows = 0;
    char batch[1024] = {};
    size_t used = 0;
    auto flush = [&]()
    {
        if (!batch_rows) return;
        // Several rows share one bounded serial record. A row per record
        // exhausts the 32-record queue once a GUI uses more clock callsites.
        if (try_write_serial_fmt("%s", batch)) emitted += batch_rows;
        else rejected += batch_rows;
        used = 0;
        batch_rows = 0;
    };
    for (unsigned index = 0; index < ClockReadCounters::slots; ++index)
    {
        ClockReadCounters::Snapshot sample = clock_read_counters.read(index);
        uint64_t delta = sample.calls - previous[index];
        previous[index] = sample.calls;
        if (!sample.caller || !delta) continue;
        // Even three maximum-width uint64 values fit in the reserved space.
        if (sizeof(batch) - used < 128) flush();
        int length = snprintf(batch + used, sizeof(batch) - used,
                              "CLOCK_PROFILE epoch=%llu pc=%llx calls=%llu\n",
                              (unsigned long long)epoch, (unsigned long long)sample.caller,
                              (unsigned long long)delta);
        if (length <= 0 || (size_t)length >= sizeof(batch) - used)
        {
            batch[used] = '\0';
            ++rejected;
            continue;
        }
        used += (size_t)length;
        ++batch_rows;
    }
    flush();
    try_write_serial_fmt("CLOCK_PROFILE_END epoch=%llu ns=%llu dropped=%llu emitted=%u rejected=%u\n",
                         (unsigned long long)epoch, (unsigned long long)now,
                         (unsigned long long)(dropped - previous_dropped), emitted, rejected);
    previous_dropped = dropped;
}

static void clock_read_profile_worker(void *)
{
    uint64_t previous[ClockReadCounters::slots] = {};
    uint64_t previous_dropped = 0;
    uint64_t epoch = 0;
    for (;;)
    {
        scheduler_sleep_ns(epoch == 0 ? 5000000000ULL : 30000000000ULL);
        uint64_t now = nanoTime();
        ++epoch;
        // No logging occurs in nanoTime itself. The permanent worker uses
        // bounded nonblocking serial publication outside all metadata locks.
        clock_read_profile_emit(epoch, now, previous, previous_dropped);
    }
}

void clock_read_profile_start()
{
    static bool started = false;
    bool expected = false;
    if (!__atomic_compare_exchange_n(&started, &expected, true, false,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    int64_t tid = (int64_t)create_kernel_worker((void *)clock_read_profile_worker, NULL, "Clock Callsite Counts");
    if (tid < 0)
    {
        __atomic_store_n(&started, false, __ATOMIC_RELAXED);
        try_write_serial_fmt("CLOCK_PROFILE_START_FAILED error=%lld\n", (long long)tid);
    }
}
#endif

HpetInfo       *info;
static uint32_t hpetPeriodFs = 0;
static uint64_t hpetBootNano = 0;

static uint64_t hpet_read_counter()
{
    volatile uint32_t *counter = (volatile uint32_t *)((uintptr_t)info + __builtin_offsetof(HpetInfo, mainCounterValue));
    uint32_t high_before, low, high_after;
    // A CPU's 64-bit load may reach an HPET as separate 32-bit MMIO accesses.
    // If low wraps between those accesses, low-then-high combines different
    // counter epochs and jumps forward by 2^32 ticks. Retry on a changed high
    // word instead. All state is local, including when CPUs read concurrently.
    do
    {
        high_before = counter[1];
        low         = counter[0];
        high_after  = counter[1];
    } while (high_before != high_after);
    return ((uint64_t)high_before << 32) | low;
}

#if CONFIG_PROFILE_CLOCK_READS
// Keep the measured function boundary explicit. Inlining would attribute a
// loop in nsleep to nsleep's caller instead of the clock-read instruction.
__attribute__((noinline))
#endif
uint64_t nanoTime()
{
    if (info == (void *)0) return 0;
#if CONFIG_PROFILE_CLOCK_READS
    clock_read_counters.record((uint64_t)__builtin_return_address(0));
#endif
    uint64_t mcv = hpet_read_counter();
    // The capability period is in femtoseconds, which need not be an integer
    // number of nanoseconds. Divide before multiplying the large tick count;
    // the remainder product fits in 64 bits even for a full 32-bit period.
    return (mcv / 1000000ULL) * hpetPeriodFs + (mcv % 1000000ULL) * hpetPeriodFs / 1000000ULL;
}
EXPORT_SYMBOL(nanoTime);

uint64_t bootNanoTime()
{
    uint64_t now = nanoTime();
    if (hpetBootNano == 0 || now < hpetBootNano) return 0;
    return now - hpetBootNano;
}
EXPORT_SYMBOL(bootNanoTime);

void nsleep(uint64_t nano)
{
    uint64_t targetTime = nanoTime();
    uint64_t after      = 0;
    while (1)
    {
        uint64_t n = nanoTime();
        if (n < targetTime)
        {
            after      += 0xffffffff - targetTime + n;
            targetTime  = n;
        }
        else
        {
            after      += n - targetTime;
            targetTime  = n;
        }
        if (after >= nano) { return; }
        boot_poll(n);
    }
}

void init_hpet(uint64_t hpet_ptr)
{
    info                         = (HpetInfo *)(((Hpet *)hpet_ptr)->base_address.address + 0xFFFF800000000000);
    uint32_t counterClockPeriod  = info->generalCapabilities >> 32;
    hpetPeriodFs                 = counterClockPeriod;
    info->generalConfiguration  |= 1;
    hpetBootNano                 = nanoTime();
    write_serial_string("Setup acpi hpet table (nano_time: ");
    write_serial_dec((uint64_t)nanoTime());
    write_serial_string(").\n");
}
