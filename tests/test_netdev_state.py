"""Execute the production registry with two NICs and bounded IRQ/futex adapters."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class NetdevStateTests(unittest.TestCase):
    def test_publication_selection_link_and_per_device_interrupts(self):
        with tempfile.TemporaryDirectory(prefix="xj380-netdev-") as temporary:
            work = Path(temporary)
            headers = {
                "proto.hpp": """
#pragma once
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <cassert>
#include <cstddef>
int printk(const char *, ...);
void scheduler_sleep_ns(uint64_t);
uint64_t bootNanoTime();
""",
                "pci/pci.h": """
#pragma once
#include <cstdint>
struct pci_device_t { unsigned id; };
#define PCI_CONF_COMMAND 4
#define PCI_RCMD_DISABLE_INTR (1U << 10)
uint32_t pci_read_command(pci_device_t *, uint8_t);
void pci_write_command(pci_device_t *, uint8_t, uint32_t);
""",
                "acpi/pci_irq.h": """
#pragma once
#include <pci/pci.h>
struct PciIntxRoute { uint32_t gsi; bool active_low; };
int acpi_pci_intx_route(pci_device_t *, PciIntxRoute *);
""",
                "apic/irq.h": """
#pragma once
#include <cstdint>
enum class LevelIrqResult { Unclaimed, Handled, Reschedule };
using LevelIrqHandler = LevelIrqResult (*)(void *);
int apic_reserve_message_irq(LevelIrqHandler, void *, uint32_t *, uint16_t *);
void apic_release_unused_message_irq(int);
int ioapic_register_level_irq(uint32_t, bool, LevelIrqHandler, void *);
bool apic_device_irq_active(int);
""",
                "cpu/lock.h": """
#pragma once
#include <cassert>
struct spin_t { bool held; };
#define SPIN_INIT {false}
inline void spin_lock(spin_t *s) { assert(!s->held); s->held = true; }
inline void spin_unlock(spin_t *s) { assert(s->held); s->held = false; }
""",
                "dlinker.h": "#pragma once\n#define EXPORT_SYMBOL(name)\n",
                "task/futex.h": """
