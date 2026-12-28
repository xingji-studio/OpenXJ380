// SPDX-License-Identifier: Apache-2.0
#include <apic/hpet.h>
#include <cpu/msr.h>
#include <dlinker.h>
#include <proto.hpp>
#include <stdint.h>
#include <apic/pvclock.h>
#include <smp/smp.h>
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

extern XSK_SMP_INFO *xsi;

HpetInfo       *info;
static uint32_t hpetPeriodFs = 0;
static uint64_t hpetBootNano = 0;

namespace {
// KVM paravirtual clock system-time structure, revision 2.
struct alignas(32) KvmClockPage
{
    uint32_t version, padding;
    uint64_t tsc_timestamp, system_time;
    uint32_t multiplier;
    int8_t   shift;
    uint8_t  flags, reserved[2];
};
static_assert(sizeof(KvmClockPage) == 32);
static_assert(__builtin_offsetof(KvmClockPage, multiplier) == 24);
static_assert(__builtin_offsetof(KvmClockPage, flags) == 29);

constexpr uint32_t kSystemTime = 0x4b564d01;
constexpr uint32_t kStableClock = (1U << 3) | (1U << 24);
constexpr uint32_t kPvEoi = 1U << 6;
constexpr uint8_t  kCrossCpuMonotonic = 1;
constexpr uint64_t kMaxTime = ~uint64_t(0);

// Every active vCPU registers its own persistent, aligned guest-RAM record.
// The page base alignment also keeps each 32-byte record in one physical page.
alignas(4096) KvmClockPage kvm_pages[MAX_CPU_NUM];
bool kvm_registered[MAX_CPU_NUM];
uint64_t kvm_epoch, hpet_epoch, latest;
uint64_t fallback_offset = kMaxTime;
bool kvm_clock_started;

struct CpuRegisters
{
    uint32_t eax, ebx, ecx, edx;
};

CpuRegisters clock_cpuid(uint32_t leaf)
{
    CpuRegisters result{};
    __asm__ volatile("cpuid" : "=a"(result.eax), "=b"(result.ebx), "=c"(result.ecx), "=d"(result.edx)
                    : "a"(leaf), "c"(0));
    return result;
}

uint64_t ordered_tsc()
{
    uint32_t low, high;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) : : "memory");
    return (uint64_t(high) << 32) | low;
}

bool read_kvm_clock(size_t index, uint64_t &ns)
{
    // Each TSC sample is paired with the record registered on this vCPU.
    // Reject an incomplete update or a withdrawn cross-vCPU stability flag.
    const auto &page = kvm_pages[index];
    for (unsigned attempt = 0; attempt != 4; ++attempt)
    {
        const uint32_t version = __atomic_load_n(&page.version, __ATOMIC_ACQUIRE);
        if (version & 1) continue;
        const uint64_t timestamp = __atomic_load_n(&page.tsc_timestamp, __ATOMIC_RELAXED);
        const uint64_t anchor    = __atomic_load_n(&page.system_time, __ATOMIC_RELAXED);
        const uint32_t scale     = __atomic_load_n(&page.multiplier, __ATOMIC_RELAXED);
        const int      shift     = __atomic_load_n(&page.shift, __ATOMIC_RELAXED);
        const uint8_t  flags     = __atomic_load_n(&page.flags, __ATOMIC_RELAXED);
        const uint64_t now       = ordered_tsc();
        if (version != __atomic_load_n(&page.version, __ATOMIC_ACQUIRE)) continue;
        if (!(flags & kCrossCpuMonotonic) || !scale || shift <= -64 || shift >= 64 || now < timestamp)
            return false;
        uint64_t delta = now - timestamp;
        if (shift < 0)
            delta >>= -shift;
        else
        {
            if (delta > (kMaxTime >> shift)) return false;
            delta <<= shift;
        }
        const uint64_t elapsed = uint64_t((__uint128_t(delta) * scale) >> 32);
        if (elapsed > kMaxTime - anchor) return false;
        ns = anchor + elapsed;
        return true;
    }
    return false;
}
} // namespace

static uint32_t kvm_features()
{
    if (!(clock_cpuid(1).ecx & (1U << 31))) return 0;
    constexpr uint32_t hypervisor_leaves[] = {0x40000000U, 0x40000100U};
    for (uint32_t leaf : hypervisor_leaves)
    {
        const auto id = clock_cpuid(leaf);
        if (id.ebx == 0x4b4d564b && id.ecx == 0x564b4d56 && id.edx == 0x4d && id.eax >= leaf + 1)
            return clock_cpuid(leaf + 1).eax;
    }
    return 0;
}

bool kvm_clock_supported()
{
    return (kvm_features() & kStableClock) == kStableClock;
}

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

static uint64_t read_hpet_time()
{
    if (info == (void *)0) return 0;
    uint64_t mcv = hpet_read_counter();
    // The capability period is in femtoseconds, which need not be an integer
    // number of nanoseconds. Divide before multiplying the large tick count;
    // the remainder product fits in 64 bits even for a full 32-bit period.
    return (mcv / 1000000ULL) * hpetPeriodFs + (mcv % 1000000ULL) * hpetPeriodFs / 1000000ULL;
}

