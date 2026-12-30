#include <apic/apic.h>
#include <apic/pvclock.h>
#include <apic/irq.h>
#include <apic/madt.h>
#include <cpu/lock.h>
#include <cpu/msr.h>
#include <cpu/regio.h>
#include <pctable/idt.h>
#include <proto.hpp>
#include <rng.h>
#include <smp/smp.h>

APIC_INFO ApicInfo;
static spin_t ioapic_lock = SPIN_INIT;
static uint32_t ioapic_gsi_base;

struct LevelIrq
{
    LevelIrqHandler handler;
    void *context;
    uint32_t redirection;
    bool active;
    unsigned unclaimed;
};

static constexpr unsigned LEVEL_IRQ_BASE = 0x60;
static constexpr unsigned LEVEL_IRQ_COUNT = 8;
static constexpr uint32_t IOAPIC_MASKED = 1U << 16;
static LevelIrq level_irqs[LEVEL_IRQ_COUNT];
extern "C" int_func level_irq_entries[LEVEL_IRQ_COUNT];
extern IDT_GATE_TYPE idt_gate[256];
void init_idt_desc(uint8_t number, uint8_t gate_type, int_func function, uint8_t privilege, void *data);

/**
 *
 * @brief 检测APIC是否存在
 *
 * @return 0=NotSupport 1=APIC 2=x2APIC
 *
 */