#pragma once
#include <cstdint>
int futex_wait_kernel(uint32_t *, uint32_t, uint64_t);
void futex_notify_kernel_reschedule(uint32_t *);
""",
            }
            for path, text in headers.items():
                target = work / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(text)
            source = work / "registry.cpp"
            source.write_text('#include "' + str(ROOT / "kernel/netdev.cpp") + '"\n' + r'''
struct TestDevice { bool started, pending; unsigned arms; };
static TestDevice devices[MAX_NETDEV_NUM];
static pci_device_t pci[MAX_NETDEV_NUM];
static LevelIrqHandler handlers[32];
static void *contexts[32];
static unsigned messages, routed, starts, sleeps, waits, notifications;
static uint32_t *wait_word;
static bool notify_during_arm;
int printk(const char *, ...) { assert(!g_netdev_lock.held); return 0; }
void scheduler_sleep_ns(uint64_t) { assert(!g_netdev_lock.held); ++sleeps; }
uint64_t bootNanoTime() { return 100; }
uint32_t pci_read_command(pci_device_t *, uint8_t) { return PCI_RCMD_DISABLE_INTR; }
void pci_write_command(pci_device_t *, uint8_t, uint32_t v) { assert(!(v & PCI_RCMD_DISABLE_INTR)); }
int acpi_pci_intx_route(pci_device_t *p, PciIntxRoute *r)
{
    assert(!g_netdev_lock.held); r->gsi = p->id + 10; r->active_low = true; return 0;
}
int apic_reserve_message_irq(LevelIrqHandler h, void *c, uint32_t *a, uint16_t *d)
{
    assert(!g_netdev_lock.held); unsigned id = messages++;
    handlers[id] = h; contexts[id] = c; *a = 0xfee00000; *d = 0x40 + id; return id;
}
void apic_release_unused_message_irq(int) { assert(false); }
int ioapic_register_level_irq(uint32_t gsi, bool low, LevelIrqHandler h, void *c)
{
    assert(low && !g_netdev_lock.held); ++routed; handlers[gsi] = h; contexts[gsi] = c; return gsi;
}
bool apic_device_irq_active(int irq) { return irq >= 0; }
void futex_notify_kernel_reschedule(uint32_t *word) { ++*word; ++notifications; }
int futex_wait_kernel(uint32_t *word, uint32_t expected, uint64_t deadline)
{
    assert(!g_netdev_lock.held && deadline > 100); ++waits; wait_word = word;
    return *word != expected ? -EAGAIN : -ETIMEDOUT;
}
static int send(void *, void *, uint32_t n) { return int(n); }
static int recv(void *, void *, uint32_t) { return 0; }
static bool acknowledge(void *opaque) { return static_cast<TestDevice *>(opaque)->pending; }
static bool arm(void *opaque)
{
    auto *d = static_cast<TestDevice *>(opaque); ++d->arms;
    if (notify_during_arm) netdev_notify_rx(&g_devices[d - devices].device);
    return !d->pending;
}
static const NetdevRxIrqOps ops = {acknowledge, arm};
static bool setup(void *opaque, pci_device_t *, uint32_t addr, uint16_t data)
{
    assert(!g_netdev_lock.held && addr == 0xfee00000 && data >= 0x40);
    assert(!static_cast<TestDevice *>(opaque)->started); return true;
}
static void start(void *opaque)
{
    auto *d = static_cast<TestDevice *>(opaque);
    assert(!g_netdev_lock.held && !netdev_find(unsigned(d - devices) + 1));
    d->started = true; ++starts;
}
int main()
{
    uint8_t mac[6] = {2, 0, 0, 0, 0, 1};
    NetdevRegistration r = {sizeof(r), 1, NetdevKind::Ethernet, true,
                            &devices[0], mac, 2048, send, recv, &pci[0], &ops, setup, start};
    assert(!get_default_netdev() && !netdev_find(0) && !netdev_find(1));
    auto *first = netdev_register(&r);
    assert(first && get_default_netdev() == first && netdev_link_up(first));
    assert(starts == 1 && messages == 1 && !netdev_register(&r));
    r.desc = &devices[1]; r.pci = &pci[1]; r.kind = NetdevKind::Wifi; r.link_up = false;
    auto *second = netdev_register(&r);
    assert(second && second != first && messages == 2 && starts == 2);
    assert(get_default_netdev() == first && !netdev_link_up(second));
    NetdevInfo info;
    assert(!netdev_get_info(second, &info) && info.id == 2 && !std::strcmp(info.name, "w0"));
    assert(info.kind == NetdevKind::Wifi && !info.link_up);
    assert(netdev_find(2) == second && !netdev_find(MAX_NETDEV_NUM + 1));
    assert(!netdev_start_rx_irq(second) && !routed);
    assert(!netdev_select(second) && get_default_netdev() == second);
    assert(!netdev_set_link(second, true) && netdev_link_up(second));
    unsigned before = notifications;
    assert(!netdev_set_link(second, true) && notifications == before);
    assert(!netdev_set_link(second, false) && !netdev_set_link(second, true));
    assert(!netdev_get_info(second, &info) && info.link_up && info.link_generation == 3);
    netdev_wait_rx(first, false); auto *first_word = wait_word;
    notify_during_arm = true;
    netdev_wait_rx(second, false);
    assert(wait_word != first_word && !sleeps && waits == 2 && devices[1].arms == 1);
    devices[1].pending = true;
    assert(handlers[1](contexts[1]) == LevelIrqResult::Handled);
    assert(handlers[0](contexts[0]) == LevelIrqResult::Unclaimed);
    before = waits; netdev_wait_rx(second, true); assert(waits == before);
    r.desc = &devices[2]; r.pci = &pci[2]; pci[2].id = 2; r.setup_irq = nullptr; r.start = nullptr;
    auto *third = netdev_register(&r);
    assert(third && !netdev_start_rx_irq(third) && routed == 1 && !netdev_start_rx_irq(third));
    assert(routed == 1);
    netdev_t unknown = {};
    assert(netdev_select(&unknown) == -ENODEV && netdev_set_link(&unknown, true) == -ENODEV);
    assert(netdev_get_info(&unknown, &info) == -ENODEV && netdev_get_info(first, nullptr) == -EINVAL);
    for (unsigned i = 3; i < MAX_NETDEV_NUM; ++i)
    {
        r.desc = &devices[i]; r.pci = nullptr; r.rx_ops = nullptr;
        assert(netdev_register(&r));
    }
    int extra; r.desc = &extra; assert(!netdev_register(&r));
    assert(g_device_count == MAX_NETDEV_NUM);
    r.size = 0; assert(!netdev_register(&r));
    r.size = sizeof(r); r.version = 2; assert(!netdev_register(&r));
    return 0;
}
''')
            binary = work / "registry"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=gnu++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-I" + str(work), "-idirafter", str(ROOT / "include"), str(source), "-o", str(binary)],
                           check=True)
            # The production registry has static storage and performs no heap
            # allocation. LSan cannot inspect threads in the desktop sandbox.
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
