// SPDX-License-Identifier: Apache-2.0
#include "platform.h"

#include <acpi/battery.h>
#include <cpu/lock.h>
#include <proto.hpp>
#include <task/pcb.h>
#include <task/scheduler.h>
#include <uacpi/acpi.h>
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

namespace {
constexpr uint64_t POLL_INTERVAL_NS = 10000000000ULL;
constexpr uint64_t STALE_AFTER_NS   = 30000000000ULL;
constexpr uint64_t WORKER_TICK_NS   = 250000000ULL;
constexpr uint32_t UNKNOWN_VALUE    = 0xFFFFFFFFu;
constexpr unsigned MAX_BATTERIES   = 16;

enum WorkerState : uint32_t
{
    NotStarted,
    Running,
    Stopping,
    Stopped,
};

struct BatteryInformation
{
    uint32_t unit;
    uint32_t full;
    uint32_t voltage;
};

struct Sample
{
    AcpiBatterySnapshot snapshot;
    uint64_t            remaining, full;
    uint64_t            remaining_energy, full_energy;
    unsigned            slots;
    bool                failed, presence_unknown, energy_valid;
};

static spin_t              snapshot_lock = SPIN_INIT;
static AcpiBatterySnapshot cached;
static uint32_t            worker_state, dirty;

static bool integer(uacpi_namespace_node *scope, const uacpi_object_array &package, size_t index, uint32_t *value)
{
    uint64_t result = 0;
    if (index >= package.count) return false;
    uacpi_object *object = package.objects[index];
    uacpi_status status;
    if (uacpi_object_is_aml_namepath(object))
    {
        // Package elements may be deferred AML namepaths. Resolve them in
        // the evaluated method's scope, including relative parent prefixes.
        uacpi_namespace_node *target = nullptr;
        status = uacpi_object_resolve_as_aml_namepath(object, scope, &target);
        if (status == UACPI_STATUS_OK) status = uacpi_eval_simple_integer(target, nullptr, &result);
    }
    else
        status = uacpi_object_get_integer(object, &result);
    if (status != UACPI_STATUS_OK || result > UNKNOWN_VALUE) return false;
    *value = (uint32_t)result;
    return true;
}

static bool read_information(uacpi_namespace_node *node, bool extended, BatteryInformation *information)
{
    uacpi_object *object = nullptr;
    if (uacpi_eval_simple_package(node, extended ? "_BIX" : "_BIF", &object) != UACPI_STATUS_OK) return false;
    uacpi_object_array package{};
    uacpi_namespace_node *scope = nullptr;
    uint32_t           revision = 0;
    bool valid = uacpi_namespace_node_find(node, extended ? "_BIX" : "_BIF", &scope) == UACPI_STATUS_OK &&
                 uacpi_object_get_package(object, &package) == UACPI_STATUS_OK &&
                 package.count >= (extended ? 20u : 13u);
    uacpi_object_type type;
    if (valid) valid = uacpi_namespace_node_type(scope, &type) == UACPI_STATUS_OK;
    // A named Package is constructed in its parent's scope; a method's
    // returned inline Package is constructed inside the method's scope.
    if (valid && type != UACPI_OBJECT_METHOD) scope = uacpi_namespace_node_parent(scope);
    if (valid && extended) valid = integer(scope, package, 0, &revision) && revision <= 1;
    if (valid)
        valid = integer(scope, package, extended ? 1 : 0, &information->unit) &&
                integer(scope, package, extended ? 3 : 2, &information->full) &&
                integer(scope, package, extended ? 5 : 4, &information->voltage) && information->unit <= 1 &&
                information->full && information->full != UNKNOWN_VALUE;
    uacpi_object_unref(object);
    return valid;
}

static bool read_status(uacpi_namespace_node *node, uint32_t *state, uint32_t *remaining)
{
    uacpi_object *object = nullptr;
    if (uacpi_eval_simple_package(node, "_BST", &object) != UACPI_STATUS_OK) return false;
    uacpi_object_array package{};
    uacpi_namespace_node *scope = nullptr;
    bool valid = uacpi_namespace_node_find(node, "_BST", &scope) == UACPI_STATUS_OK &&
                 uacpi_object_get_package(object, &package) == UACPI_STATUS_OK && package.count >= 4;
    uacpi_object_type type;
    if (valid) valid = uacpi_namespace_node_type(scope, &type) == UACPI_STATUS_OK;
    if (valid && type != UACPI_OBJECT_METHOD) scope = uacpi_namespace_node_parent(scope);
    valid = valid &&
                 integer(scope, package, 0, state) && !(*state & ~7u) && (*state & 3u) != 3 &&
                 integer(scope, package, 2, remaining) && *remaining != UNKNOWN_VALUE;
    uacpi_object_unref(object);
    return valid;
}

static bool add_energy(Sample *sample, const BatteryInformation &information, uint32_t remaining)
{
    // mWh * 1000 and mAh * mV both produce uWh. Products of two known
    // ACPI DWORD values fit in uint64_t; check the multi-battery sums too.
    if (information.unit && (!information.voltage || information.voltage == UNKNOWN_VALUE)) return false;
    uint64_t multiplier = information.unit ? information.voltage : 1000;
    uint64_t full       = (uint64_t)information.full * multiplier;
    uint64_t left       = (uint64_t)remaining * multiplier;
    if (full > ~uint64_t(0) - sample->full_energy || left > ~uint64_t(0) - sample->remaining_energy) return false;
    sample->full_energy += full;
    sample->remaining_energy += left;
    return true;
}

static uacpi_iteration_decision sample_device(void *context, uacpi_namespace_node *node, uacpi_u32)
{
    auto *sample = (Sample *)context;
    if (__atomic_load_n(&worker_state, __ATOMIC_ACQUIRE) != Running) return UACPI_ITERATION_DECISION_BREAK;
    static const char *const identifiers[] = {"PNP0C0A", nullptr};
    if (!uacpi_device_matches_pnp_id(node, identifiers)) return UACPI_ITERATION_DECISION_CONTINUE;
    if (++sample->slots > MAX_BATTERIES)
    {
        sample->failed = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    uint32_t state = 0;
    if (uacpi_eval_sta(node, &state) != UACPI_STATUS_OK)
    {
        sample->failed = sample->presence_unknown = true;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    if (!(state & ACPI_STA_RESULT_DEVICE_PRESENT) || !(state & ACPI_STA_RESULT_DEVICE_BATTERY_PRESENT))
        return UACPI_ITERATION_DECISION_CONTINUE;
    sample->snapshot.present = true;
    ++sample->snapshot.battery_count;
    BatteryInformation information{};
    uint32_t           remaining = 0;
    if ((!read_information(node, true, &information) && !read_information(node, false, &information)) ||
        !read_status(node, &state, &remaining))
    {
        sample->failed = true;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    if (remaining > information.full) remaining = information.full;
    sample->snapshot.charging |= (state & 2) != 0;
    sample->snapshot.discharging |= (state & 1) != 0;
    sample->remaining = remaining;
    sample->full      = information.full;
    if (!add_energy(sample, information, remaining)) sample->energy_valid = false;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static uint32_t percentage(uint64_t remaining, uint64_t full)
{
    // Compare against ceil(full * percent / 100), without overflowing even
    // when firmware supplies capacities near the DWORD limits.
    uint32_t low = 0, high = 100;
    while (low < high)
    {
        uint32_t middle    = (low + high + 1) / 2;
        uint64_t threshold = (full / 100) * middle + ((full % 100) * middle + 99) / 100;
        if (remaining >= threshold)
            low = middle;
        else
            high = middle - 1;
    }
    return low;
}

static void sample_batteries()
{
    Sample sample{};
    sample.energy_valid = true;
    uacpi_status status = uacpi_namespace_for_each_child(uacpi_namespace_root(), sample_device, nullptr,
                                                        UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY, &sample);
    sample.snapshot.available  = status == UACPI_STATUS_OK;
    sample.snapshot.updated_ns = nanoTime();
    sample.snapshot.valid = sample.snapshot.available && !sample.failed && sample.snapshot.present &&
                            (sample.snapshot.battery_count == 1 || sample.energy_valid);
    if (sample.snapshot.valid)
        sample.snapshot.percent = sample.snapshot.battery_count == 1
                                      ? percentage(sample.remaining, sample.full)
                                      : percentage(sample.remaining_energy, sample.full_energy);
    spin_lock(&snapshot_lock);
    // An unreadable _STA is unknown, not proof that a previously present
    // battery was removed. No namespace-node pointers escape the traversal.
    if ((!sample.snapshot.available || sample.presence_unknown) && cached.present) sample.snapshot.present = true;
    bool changed = cached.available != sample.snapshot.available || cached.present != sample.snapshot.present ||
                   cached.valid != sample.snapshot.valid || cached.percent != sample.snapshot.percent ||
                   cached.battery_count != sample.snapshot.battery_count ||
                   cached.charging != sample.snapshot.charging || cached.discharging != sample.snapshot.discharging;
    cached = sample.snapshot;
    spin_unlock(&snapshot_lock);
    if (changed)
        write_serial_fmt("ACPI battery: present=%u count=%u valid=%u percent=%u charging=%u discharging=%u\n",
                         sample.snapshot.present, sample.snapshot.battery_count, sample.snapshot.valid,
                         sample.snapshot.percent, sample.snapshot.charging, sample.snapshot.discharging);
}

static uacpi_status notify(uacpi_handle, uacpi_namespace_node *, uacpi_u64 value)
{
    // Notifications run on the ACPI work queue. Only request a resample here;
    // executing AML here could wait for that same queue and deadlock.
    if (value == 0x80 || value == 0x81) __atomic_store_n(&dirty, 1, __ATOMIC_RELEASE);
    return UACPI_STATUS_OK;
}

static void worker(void *)
{
    bool have_handler = uacpi_install_notify_handler(uacpi_namespace_root(), notify, nullptr) == UACPI_STATUS_OK;
    uint64_t last = 0;
    bool first = true;
    while (__atomic_load_n(&worker_state, __ATOMIC_ACQUIRE) == Running)
    {
        uint64_t now = nanoTime();
        bool requested = __atomic_exchange_n(&dirty, 0, __ATOMIC_ACQ_REL) != 0;
        if (first || requested || now < last || now - last >= POLL_INTERVAL_NS)
        {
            sample_batteries();
            first = false;
            last  = nanoTime();
        }
        scheduler_sleep_ns(WORKER_TICK_NS);
    }
    if (have_handler) uacpi_uninstall_notify_handler(uacpi_namespace_root(), notify);
    __atomic_store_n(&worker_state, Stopped, __ATOMIC_RELEASE);
}
} // namespace

void acpi_battery_start()
{
    uint32_t expected = NotStarted;
    if (!__atomic_compare_exchange_n(&worker_state, &expected, Running, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    if ((int64_t)create_kernel_thread((void *)worker, nullptr, (char *)"acpi-battery", nullptr) < 0)
    {
        __atomic_store_n(&worker_state, Stopped, __ATOMIC_RELEASE);
        write_serial_string("ACPI battery: worker creation failed.\n");
    }
}

bool acpi_battery_stop()
{
    uint32_t expected = Running;
    __atomic_compare_exchange_n(&worker_state, &expected, Stopping, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    uint64_t start = nanoTime();
    while (__atomic_load_n(&worker_state, __ATOMIC_ACQUIRE) == Stopping)
    {
        uint64_t now = nanoTime();
        if (now < start || now - start >= POLL_INTERVAL_NS) return false;
        scheduler_sleep_ns(1000000);
    }
    return true;
}

void acpi_battery_get_snapshot(AcpiBatterySnapshot *snapshot)
{
    if (!snapshot) return;
    spin_lock(&snapshot_lock);
    *snapshot = cached;
    spin_unlock(&snapshot_lock);
    uint64_t now = nanoTime();
    if (now < snapshot->updated_ns || now - snapshot->updated_ns >= STALE_AFTER_NS || acpi_host_firmware_failed())
        snapshot->valid = false;
}

size_t acpi_battery_format_status(char *buffer, size_t capacity)
{
    if (!buffer || !capacity) return 0;
    AcpiBatterySnapshot snapshot{};
    acpi_battery_get_snapshot(&snapshot);
    const char *state = !snapshot.available ? "unavailable" : !snapshot.present ? "absent" :
                        snapshot.valid ? "ready" : "unknown";
    int size = snprintf(buffer, capacity,
                        "version=1\nstate=%s\npresent=%u\nvalid=%u\ncapacity_percent=%d\ncharging=%u\n"
                        "discharging=%u\nbattery_count=%u\nupdated_ns=%llu\n",
                        state, snapshot.present, snapshot.valid, snapshot.valid ? (int)snapshot.percent : -1,
                        snapshot.charging, snapshot.discharging, snapshot.battery_count,
                        (unsigned long long)snapshot.updated_ns);
    return size < 0 ? 0 : (size_t)size < capacity ? (size_t)size : capacity - 1;
}