// A concurrent reader can publish a later sample before this reader returns.
// Clamp across readers and across the one-way switch back to HPET.
static uint64_t publish_nano_time(uint64_t now)
{
    uint64_t seen = __atomic_load_n(&latest, __ATOMIC_RELAXED);
    while (now > seen && !__atomic_compare_exchange_n(&latest, &seen, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        __asm__ volatile("pause");
    return now > seen ? now : seen;
}

#if CONFIG_PROFILE_CLOCK_READS
// Keep the measured function boundary explicit. Inlining would attribute a
// loop in nsleep to nsleep's caller instead of the clock-read instruction.
__attribute__((noinline))
#endif
uint64_t nanoTime()
{
#if CONFIG_PROFILE_CLOCK_READS
    clock_read_counters.record((uint64_t)__builtin_return_address(0));
#endif
    if (!__atomic_load_n(&kvm_clock_started, __ATOMIC_ACQUIRE)) return read_hpet_time();

    uint64_t offset = __atomic_load_n(&fallback_offset, __ATOMIC_RELAXED);
    if (offset == kMaxTime)
    {
        // XJ380 keeps published tasks on their scheduler CPU. IRQ handlers
        // and the boot path also stay on the CPU that entered the call.
        const auto *cpu = get_current_cpu();
        uint64_t raw;
        if (cpu && size_t(cpu - xsi->pcr_inf) < get_cpu_num() &&
            read_kvm_clock(size_t(cpu - xsi->pcr_inf), raw) &&
            raw >= kvm_epoch && raw - kvm_epoch <= kMaxTime - hpet_epoch &&
            __atomic_load_n(&fallback_offset, __ATOMIC_RELAXED) == kMaxTime)
            return publish_nano_time(hpet_epoch + (raw - kvm_epoch));

        // Establish one continuing HPET timeline if the host stops providing
        // a valid stable clock. Progress is independent of the prior offset.
        const uint64_t hpet = read_hpet_time();
        const uint64_t previous = __atomic_load_n(&latest, __ATOMIC_RELAXED);
        const uint64_t adjustment = previous > hpet ? previous - hpet : 0;
        if (__atomic_compare_exchange_n(&fallback_offset, &offset, adjustment, false, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED))
            offset = adjustment;
        return publish_nano_time(offset > kMaxTime - hpet ? kMaxTime : hpet + offset);
    }

    const uint64_t hpet = read_hpet_time();
    return publish_nano_time(offset > kMaxTime - hpet ? kMaxTime : hpet + offset);
}
EXPORT_SYMBOL(nanoTime);

void prepare_kvm_cpu(size_t index)
{
    if (index >= MAX_CPU_NUM) return;
    const uint32_t features = kvm_features();
    if (features & kPvEoi) prepare_kvm_eoi_cpu(index);
    if ((features & kStableClock) != kStableClock) return;
    const uint64_t physical = page_virt_to_phys(reinterpret_cast<uint64_t>(&kvm_pages[index]));
    if (!physical || (physical & (alignof(KvmClockPage) - 1))) return;
    wrmsr(kSystemTime, physical | 1);
    kvm_registered[index] = true;
}

void start_kvm_clock()
{
    const auto *bsp = get_current_cpu();
    const size_t cpu_count = get_cpu_num();
    if (!bsp || !cpu_count || cpu_count > MAX_CPU_NUM) return;
    const size_t index = size_t(bsp - xsi->pcr_inf);
    if (index >= cpu_count) return;
    prepare_kvm_cpu(index);
    for (size_t cpu = 0; cpu < cpu_count; ++cpu)
    {
        // The bootstrap caller has already acquired every AP's ready state.
        if (!kvm_registered[cpu])
        {
            write_serial_string("clocksource: HPET; stable KVM clock unavailable\n");
            return;
        }
    }

    constexpr uint64_t max_anchor_error_ns = 100000;
    uint64_t before, after;
    for (unsigned attempt = 0; attempt != 8; ++attempt)
    {
        if (!read_kvm_clock(index, before)) continue;
        const uint64_t pivot = read_hpet_time();
        if (!pivot || !read_kvm_clock(index, after) || after < before || after - before > max_anchor_error_ns)
            continue;
        kvm_epoch = before;
        hpet_epoch = pivot;
        __atomic_store_n(&latest, pivot, __ATOMIC_RELAXED);
        __atomic_store_n(&kvm_clock_started, true, __ATOMIC_RELEASE);
        write_serial_fmt("clocksource: KVM pvclock; cpu_count=%llu anchor_uncertainty_ns=%llu\n",
                         uint64_t(cpu_count), after - before);
        return;
    }
    write_serial_string("clocksource: HPET; KVM clock anchor unavailable\n");
}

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