uint8_t check_apic()
{
    uint32_t cpuid_eax, cpuid_ebx, cpuid_ecx, cpuid_edx;
    asm_cpuid(1, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    if (cpuid_ecx & CPUID_ECX_x2APIC)
    {
        // 支持x2APIC
        return 2;
    }
    else if (cpuid_edx & CPUID_EDX_APIC)
    {
        // 支持xAPIC
        return 1;
    }
    return 0;
}

static inline void mmio_write32(uint64_t addr, uint32_t data)
{
    asm volatile("movl %1, (%0)" : : "r"(addr), "ir"(data) : "memory");
}

static inline uint32_t mmio_read32(uint64_t addr)
{
    uint32_t ret;
    asm volatile("movl (%1), %0" : "=r"(ret) : "r"(addr) : "memory");
    return ret;
}

void lapic_write(uint32_t reg, uint64_t value)
{
    if (ApicInfo.x2Apic)
    {
        wrmsr(0x800 + (reg >> 4), value);
        return;
    }
    mmio_write32((uint64_t)ApicInfo.LocalApicAddr + reg, (uint32_t)value);
}

uint32_t lapic_read(uint32_t reg)
{
    if (ApicInfo.x2Apic) { return rdmsr(0x800 + (reg >> 4)); }
    return mmio_read32((uint64_t)ApicInfo.LocalApicAddr + reg);
}

uint64_t lapic_id()
{
    if (ApicInfo.x2Apic) { return lapic_read(LAPIC_REG_ID); }
    return (lapic_read(LAPIC_REG_ID) >> 24);
}

void lapic_send_reschedule(uint32_t apic_id)
{
    if (ApicInfo.x2Apic)
    {
        lapic_write(LAPIC_REG_ICR0, ((uint64_t)apic_id << 32) | SCHEDULER_RESCHEDULE_VECTOR);
        return;
    }
    if (apic_id > 255) return;

    // Protect the split xAPIC ICR write from a nested interrupt on this CPU.
    // If another IPI is pending, the runnable task can use the timer path.
    uint64_t flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    if (!(lapic_read(LAPIC_REG_ICR0) & (1U << 12)))
    {
        lapic_write(LAPIC_REG_ICR1, apic_id << 24);
        lapic_write(LAPIC_REG_ICR0, SCHEDULER_RESCHEDULE_VECTOR);
    }
    if (flags & 0x200) asm volatile("sti" : : : "memory");
}

static void ioapic_write(uint32_t reg, uint32_t value)
{
    mmio_write32(ApicInfo.ioApicAddr, reg);
    mmio_write32(ApicInfo.ioApicAddr + 0x10, value);
}

static uint32_t ioapic_read(uint32_t reg)
{
    mmio_write32(ApicInfo.ioApicAddr, reg);
    return mmio_read32(ApicInfo.ioApicAddr + 0x10);
}

void ioapic_disable(uint8_t vector)
{
    spin_lock(&ioapic_lock);
    uint64_t index  = 0x10 + ((vector - 32) * 2);
    uint64_t value  = (uint64_t)ioapic_read(index + 1) << 32 | (uint64_t)ioapic_read(index);
    value          |= (0x10000UL);
    ioapic_write(index, (uint32_t)(value & 0xFFFFFFFF));
    ioapic_write(index + 1, (uint32_t)(value >> 32));
    spin_unlock(&ioapic_lock);
}

uint32_t ioapic_gsi_count()
{
    spin_lock(&ioapic_lock);
    uint32_t count = ((ioapic_read(1) & 0xff0000) >> 16) + 1;
    spin_unlock(&ioapic_lock);
    return count;
}

void ioapic_mask_all()
{
    uint32_t gsi_count = ioapic_gsi_count();
    spin_lock(&ioapic_lock);
    for (uint32_t j = 0; j < gsi_count; j++)
    {
        uint64_t ioredtbl = j * 2 + 16;
        switch ((ioapic_read(ioredtbl) >> 8) & 0b111)
        {
        case 0b000: // Fixed
        case 0b001: // Lowest Priority
            break;
        default: continue;
        }

        ioapic_write(ioredtbl, (1 << 16)); // mask
        ioapic_write(ioredtbl + 1, 0);
    }
    spin_unlock(&ioapic_lock);
}

void ioapic_add(uint8_t vector, uint32_t irq)
{
    uint32_t ioredtbl  = (uint32_t)(0x10 + (uint32_t)(irq * 2));
    uint64_t redirect  = (uint64_t)vector;
    redirect          |= lapic_id() << 56;
    spin_lock(&ioapic_lock);
    ioapic_write(ioredtbl, (uint32_t)redirect);
    ioapic_write(ioredtbl + 1, (uint32_t)(redirect >> 32));
    spin_unlock(&ioapic_lock);
}

// MSI and line interrupts use the same per-vector frame and scheduler entry.
// A zero redirection register identifies a message route.
static int reserve_device_irq_locked(LevelIrqHandler handler, void *context, uint32_t redirection)
{
    for (unsigned i = 0; i < LEVEL_IRQ_COUNT; ++i)
    {
        const unsigned vector = LEVEL_IRQ_BASE + i;
        const auto &gate = idt_gate[vector];
        const uintptr_t entry = gate.offset_1 | ((uintptr_t)gate.offset_2 << 16) |
                                ((uintptr_t)gate.offset_3 << 32);
        if (entry != (uintptr_t)undefined_interrupt) continue;

        LevelIrq &irq = level_irqs[i];
        irq.handler = handler;
        irq.context = context;
        irq.redirection = redirection;
        irq.unclaimed = 0;
        init_idt_desc(vector, X86_64_INTR_GATE, level_irq_entries[i], 0, nullptr);
        __atomic_store_n(&irq.active, true, __ATOMIC_RELEASE);
        return (int)i;
    }
    return -ENOSPC;
}

int ioapic_register_level_irq(uint32_t gsi, bool active_low, LevelIrqHandler handler, void *context)
{
    const uint64_t destination = lapic_id();
    // Existing legacy routes use the ISA pins. Claim only a masked input on
    // the I/O APIC described by the first MADT controller entry.
    if (!ApicInfo.ioApicAddr || !handler || gsi < 16 || gsi < ioapic_gsi_base || destination > 255)
        return -ENODEV;
    const uint32_t pin = gsi - ioapic_gsi_base;
    if (pin >= ioapic_gsi_count()) return -ENODEV;

    const uint32_t redirection = 0x10 + pin * 2;
    spin_lock(&ioapic_lock);
    int slot = -EBUSY;
    if (ioapic_read(redirection) & IOAPIC_MASKED)
    {
        slot = reserve_device_irq_locked(handler, context, redirection);
        if (slot >= 0)
        {
            ioapic_write(redirection + 1, (uint32_t)destination << 24);
            ioapic_write(redirection, (LEVEL_IRQ_BASE + (unsigned)slot) | (1U << 15) |
                                      (active_low ? (1U << 13) : 0));
        }
    }
    spin_unlock(&ioapic_lock);
    return slot;
}

int apic_reserve_message_irq(LevelIrqHandler handler, void *context, uint32_t *address, uint16_t *data)
{
    const uint64_t destination = lapic_id();
    if (!handler || destination > 255) return -ENODEV;

    spin_lock(&ioapic_lock);
    int slot = reserve_device_irq_locked(handler, context, 0);
    spin_unlock(&ioapic_lock);
    if (slot >= 0)
    {
        *address = 0xfee00000U | ((uint32_t)destination << 12);
        *data = (1U << 14) | (LEVEL_IRQ_BASE + (unsigned)slot);
    }
    return slot;
}

void apic_release_unused_message_irq(int slot)
{
    if (slot < 0 || (unsigned)slot >= LEVEL_IRQ_COUNT) return;

    spin_lock(&ioapic_lock);
    LevelIrq &irq = level_irqs[slot];
    if (irq.redirection == 0 && __atomic_load_n(&irq.active, __ATOMIC_ACQUIRE))
    {
        __atomic_store_n(&irq.active, false, __ATOMIC_RELEASE);
        init_idt_desc(LEVEL_IRQ_BASE + (unsigned)slot, X86_64_INTR_GATE, undefined_interrupt, 0, nullptr);
    }
    spin_unlock(&ioapic_lock);
}

bool apic_device_irq_active(int irq)
{
    return irq >= 0 && (unsigned)irq < LEVEL_IRQ_COUNT &&
           __atomic_load_n(&level_irqs[irq].active, __ATOMIC_ACQUIRE);
}

bool apic_handle_device_irq(uint64_t slot)
{
    if (slot >= LEVEL_IRQ_COUNT) return false;
    LevelIrq &irq = level_irqs[slot];
    if (!__atomic_load_n(&irq.active, __ATOMIC_ACQUIRE)) return false;
    const LevelIrqResult result = irq.handler(irq.context);
    if (result != LevelIrqResult::Unclaimed)
    {
        rng_record_event(RandomEvent::Device);
        irq.unclaimed = 0;
        return result == LevelIrqResult::Reschedule;
    }
    if (irq.redirection && ++irq.unclaimed == 32)
    {
        // Firmware may route other devices to this input. If their
        // level stays asserted, stop the storm and let RX poll.
        spin_lock(&ioapic_lock);
        ioapic_write(irq.redirection, ioapic_read(irq.redirection) | IOAPIC_MASKED);
        __atomic_store_n(&irq.active, false, __ATOMIC_RELEASE);
        spin_unlock(&ioapic_lock);
    }
    return false;
}

void init_IOApic()
{
    write_serial_string("Initializing IOAPIC...\n");

    ioapic_add((uint8_t)32, 0);
    ioapic_add((uint8_t)33, 1);
    ioapic_add((uint8_t)34, 12);
    ioapic_add((uint8_t)40, 5);

    write_serial_string("Setup I/O apic.\n");

    write_serial_string("IOAPIC Address: ");
    write_serial_hex(ApicInfo.ioApicAddr);
    write_serial_string("\n");
    write_serial_string("IOAPIC Initialize Success.\n");
}

/**
 *
 * @brief 初始化(Local) x2APIC
 *
 * @param MADT MADT表地址
 *
 */
struct LapicClockSample
{
    uint64_t before, after;
    uint32_t count;
};

static constexpr uint64_t LAPIC_CALIBRATION_WINDOW_NS = 10000000ULL;
static constexpr uint64_t LAPIC_CALIBRATION_LIMIT_NS = 250000000ULL;
static constexpr uint64_t LAPIC_TIMER_PERIOD_NS = 4000000ULL; // Native 250 Hz.
static constexpr uint64_t KVM_LAPIC_TIMER_PERIOD_NS = 250000ULL; // KVM 4 kHz.

static bool sample_lapic_clock(LapicClockSample *sample)
{
    // The APIC read occurs somewhere inside this HPET bracket. Device/MMIO
    // delays outside the bracket must not be counted as elapsed APIC ticks.
    sample->before = nanoTime();
    sample->count = lapic_read(LAPIC_REG_TIMER_CURCNT);
    sample->after = nanoTime();
    return sample->after >= sample->before &&
           sample->after - sample->before <= LAPIC_CALIBRATION_LIMIT_NS;
}

static bool lapic_calibration_value(const LapicClockSample &start, const LapicClockSample &end,
                                    uint32_t *initial, uint64_t *elapsed, uint64_t *uncertainty,
                                    uint64_t period_ns)
{
    if (start.after < start.before || end.after < end.before || end.before < start.after ||
        end.after - start.before > LAPIC_CALIBRATION_LIMIT_NS || start.count == 0 || end.count == 0 ||
        end.count >= start.count)
        return false;
    uint64_t start_width = start.after - start.before;
    uint64_t end_width = end.after - end.before;
    uint64_t start_mid = start.before + start_width / 2;
    uint64_t end_mid = end.before + end_width / 2;
    *elapsed = end_mid - start_mid;
    *uncertainty = start_width + end_width;
    // Bracket widths bound midpoint timing error to at most 5%. Reject a
    // sample dominated by MMIO latency rather than guessing its frequency.
    if (*elapsed < LAPIC_CALIBRATION_WINDOW_NS || *uncertainty > *elapsed / 10) return false;
    uint64_t ticks = (uint64_t)start.count - end.count;
    // u32 ticks * 4,000,000 fits in u64; no freestanding 128-bit division.
    uint64_t value = (ticks * period_ns + *elapsed / 2) / *elapsed;
    if (value == 0 || value > 0xffffffffULL) return false;
    *initial = (uint32_t)value;
    return true;
}

void init_lApic()
{
    const uint64_t period_ns = kvm_clock_supported() ? KVM_LAPIC_TIMER_PERIOD_NS : LAPIC_TIMER_PERIOD_NS;
    lapic_write(LAPIC_REG_SPURIOUS, 0xff | 1 << 8);
    lapic_write(LAPIC_REG_TIMER, 32); // 32为 ioapic 时钟中断向量
    lapic_write(LAPIC_REG_TIMER_DIV, 11);
    lapic_write(LAPIC_REG_TIMER_INITCNT, ~((uint32_t)0));
    uint64_t began = nanoTime();
    uint32_t calibrated = 0;
    uint64_t best_elapsed = 0, best_uncertainty = 0, best_error_ppm = ~0ULL;
    bool stop = false;
    for (unsigned attempt = 0; attempt < 3 && !stop; ++attempt)
    {
        LapicClockSample start, end;
        if (!sample_lapic_clock(&start) || start.after < began ||
            start.after - began >= LAPIC_CALIBRATION_LIMIT_NS)
            break;
        bool waited = false;
        for (unsigned poll = 0; poll < 100000; ++poll)
        {
            uint64_t now = nanoTime();
            if (now < start.after || now < began || now - began >= LAPIC_CALIBRATION_LIMIT_NS)
            {
                stop = true;
                break;
            }
            if (now - start.after >= LAPIC_CALIBRATION_WINDOW_NS)
            {
                waited = true;
                break;
            }
            asm volatile("pause" ::: "memory");
        }
        if (!waited || !sample_lapic_clock(&end) || end.after < began ||
            end.after - began >= LAPIC_CALIBRATION_LIMIT_NS)
            break;
        uint32_t initial;
        uint64_t elapsed, uncertainty;
        if (!lapic_calibration_value(start, end, &initial, &elapsed, &uncertainty, period_ns)) continue;
        // All durations are bounded above by 250ms before multiplication.
        uint64_t error_ppm = uncertainty * 1000000ULL / elapsed;
        if (error_ppm < best_error_ppm)
        {
            calibrated = initial;
            best_elapsed = elapsed;
            best_uncertainty = uncertainty;
            best_error_ppm = error_ppm;
        }
    }
    if (calibrated == 0)
    {
        calibrated = 0x100000;
        write_serial_string("APIC timer calibration unavailable, using fallback initial=1048576.\n");
    }
    lapic_write(LAPIC_REG_TIMER, lapic_read(LAPIC_REG_TIMER) | 1 << 17);
    lapic_write(LAPIC_REG_TIMER_INITCNT, calibrated);
    write_serial_fmt("APIC timer: cpu=%llu initial=%u target_hz=%u measured_ns=%llu uncertainty_ns=%llu\n",
                     (unsigned long long)lapic_id(), (unsigned)calibrated, (unsigned)(1000000000ULL / period_ns),
                     (unsigned long long)best_elapsed,
                     (unsigned long long)best_uncertainty);
}

/**
 *
 * @brief 初始化Local APIC
 *
 * @param MADT MADT表地址
 *
 */
void init_apic(uint64_t MADT0)
{
    write_serial_string("Initializing APIC...\n");
    __asm__ volatile("cli" ::: "memory");

    // 屏蔽8259A
    disable_8259A();
    write_serial_string("Mask 8259A Success.\n");
    io_mfence();

    switch (check_apic())
    {
    case 2:
        write_serial_string("Your PC support x2APIC.\n");
        ApicInfo.x2Apic = true;
        break;
    case 1:
        write_serial_string("Your PC support xAPIC.\n");
        ApicInfo.x2Apic = false;
        break;
    default:
        while (1)
            ;
        break; // 虽然这里理论上永远都不会执行...
    }

    uint64_t ia32_apic_base  = rdmsr(0x1b);
    ia32_apic_base          |= 1 << 11;
    if (ApicInfo.x2Apic) { ia32_apic_base |= 1 << 10; }
    wrmsr(0x1b, ia32_apic_base);

    MADT *madt             = (MADT *)MADT0;
    ApicInfo.LocalApicAddr = (uint64_t)madt->local_apic_address + 0xffff800000000000;
    uint64_t current       = 0;
    for (;;)
    {
        if (current + ((uint32_t)sizeof(MADT) - 1) >= madt->h.Length) { break; }
        MadtHeader *header = (MadtHeader *)((uint64_t)(&madt->entries) + current);
        if (header->entry_type == MADT_APIC_IO)
        {
            MadtIOApic *ioapic  = (MadtIOApic *)((uint64_t)(&madt->entries) + current);
            ApicInfo.ioApicAddr = (uint64_t)ioapic->address + 0xffff800000000000;
            ioapic_gsi_base    = ioapic->gsib;
            break;
        }
        current += (uint64_t)header->length;
    }

    init_lApic();
    init_IOApic();


    write_serial_string("APIC Initialize Success.\n");
}

// KVM MSR_KVM_EOI_EN points to a persistent, aligned word per vCPU.
// Keep concurrently updated words on separate cache lines.
struct alignas(64) KvmEoiSlot
{
    uint32_t word;
    bool     registered;
};

static KvmEoiSlot kvm_eoi[MAX_CPU_NUM];
static bool kvm_eoi_enabled;

void prepare_kvm_eoi_cpu(size_t index)
{
    if (index >= MAX_CPU_NUM) return;
    KvmEoiSlot &slot = kvm_eoi[index];
    const uint64_t physical = page_virt_to_phys(reinterpret_cast<uint64_t>(&slot.word));
    if (!physical || (physical & 3)) return;
    __atomic_store_n(&slot.word, 0U, __ATOMIC_RELAXED);
    __atomic_signal_fence(__ATOMIC_RELEASE);
    wrmsr(0x4b564d04, physical | 1);
    __atomic_store_n(&slot.registered, true, __ATOMIC_RELEASE);
    __atomic_store_n(&kvm_eoi_enabled, true, __ATOMIC_RELEASE);
}

void send_eoi()
{
    // Never use another CPU's hint, including during AP startup or if a
    // caller has enabled interrupts and can migrate. A normal EOI is legal
    // even when KVM offers the optimization.
    if (__atomic_load_n(&kvm_eoi_enabled, __ATOMIC_ACQUIRE) && !(get_rflags() & (1U << 9)))
    {
        const size_t index = try_local_cpu_index();
        if (index < MAX_CPU_NUM && __atomic_load_n(&kvm_eoi[index].registered, __ATOMIC_ACQUIRE))
        {
            // KVM can revoke the hint at any time. Test and clear in one RMW.
            if (__atomic_fetch_and(&kvm_eoi[index].word, ~1U, __ATOMIC_ACQ_REL) & 1U) return;
        }
    }
    lapic_write(0xb0, 0);
}
