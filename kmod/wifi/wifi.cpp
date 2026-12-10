// SPDX-License-Identifier: Apache-2.0
#include "control.h"
#include "station8260.h"
#include "station_rx.h"

extern "C"
{
#include <device.h>
#include <fs/vfs/vfs.h>
#include <pci/pci.h>
#include <proto.hpp>
#include <task/pcb.h>
#include <task/scheduler.h>
}
#include <cpu/lock.h>
#include <errno.h>
#include <net/netdev_state.h>
#include <net/xnet_wifi_provider.h>
#include <rng.h>

namespace wifi
{
namespace
{
constexpr uint32_t WIFI_PCI_CLASS = 0x028000;
constexpr uint32_t PCI_SUBSYSTEM_IDS = 0x2c;
constexpr uint32_t PCI_STATUS_CAPABILITIES = 1U << 20;
constexpr uint32_t PCI_CAP_PM = 0x01;
constexpr uint32_t PCI_CAP_EXPRESS = 0x10;
constexpr uint32_t PCI_CAP_MSIX = 0x11;
constexpr uint32_t PCI_EXT_CAP_AER = 0x0001;
constexpr uint32_t PCI_RETRY_TIMEOUT_DWORD = 0x40;
constexpr uint32_t PCI_RETRY_TIMEOUT_MASK = 0xff00;
constexpr uint32_t BAR_BYTES = 0x2000;
constexpr uint64_t MMIO_FLAGS = PTE_PRESENT | PTE_WRITEABLE | PTE_NO_EXECUTE | (1ULL << 3) | (1ULL << 4);
constexpr char FIRMWARE_ROOT[] = "/system/firmware/iwlwifi/";
constexpr unsigned CONTROL_LOCK_RETRIES = 4096;

struct Port
{
    spin_t lock;
    FrameQueue<ETHERNET_MAX> rx;
    StationEthernetTxQueue tx;
    netdev_t *netdev;
    bool online;
};

struct Profile
{
    uint8_t ssid[32];
    size_t ssid_bytes;
    uint8_t pmk[WPA2_PMK_BYTES];
    ~Profile()
    {
        erase_secret(pmk, sizeof(pmk));
        erase_secret(ssid, sizeof(ssid));
    }

    void clear()
    {
        erase_secret(pmk, sizeof(pmk));
        erase_secret(ssid, sizeof(ssid));
        ssid_bytes = 0;
    }
};

struct Device
{
    pci_device_t *pci;
    const Model *model;
    volatile uint32_t *mmio;
    PciBridgePath bridge_path;
    Port *port;
    bool scan_published;
};

Device device;

// The control API manages the primary supported adapter. Only its worker
// touches firmware, DMA and station state. Other tasks can only copy a
// snapshot or publish a single bounded command.
spin_t control_lock = SPIN_INIT;
XNetWifiStatus status;
uint32_t pending;
XNetWifiConnectDesc pending_connect;
bool worker_available, recovering;
bool manual_control;
uint64_t control_lock_contentions;

// Syscall callbacks must not spin forever behind a wedged driver worker. The
// regular worker paths retain the normal lock; user-triggered callbacks use a
// bounded acquisition and let the UI retry if publication is currently busy.
bool try_control_lock()
{
    for (unsigned attempt = 0; attempt < CONTROL_LOCK_RETRIES; ++attempt)
    {
        long flags;
        __asm__ volatile("pushfq\n\tpop %0" : "=r"(flags) : : "memory");
        __asm__ volatile("cli" ::: "memory");
        unsigned char busy;
        __asm__ volatile("lock btsq $0, %1\n\tsetc %0" : "=q"(busy), "+m"(control_lock.lock) : : "memory", "cc");
        if (!busy)
        {
            __asm__ volatile("mfence" ::: "memory");
            control_lock.rflags = flags;
            return true;
        }
        __asm__ volatile("push %0\n\tpopfq" : : "r"(flags) : "memory");
        __asm__ volatile("pause" ::: "memory");
    }

    return false;
}

void report_control_lock_contention(const char *operation)
{
    uint64_t count = __atomic_add_fetch(&control_lock_contentions, 1, __ATOMIC_RELAXED);
    if (count <= 8 || !(count & (count - 1)))
        write_serial_fmt("wifi: %s callback deferred: control lock busy retries=%u total=%llu\n", operation,
                         CONTROL_LOCK_RETRIES, static_cast<unsigned long long>(count));
}

void publish_profile_status(const Profile &profile);

void set_profile_error(uint32_t error)
{
    spin_lock(&control_lock);
    status.profile_error = error;
    spin_unlock(&control_lock);
}

void publish_profile_status(const Profile &profile)
{
    spin_lock(&control_lock);
    status.autoconnect_ssid_bytes = profile.ssid_bytes;
    __builtin_memset(status.autoconnect_ssid, 0, sizeof(status.autoconnect_ssid));
    if (profile.ssid_bytes)
        __builtin_memcpy(status.autoconnect_ssid, profile.ssid, profile.ssid_bytes);
    spin_unlock(&control_lock);
}

bool command_pending()
{
    return __atomic_load_n(&pending, __ATOMIC_ACQUIRE) != static_cast<uint32_t>(Action::None);
}

void set_pending(Action action)
{
    __atomic_store_n(&pending, static_cast<uint32_t>(action), __ATOMIC_RELEASE);
}

void set_state(uint32_t state, uint32_t error = 0, const XNetWifiAccessPoint *target = nullptr)
{
    spin_lock(&control_lock);
    if (!command_pending())
    {
        status.state = state;
        status.error = error;
        if (target) status.target = *target;
        else if (state == XNET_WIFI_IDLE || state == XNET_WIFI_FAILED || state == XNET_WIFI_SCANNING)
            status.target = {};
    }
    spin_unlock(&control_lock);
}

int wifi_status(XNetWifiStatus *out)
{
    if (!try_control_lock())
    {
        report_control_lock_contention("status");
        return -EAGAIN;
    }
    *out = status;
    spin_unlock(&control_lock);
    return 0;
}

int submit(Action action, const XNetWifiConnectDesc *request = nullptr)
{
    int error = 0;
    if (!try_control_lock())
    {
        report_control_lock_contention(action == Action::Connect ? "connect" :
                                       action == Action::Scan ? "scan" : "disconnect");
        return -EAGAIN;
    }
    auto state = status.state;
    XNetWifiAccessPoint target = {};
    if (state == XNET_WIFI_UNSUPPORTED) error = -EOPNOTSUPP;
    else if (!worker_available) error = -ENODEV;
    else if (recovering || state == XNET_WIFI_DISCONNECTING) error = -EBUSY;
    else if (action == Action::Disconnect)
    {
        if (state != XNET_WIFI_CONNECTED && state != XNET_WIFI_CONNECTING) error = -ENOTCONN;
    }
    else if (command_pending() || state == XNET_WIFI_CONNECTING || state == XNET_WIFI_SCANNING)
        error = -EBUSY;
    else if (action == Action::Scan && state == XNET_WIFI_CONNECTED) error = -EISCONN;
    else if (action == Action::Connect)
    {
        if (request->reserved & ~XNET_WIFI_CONNECT_PROFILE_MASK) error = -EINVAL;
        else error = select_target(status, *request, target);
    }

    if (!error)
    {
        manual_control = true;
        // Disconnect can supersede a connect that the worker has not consumed.
        erase_secret(&pending_connect, sizeof(pending_connect));
        if (action == Action::Connect)
        {
            pending_connect = *request;
            status.target = target;
            status.profile_error = XNET_WIFI_PROFILE_ERROR_NONE;
            // Profile persistence is completed by the worker, outside this
            // lock and before the device restarts for the new connection.
        }
        else status.target = {};
        status.error = 0;
        status.state = action == Action::Scan ? XNET_WIFI_SCANNING :
                       action == Action::Connect ? XNET_WIFI_CONNECTING : XNET_WIFI_DISCONNECTING;
        set_pending(action);
    }
    spin_unlock(&control_lock);
    return error;
}

Action take_command(XNetWifiConnectDesc &request, XNetWifiAccessPoint &target, bool &manual)
{
    spin_lock(&control_lock);
    manual = manual_control;
    auto action = static_cast<Action>(__atomic_load_n(&pending, __ATOMIC_RELAXED));
    if (action == Action::Connect)
    {
        request = pending_connect;
        target = status.target;
        erase_secret(&pending_connect, sizeof(pending_connect));
    }
    set_pending(Action::None);
    spin_unlock(&control_lock);
    return action;
}

int wifi_scan() { return submit(Action::Scan); }
int wifi_connect(const XNetWifiConnectDesc *request) { return submit(Action::Connect, request); }
int wifi_disconnect() { return submit(Action::Disconnect); }

struct ScanReport
{
    size_t size;
    char text[64 + 64 * 192];
};

// devfs registrations live until shutdown. Once published, the report is
// immutable and remains readable after the firmware stops.
const ScanReport *reports[256];

size_t read_scan_report(int id, uint8_t *buffer, size_t size, size_t offset)
{
    if (id < 0 || unsigned(id) >= sizeof(reports) / sizeof(reports[0])) return VFS_STATUS_FAILED;
    auto *report = __atomic_load_n(&reports[id], __ATOMIC_ACQUIRE);
    if (!report) return VFS_STATUS_FAILED;
    if (offset >= report->size) return 0;
    if (size > report->size - offset) size = report->size - offset;
    if (size) __builtin_memcpy(buffer, report->text + offset, size);
    return size;
}

size_t write_scan_report(int, uint8_t *, size_t, size_t)
{
    return VFS_STATUS_FAILED;
}

void publish_scan_report(Device &device, const ScanResults8260 &scan)
{
    if (device.scan_published) return;
    auto *report = static_cast<ScanReport *>(malloc(sizeof(ScanReport)));
    if (!report) return;
    int prefix = snprintf(report->text, sizeof(report->text), "%s passive scan: %u access points\n",
                          device.model->name, scan.count);
    size_t used = prefix > 0 && size_t(prefix) < sizeof(report->text) ? size_t(prefix) : 0;
    for (unsigned i = 0; used && i < scan.count; ++i)
    {
        const auto &point = scan.points[i];
        // SSIDs are arbitrary octets and can contain terminal control bytes.
        char ssid[4 * sizeof(point.ssid) + 1];
        constexpr char hex[] = "0123456789abcdef";
        unsigned pos = 0;
        for (unsigned j = 0; j < point.ssid_bytes; ++j)
        {
            unsigned byte = point.ssid[j];
            if (byte >= 32 && byte <= 126 && byte != '\\' && byte != '"') ssid[pos++] = char(byte);
            else
            {
                ssid[pos++] = '\\';
                ssid[pos++] = 'x';
                ssid[pos++] = hex[byte >> 4];
                ssid[pos++] = hex[byte & 15];
            }
        }
        ssid[pos] = '\0';
        const auto *mac = point.bssid;
        int added = snprintf(report->text + used, sizeof(report->text) - used,
                             "%02x:%02x:%02x:%02x:%02x:%02x ch %u %d dBm %s \"%s\"\n",
                             unsigned(mac[0]), unsigned(mac[1]), unsigned(mac[2]), unsigned(mac[3]),
                             unsigned(mac[4]), unsigned(mac[5]), unsigned(point.channel), int(point.rssi_dbm),
                             point.rsn_bytes ? "RSN" : ((point.capabilities & 0x10) ? "privacy" : "open"), ssid);
        if (added < 0 || size_t(added) >= sizeof(report->text) - used) break;
        used += size_t(added);
    }
    if (!used)
    {
        free(report);
        return;
    }
    report->size = used;

    device_t endpoint = {};
    endpoint.type = DEVICE_STREAM;
    endpoint.flag = 1;
    endpoint.read = read_scan_report;
    endpoint.write = write_scan_report;
    snprintf(endpoint.drive_name, sizeof(endpoint.drive_name), "wifi0");
    int id = regist_device(nullptr, endpoint);
    if (id < 0)
    {
        free(report);
        write_serial_fmt("wifi: %s: could not register scan report\n", device.model->name);
        return;
    }
    __atomic_store_n(&reports[id], report, __ATOMIC_RELEASE);
    device.scan_published = true;
    write_serial_fmt("wifi: %s: passive scan found %u access points; see /dev/%s\n",
                     device.model->name, scan.count, endpoint.drive_name);
}

uint32_t config_read(const pci_device_t &pci, uint32_t reg)
{
    return pci.op->read(pci.bus, pci.slot, pci.func, pci.segment, reg);
}

void config_write(const pci_device_t &pci, uint32_t reg, uint32_t value)
{
    pci.op->write(pci.bus, pci.slot, pci.func, pci.segment, reg, value);
}

uint32_t read_pci_function(const pci_device_t &pci, PciLocation loc, uint32_t reg)
{
    return pci.op->read(loc.bus, loc.slot, loc.function, pci.segment, reg);
}

uint32_t path_config_read(void *context, PciLocation loc, uint32_t reg)
{
    return read_pci_function(*static_cast<const pci_device_t *>(context), loc, reg);
}

void path_config_write(void *context, PciLocation loc, uint32_t reg, uint32_t value)
{
    const auto &pci = *static_cast<const pci_device_t *>(context);
    pci.op->write(loc.bus, loc.slot, loc.function, pci.segment, reg, value);
}

void log_pcie_function(const pci_device_t &pci, PciLocation loc, const char *phase, const char *role)
{
    const auto read = [&](uint32_t reg) { return read_pci_function(pci, loc, reg); };
    const uint32_t command = read(PCI_CONF_COMMAND);
    uint32_t express = 0, aer = 0;
    if (command != 0xffffffffU && (command & PCI_STATUS_CAPABILITIES))
    {
        uint64_t seen = 0;
        for (uint32_t pos = read(PCI_CAPABILITY_LIST) & 0xfc; pos >= 0x40;)
        {
            const uint64_t bit = 1ULL << (pos / 4);
            if (seen & bit) break;
            seen |= bit;
            const auto cap = read(pos);
            if (cap == 0xffffffffU) break;
            if ((cap & 0xffU) == PCI_CAP_EXPRESS && pos <= 0xec)
            {
                express = pos;
                break;
            }
            pos = (cap >> 8) & 0xfc;
        }
    }
    // Only ECAM enumeration records the endpoint's capability pointer in the
    // kernel device descriptor. The legacy config accessor aliases offsets > 255.
    if (express && pci.capability_point >= 0x40)
    {
        for (uint32_t pos = 0x100; pos <= 0xffc;)
        {
            const auto cap = read(pos);
            if (cap == 0xffffffffU || !(cap & 0xf0000U)) break;
            if ((cap & 0xffffU) == PCI_EXT_CAP_AER && pos <= 0xfc8)
            {
                aer = pos;
                break;
            }
            const auto next = cap >> 20;
            if (next <= pos || (next & 3)) break;
            pos = next;
        }
    }

    write_serial_fmt("wifi: PCIe %s %s %04x:%02x:%02x.%u command/status=%08x express=%03x AER=%03x\n",
                     phase, role, unsigned(pci.segment), unsigned(loc.bus), unsigned(loc.slot),
                     unsigned(loc.function), command, express, aer);
    if (((read(0x0c) >> 16) & 0x7f) == 1)
        write_serial_fmt("wifi: PCIe %s bridge bus numbers=%08x I/O window/secondary status=%08x\n",
                         phase, read(0x18), read(0x1c));
    if (express)
        write_serial_fmt("wifi: PCIe %s %s device control/status=%08x link control/status=%08x\n",
                         phase, role, read(express + 8), read(express + 0x10));
    if (aer)
    {
        const auto uncorrectable = read(aer + 4);
        write_serial_fmt("wifi: PCIe %s %s AER uncorrectable=%08x mask=%08x correctable=%08x control=%08x\n",
                         phase, role, uncorrectable, read(aer + 8), read(aer + 0x10), read(aer + 0x18));
        if (uncorrectable && uncorrectable != 0xffffffffU)
            write_serial_fmt("wifi: PCIe %s %s AER header=%08x %08x %08x %08x\n", phase, role,
                             read(aer + 0x1c), read(aer + 0x20), read(aer + 0x24), read(aer + 0x28));
        if (((read(express) >> 20) & 0xfU) == 4) // Root Port has AER Root Error registers.
            write_serial_fmt("wifi: PCIe %s root AER status=%08x source=%08x\n", phase, read(aer + 0x30),
                             read(aer + 0x34));
    }
}

void log_pcie_path(const Device &device, const char *phase)
{
    const auto &pci = *device.pci;
    log_pcie_function(pci, {pci.bus, pci.slot, pci.func}, phase, "adapter");
    for (unsigned i = 0; i < device.bridge_path.count; ++i)
        log_pcie_function(pci, device.bridge_path.hops[i], phase, "bridge");
}

const char *image_name(ImageType image)
{
    return image == ImageType::Init ? "INIT" : image == ImageType::Runtime ? "runtime" : "WoWLAN";
}

void log_boot_progress(void *, const BootProgress8260 &progress)
{
    const char *image = image_name(progress.image);
    switch (progress.stage)
    {
    case BootStage8260::Revision:
        write_serial_fmt("wifi: %s silicon: CSR_HW_REV=%08x AUX_MISC=%08x MAC step=%u dash=0 HW_IF_CONFIG=%08x\n",
                         image, progress.revision, progress.aux_misc, progress.mac_step, progress.interface_config);
        break;
    case BootStage8260::Transfer:
        write_serial_fmt("wifi: %s firmware CPU%u section=%u destination=%08x bytes=%u\n",
                         image, progress.cpu, progress.section, progress.destination, progress.bytes);
        break;
    case BootStage8260::Ready:
        write_serial_fmt("wifi: %s ALIVE received\n", image);
        break;
    default:
        break;
    }
}

void log_attempt_failure(const Device &device, Boot8260 &boot)
{
    const auto &progress = boot.progress();
    const auto regs = boot.registers();
    const auto &command = boot.last_command();
    write_serial_fmt("wifi: %s stage=%s CPU=%u section=%u last DMA destination=%08x bytes=%u\n",
                     image_name(progress.image), boot_stage_string(progress.stage), progress.cpu, progress.section,
                     progress.destination, progress.bytes);
    if (command.id)
        write_serial_fmt("wifi: last command=%06x sequence=%04x reply=%u reply_id=%04x reply_bytes=%u\n",
                         command.id, unsigned(command.sequence), unsigned(command.replied), unsigned(command.reply_id),
                         command.reply_bytes);
    write_serial_fmt("wifi: CSR_INT=%08x CSR_INT_MASK=%08x FH_INT=%08x GP_CNTRL=%08x RESET=%08x LOAD_STATUS=%08x\n",
                     regs.csr_int, regs.csr_mask, regs.fh_int, regs.gp_control, regs.reset, regs.firmware_load);
    write_serial_fmt("wifi: SECBOOT CPU1=%08x CPU2=%08x access=%s service DMA config=%08x status=%08x\n",
                     regs.cpu1, regs.cpu2, hardware_error_string(regs.peripheral_error), regs.service_config,
                     regs.service_status);
    write_serial_fmt("wifi: FH TX error=%08x status=%08x service destination=%08x source=%08x control=%08x\n",
                     regs.fh_tx_error, regs.fh_tx_status, regs.service_address, regs.service_source,
                     regs.service_control);
    write_serial_fmt("wifi: RX read=%08x write=%08x closed=%u finished=%u cursor=%u ALIVE bytes=%u status=%04x\n",
                     regs.rx_read, regs.rx_write, regs.rx_closed, regs.rx_finished, regs.rx_cursor, regs.alive_bytes,
                     unsigned(regs.alive_status));
    write_serial_fmt("wifi: DMA buffers firmware=%llx RX ring=%llx RX status=%llx\n",
                     (unsigned long long)regs.firmware_dma, (unsigned long long)regs.rx_ring_dma,
                     (unsigned long long)regs.rx_status_dma);
    log_pcie_path(device, "failure");
}

uint32_t read_register(void *context, uint32_t reg)
{
    return static_cast<Device *>(context)->mmio[reg / sizeof(uint32_t)];
}

void write_register(void *context, uint32_t reg, uint32_t value)
{
    static_cast<Device *>(context)->mmio[reg / sizeof(uint32_t)] = value;
}

uint64_t now_us(void *)
{
    return bootNanoTime() / 1000;
}

void delay_us(void *, uint32_t us)
{
    uint64_t duration = uint64_t(us) * 1000;
    if (us >= 1000)
    {
        scheduler_sleep_ns(duration);
        return;
    }
    uint64_t start = bootNanoTime();
    while (bootNanoTime() - start < duration) __asm__ volatile("pause");
}

bool allocate_dma(void *, size_t bytes, size_t alignment, uint64_t max_address, DmaBuffer *out)
{
    if (!bytes || !alignment || alignment > PAGE_SIZE || (alignment & (alignment - 1))) return false;
    const size_t pages = (bytes - 1) / PAGE_SIZE + 1;
    uint64_t address = alloc_frames_dma32(pages);
    if (!address) return false;
    if (address > max_address || bytes - 1 > max_address - address)
    {
        free_frames(address, pages);
        return false;
    }
    *out = {phys_to_virt(address), address, bytes};
    return true;
}

void release_dma(void *, DmaBuffer *buffer)
{
    free_frames(buffer->physical, (buffer->bytes - 1) / PAGE_SIZE + 1);
}

// The worker polls CSR status during bootstrap. Disable delivery at the PCI
// function and hold off bus mastering until the device is ready for DMA.
bool prepare_pci(Device &device)
{
    const auto &pci = *device.pci;
    const auto &bar = pci.bars[0];
    if (!bar.mmio || !bar.address || (bar.address & (PAGE_SIZE - 1)) || bar.size < BAR_BYTES ||
        bar.address > PTE_ADDR_MASK - BAR_BYTES)
        return false;

    auto *base = driver_phys_to_virt(bar.address);
    uint64_t address = reinterpret_cast<uint64_t>(base);
    if (address < 0xffff800000000000ULL || address > ~uint64_t(0) - BAR_BYTES) return false;

    uint32_t status = config_read(pci, PCI_CONF_COMMAND);
    if (status == 0xffffffffU) return false;
    // Write only the low command word. The upper 16 bits contain W1C status.
    uint16_t command = (status & 0xffffU) | PCI_COMMAND_MEMORY | PCI_RCMD_DISABLE_INTR;
    command &= ~PCI_COMMAND_MASTER;
    config_write(pci, PCI_CONF_COMMAND, command);

    bool express = false;
    if (status & PCI_STATUS_CAPABILITIES)
    {
        uint32_t pos = config_read(pci, PCI_CAPABILITY_LIST) & 0xfc;
        uint64_t visited = 0;
        while (pos >= 0x40)
        {
            const uint64_t bit = 1ULL << (pos / sizeof(uint32_t));
            if (visited & bit) return false;
            visited |= bit;
            uint32_t capability = config_read(pci, pos);
            if (capability == 0xffffffffU) return false;
            switch (capability & 0xff)
            {
            case PCI_CAP_PM:
            {
                if (pos > 0xf8) return false;
                const uint32_t pmcsr = config_read(pci, pos + 4);
                if (pmcsr == 0xffffffffU) return false;
                if (pmcsr & 3)
                {
                    config_write(pci, pos + 4, pmcsr & ~0x8003U);
                    delay_us(nullptr, 10000);
                    if (config_read(pci, pos + 4) & 3) return false;
                }
                write_serial_fmt("wifi: PCI PMCSR=%04x\n", config_read(pci, pos + 4) & 0xffffU);
                break;
            }
            case PCI_CAP_ID_MSI:
                config_write(pci, pos, capability & ~(1U << 16));
                if (config_read(pci, pos) & (1U << 16)) return false;
                break;
            case PCI_CAP_MSIX:
                config_write(pci, pos, capability & ~(1U << 31));
                if (config_read(pci, pos) & (1U << 31)) return false;
                break;
            case PCI_CAP_EXPRESS:
                express = pos <= 0xec;
                break;
            }
            pos = (capability >> 8) & 0xfc;
        }
    }

    if (!express) return false;
    const PciConfigIo config = {device.pci, path_config_read, path_config_write};
    if (!find_pci_bridge_path(config, pci.bus, device.bridge_path))
    {
        write_serial_fmt("wifi: could not resolve PCIe bridge path to bus %02x\n", unsigned(pci.bus));
        return false;
    }
    for (unsigned i = 0; i < device.bridge_path.count; ++i)
    {
        const auto bridge = device.bridge_path.hops[i];
        uint32_t before = 0, after = 0;
        const bool enabled = enable_pci_bridge_master(config, bridge, before, after);
        write_serial_fmt("wifi: PCIe bridge %04x:%02x:%02x.%u bus master command/status %08x -> %08x\n",
                         unsigned(pci.segment), unsigned(bridge.bus), unsigned(bridge.slot),
                         unsigned(bridge.function), before, after);
        if (!enabled) return false;
    }

    // The 8260's PCI retry timer can interfere with host C3. Both reference
    // drivers disable byte 0x41 before submitting any device traffic.
    const uint32_t retry = config_read(pci, PCI_RETRY_TIMEOUT_DWORD);
    if (retry == 0xffffffffU) return false;
    if (retry & PCI_RETRY_TIMEOUT_MASK) config_write(pci, PCI_RETRY_TIMEOUT_DWORD, retry & ~PCI_RETRY_TIMEOUT_MASK);
    const auto retry_after = config_read(pci, PCI_RETRY_TIMEOUT_DWORD);
    write_serial_fmt("wifi: PCI retry timeout %02x -> %02x\n", (retry >> 8) & 0xff, (retry_after >> 8) & 0xff);
    if (retry_after == 0xffffffffU) return false;

    page_map_range(get_current_directory(), address, bar.address, BAR_BYTES, MMIO_FLAGS);
    device.mmio = static_cast<volatile uint32_t *>(base);
    constexpr uint16_t enable = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | PCI_RCMD_DISABLE_INTR;
    config_write(pci, PCI_CONF_COMMAND, command | enable);
    status = config_read(pci, PCI_CONF_COMMAND);
    if (status != 0xffffffffU && (status & enable) == enable)
    {
        write_serial_fmt("wifi: PCI command/status=%08x BAR0=%llx size=%llx\n", status,
                         (unsigned long long)bar.address, (unsigned long long)bar.size);
        log_pcie_path(device, "before firmware");
        return true;
    }
    if (status != 0xffffffffU) config_write(pci, PCI_CONF_COMMAND, command);
    return false;
}

uint8_t *read_firmware(const Model &model, FirmwareView &view)
{
    char path[96];
    if (strlen(FIRMWARE_ROOT) + strlen(model.firmware) >= sizeof(path)) return nullptr;
    strcpy(path, FIRMWARE_ROOT);
    strcat(path, model.firmware);
    auto node = vfs_open(path);
    if (!node)
    {
        write_serial_fmt("wifi: %s: firmware file missing: %s\n", model.name, path);
        return nullptr;
    }

    size_t bytes = node->size;
    auto *buffer = bytes && bytes <= MAX_FIRMWARE_BYTES ? static_cast<uint8_t *>(malloc(bytes)) : nullptr;
    const bool read_ok = buffer && vfs_read(node, buffer, 0, bytes) == bytes;
    vfs_close(node);
    if (read_ok)
    {
        auto error = parse_firmware(buffer, bytes, model, &view);
        if (error == FirmwareError::None)
        {
            write_serial_fmt("wifi: firmware=%s version=%08x build=%08x bytes=%zu CPUs=%u PHY=%08x\n",
                             model.firmware, view.version, view.build, bytes, view.cpus, view.phy_config);
            return buffer;
        }
        write_serial_fmt("wifi: %s: invalid firmware: %s\n", model.name, firmware_error_string(error));
    }
    else write_serial_fmt("wifi: %s: could not read %s (%zu bytes)\n", model.name, path, bytes);
    if (buffer) free(buffer);
    return nullptr;
}

bool configure_profile(Profile &profile, const uint8_t *ssid, size_t ssid_bytes, const uint8_t *psk, size_t psk_bytes)
{
    if (!ssid || !ssid_bytes || ssid_bytes > sizeof(profile.ssid) || psk_bytes < 8 || psk_bytes > 64) return false;
    if (psk_bytes == 64)
    {
        for (unsigned i = 0; i < WPA2_PMK_BYTES; ++i)
        {
            int high = hex_digit(psk[2 * i]), low = hex_digit(psk[2 * i + 1]);
            if (high < 0 || low < 0) return false;
            profile.pmk[i] = uint8_t((high << 4) | low);
        }
    }
    else if (!derive_pmk(psk, psk_bytes, ssid, ssid_bytes, profile.pmk)) return false;
    __builtin_memcpy(profile.ssid, ssid, ssid_bytes);
    profile.ssid_bytes = ssid_bytes;
    return true;
}

bool parse_profile(const uint8_t *data, size_t bytes, Profile &profile)
{
    const uint8_t *ssid = nullptr, *psk = nullptr;
    size_t ssid_bytes = 0, psk_bytes = 0;
    for (size_t start = 0; start < bytes;)
    {
        size_t end = start;
        while (end < bytes && data[end] != '\n')
        {
            if (!data[end]) return false;
            ++end;
        }
        size_t length = end - start;
        if (length && data[start + length - 1] == '\r') --length;
        if (length > 5 && __builtin_memcmp(data + start, "ssid=", 5) == 0 && !ssid)
        {
            ssid = data + start + 5;
            ssid_bytes = length - 5;
        }
        else if (length > 4 && __builtin_memcmp(data + start, "psk=", 4) == 0 && !psk)
        {
            psk = data + start + 4;
            psk_bytes = length - 4;
        }
        else if (length) return false;
        start = end + 1;
    }
    return psk && configure_profile(profile, ssid, ssid_bytes, psk, psk_bytes);
}

void load_profile(Profile &profile)
{
    uint8_t buffer[128] = {};
    const int bytes = xnet_wifi_profile_read(buffer, sizeof(buffer));
    if (bytes < 0 || (bytes > 0 && !parse_profile(buffer, size_t(bytes), profile)))
    {
        profile.clear();
        write_serial_fmt("wifi: automatic connection profile unavailable (%d)\n", bytes < 0 ? bytes : -EBADMSG);
    }
    erase_secret(buffer, sizeof(buffer));
}

XNetWifiAccessPoint describe_point(const Nvm8260 &nvm, const AccessPoint8260 &ap)
{
    XNetWifiAccessPoint point = {};
    __builtin_memcpy(point.bssid, ap.bssid, sizeof(point.bssid));
    __builtin_memcpy(point.ssid, ap.ssid, ap.ssid_bytes);
    point.ssid_bytes = ap.ssid_bytes;
    point.channel = ap.channel;
    point.rssi_dbm = ap.rssi_dbm;
    point.security = !(ap.capabilities & 0x10) ? XNET_WIFI_OPEN :
                     supports_wpa2(ap.rsn, ap.rsn_bytes) ? XNET_WIFI_WPA2_PERSONAL : XNET_WIFI_PROTECTED;
    point.connectable = point.security == XNET_WIFI_WPA2_PERSONAL && ap.ssid_bytes &&
                        ap.dtim_period && ap.rates && !ap.unsupported_basic_rate && can_associate8260(nvm, ap.channel);
    return point;
}

void publish_scan(const Nvm8260 &nvm, const ScanResults8260 &scan)
{
    XNetWifiAccessPoint sorted[XNET_WIFI_MAX_APS];
    for (unsigned i = 0; i < scan.count; ++i)
    {
        auto point = describe_point(nvm, scan.points[i]);
        unsigned j = i;
        while (j && (point.connectable > sorted[j - 1].connectable ||
                     (point.connectable == sorted[j - 1].connectable && point.rssi_dbm > sorted[j - 1].rssi_dbm)))
        {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = point;
    }
    spin_lock(&control_lock);
    ++status.scan_generation;
    status.count = scan.count;
    __builtin_memset(status.points, 0, sizeof(status.points));
    __builtin_memcpy(status.points, sorted, scan.count * sizeof(sorted[0]));
    spin_unlock(&control_lock);
}

const AccessPoint8260 *find_access_point(const Nvm8260 &nvm, const ScanResults8260 &scan, const Profile &profile,
                                        const XNetWifiAccessPoint *target)
{
    const AccessPoint8260 *best = nullptr;
    for (unsigned i = 0; i < scan.count; ++i)
    {
        const auto &ap = scan.points[i];
        if (ap.ssid_bytes != profile.ssid_bytes || __builtin_memcmp(ap.ssid, profile.ssid, ap.ssid_bytes) ||
            (target && !same_mac(ap.bssid, target->bssid)) || !describe_point(nvm, ap).connectable)
            continue;
        if (!best || ap.rssi_dbm > best->rssi_dbm) best = &ap;
    }
    return best;
}

int enqueue_ethernet(void *context, void *data, uint32_t bytes)
{
    auto &port = *static_cast<Port *>(context);
    if (!data || bytes < ETHERNET_HEADER || bytes > ETHERNET_MAX) return -EINVAL;
    spin_lock(&port.lock);
    bool online = port.online;
    bool queued = online && port.tx.push(data, bytes);
    spin_unlock(&port.lock);
    return queued ? int(bytes) : (online ? -ENOBUFS : -ENETDOWN);
}

int dequeue_ethernet(void *context, void *data, uint32_t capacity)
{
    auto &port = *static_cast<Port *>(context);
    if (!data) return -EINVAL;
    spin_lock(&port.lock);
    int bytes = port.online ? port.rx.pop(data, capacity) : 0;
    spin_unlock(&port.lock);
    return bytes;
}

bool register_port(Device &device, const uint8_t *mac)
{
    if (device.port) return same_mac(device.port->netdev->mac, mac);
    auto *port = static_cast<Port *>(malloc(sizeof(Port)));
    if (!port) return false;
    __builtin_memset(port, 0, sizeof(*port));
    NetdevRegistration registration = {sizeof(registration), 1, NetdevKind::Wifi, false, port, mac, ETHERNET_MTU,
                                       enqueue_ethernet, dequeue_ethernet, device.pci, nullptr, nullptr, nullptr};
    port->netdev = netdev_register(&registration);
    if (!port->netdev)
    {
        free(port);
        return false;
    }
    device.port = port;
    NetdevInfo info = {};
    if (!netdev_get_info(port->netdev, &info))
    {
        spin_lock(&control_lock);
        __builtin_memcpy(status.interface_name, info.name, sizeof(info.name));
        spin_unlock(&control_lock);
    }
    return true;
}

void set_port_link(Port &port, bool online)
{
    spin_lock(&port.lock);
    port.online = online;
    if (!online) port.rx.count = port.tx.count = 0;
    spin_unlock(&port.lock);
    netdev_set_link(port.netdev, online);
    if (online)
    {
        netdev_select(port.netdev);
        return;
    }
    if (get_default_netdev() != port.netdev) return;
    for (unsigned id = 1; id <= MAX_NETDEV_NUM; ++id)
    {
        auto *device = netdev_find(id);
        NetdevInfo info;
        if (!netdev_get_info(device, &info) && info.kind == NetdevKind::Ethernet && info.link_up)
        {
            netdev_select(device);
            break;
        }
    }
}

struct LinkCounters
{
    unsigned mpdus, invalid_mpdus, eapol, rejected_keys, key_tx_retries, handshake;
    unsigned m1, m3, rx, rx_group, rx_dropped, rx_early, tx, tx_rejected;
    uint64_t rx_bytes, tx_bytes, tx_service_us, tx_max_us;
    unsigned tx_samples, tx_over_4ms;
    unsigned rejected_data[static_cast<unsigned>(DataReject::Count)];
};

struct LinkReceive
{
    LinkReceive(Wpa2 &security, Port &port) : security(security), port(port) {}

    Wpa2 &security;
    Port &port;
    StationRxQueue queue;
    LinkCounters counters = {};
    bool service_during_poll = false;

    bool decode(const uint8_t *frame, size_t bytes, EthernetFrame &ethernet)
    {
        ++counters.mpdus;
        DataReject reject;
        if (security.receive(frame, bytes, ethernet, &reject)) return true;
        ++counters.invalid_mpdus;
        ++counters.rejected_data[static_cast<unsigned>(reject)];
        return false;
    }

    bool forward(const EthernetFrame &ethernet)
    {
        if (!ethernet.protected_frame) return false;
        spin_lock(&port.lock);
        const bool queued = port.rx.push(ethernet.data, ethernet.bytes);
        spin_unlock(&port.lock);
        if (queued)
        {
            ++counters.rx;
            if (ethernet.data[0] & 1) ++counters.rx_group;
            counters.rx_bytes += ethernet.bytes;
        }
        else ++counters.rx_dropped;
        return queued;
    }

    RxFrame next(EthernetFrame &ethernet)
    {
        return queue.next([this](const uint8_t *frame, size_t bytes, EthernetFrame &out) {
            return decode(frame, bytes, out);
        }, ethernet);
    }

    static void receive_mpdu(void *context, const RxMpdu8260 &mpdu)
    {
        auto &rx = *static_cast<LinkReceive *>(context);
        auto &incoming = rx.queue.mpdus;
        if (!incoming.push(mpdu.frame, mpdu.bytes) && incoming.dropped == 1)
            write_serial_fmt("wifi: RX MPDU queue full/invalid bytes=%u depth=%u peak=%u dropped=%llu\n",
                             unsigned(mpdu.bytes), incoming.count, incoming.peak_count,
                             static_cast<unsigned long long>(incoming.dropped));
        if (!rx.service_during_poll || !rx.queue.needs_service() || command_pending()) return;

        // RX notifications can arrive in bursts, including while send_frame
        // is waiting for firmware. Only data forwarding is allowed here:
        // the callback never polls or submits any firmware work recursively.
        const bool notify = rx.queue.service_data([&rx](const uint8_t *frame, size_t bytes, EthernetFrame &out) {
            return rx.decode(frame, bytes, out);
        }, [&rx](const EthernetFrame &ethernet) {
            const bool queued = rx.forward(ethernet);
            if (queued) ++rx.counters.rx_early;
            return queued;
        });
        if (notify) netdev_notify_rx(rx.port.netdev);
    }
};

struct QueueSnapshot
{
    unsigned depth, peak;
    uint64_t pushed, dropped;
};

template <size_t Bytes, unsigned Slots>
QueueSnapshot queue_snapshot(const FrameQueue<Bytes, Slots> &queue)
{
    return {queue.count, queue.peak_count, queue.pushed, queue.dropped};
}

void log_link_counters(const char *when, uint64_t elapsed_us, const LinkCounters &link,
                       const FrameQueue<MAX_WIFI_DATA> &incoming, Port &port)
{
    QueueSnapshot ethernet_rx {}, ethernet_tx {};
    spin_lock(&port.lock);
    ethernet_rx = queue_snapshot(port.rx);
    ethernet_tx = queue_snapshot(port.tx);
    spin_unlock(&port.lock);

    write_serial_fmt("wifi: %s t=%llu ms WPA2 step=%u RX MPDUs=%u discarded=%u EAPOL=%u M1=%u M3=%u "
                     "rejected keys=%u key TX retries=%u\n",
                     when, static_cast<unsigned long long>(elapsed_us / 1000), link.handshake,
                     link.mpdus, link.invalid_mpdus, link.eapol, link.m1, link.m3,
                     link.rejected_keys, link.key_tx_retries);
    write_serial_fmt("wifi: %s Ethernet RX=%u/%llu B group=%u driver_RX_drop=%u early_RX=%u TX=%u/%llu B "
                     "TX_rejected=%u\n",
                     when, link.rx, static_cast<unsigned long long>(link.rx_bytes), link.rx_group,
                     link.rx_dropped, link.rx_early, link.tx, static_cast<unsigned long long>(link.tx_bytes),
                     link.tx_rejected);
    write_serial_fmt("wifi: %s MPDU_queue depth=%u peak=%u pushed=%llu dropped=%llu "
                     "Ethernet_RX_queue depth=%u peak=%u pushed=%llu dropped=%llu "
                     "Ethernet_TX_queue depth=%u peak=%u pushed=%llu dropped=%llu\n",
                     when, incoming.count, incoming.peak_count, static_cast<unsigned long long>(incoming.pushed),
                     static_cast<unsigned long long>(incoming.dropped), ethernet_rx.depth, ethernet_rx.peak,
                     static_cast<unsigned long long>(ethernet_rx.pushed),
                     static_cast<unsigned long long>(ethernet_rx.dropped), ethernet_tx.depth, ethernet_tx.peak,
                     static_cast<unsigned long long>(ethernet_tx.pushed),
                     static_cast<unsigned long long>(ethernet_tx.dropped));
    if (link.tx_samples)
        write_serial_fmt("wifi: %s TX service samples=%u avg_us=%llu max_us=%llu over_4ms=%u slots=%u\n",
                         when, link.tx_samples, static_cast<unsigned long long>(link.tx_service_us / link.tx_samples),
                         static_cast<unsigned long long>(link.tx_max_us), link.tx_over_4ms, STATION_ETHERNET_TX_SLOTS);
}

void log_radio_counters(const Station8260 &station, const LinkCounters &link, uint64_t now)
{
    const auto &rx = station.rx_radio();
    const auto &tx = station.tx_radio();
    const auto *bad = link.rejected_data;
    const uint64_t beacon_age = station.last_beacon_us() ? (now - station.last_beacon_us()) / 1000 : 0;
    write_serial_fmt("wifi-diag: t_ms=%llu beacon=%u age_ms=%llu rssi=%d phy=%u mpdu=%u crc=%u overrun=%u "
                     "format=%u data=%u retry=%u tx_rate=0x%x tx_replied=%u tx_last=0x%x rejected=%u "
                     "last_rejected=0x%x late=%u bad_reply=%u\n",
                     static_cast<unsigned long long>(bootNanoTime() / 1000000), rx.beacons,
                     static_cast<unsigned long long>(beacon_age), rx.beacon_rssi, rx.phy, rx.mpdu,
                     rx.crc, rx.overrun, rx.format, rx.data, rx.retries, station.tx_rate(), tx.replied,
                     tx.last_status, tx.rejected, tx.last_rejected, tx.unexpected, tx.malformed);
    write_serial_fmt("wifi-diag: WPA2 data reject format=%u address=%u aggregate=%u key=%u replay=%u integrity=%u\n",
                     bad[unsigned(DataReject::Format)], bad[unsigned(DataReject::OtherAddress)],
                     bad[unsigned(DataReject::Aggregate)], bad[unsigned(DataReject::Key)],
                     bad[unsigned(DataReject::Replay)], bad[unsigned(DataReject::Integrity)]);
}

BootError send_eapol(Station8260 &station, Wpa2 &security, const uint8_t *mac, const uint8_t *ap, const KeyResponse &reply)
{
    uint8_t ethernet[ETHERNET_HEADER + sizeof(reply.data)];
    __builtin_memcpy(ethernet, ap, 6);
    __builtin_memcpy(ethernet + 6, mac, 6);
    put_be16(ethernet + 12, EAPOL_ETHERTYPE);
    __builtin_memcpy(ethernet + ETHERNET_HEADER, reply.data, reply.bytes);
    uint8_t mpdu[MAX_WIFI_DATA];
    size_t bytes = security.transmit(ethernet, ETHERNET_HEADER + reply.bytes, reply.protect, mpdu);
    return bytes ? station.send(mpdu, bytes) : BootError::WpaFailed;
}

BootError run_link(Device &device, PcieTransport &transport, Station8260 &station, LinkReceive &receive,
                   const Nvm8260 &nvm, const AccessPoint8260 &ap, Profile *save_profile, bool forget_profile)
{
    const uint64_t start = transport.now_us();
    auto &port = receive.port;
    auto &security = receive.security;
    auto &link = receive.counters;
    auto &incoming = receive.queue.mpdus;
    bool online = false;
    uint64_t authorized_at = 0;
    uint64_t next_report = 0;
    constexpr uint64_t report_interval = 5000000;
    for (;;)
    {
        if (command_pending())
        {
            log_link_counters("link exit", transport.now_us() - start, link, incoming, port);
            return BootError::None;
        }
        receive.service_during_poll = online;
        auto error = station.poll();
        receive.service_during_poll = false;
        if (error == BootError::Disconnected)
        {
            const uint8_t departure = station.departure_subtype();
            if (departure)
                write_serial_fmt("wifi: AP sent %s, reason=%u\n", departure == 0xc0 ? "deauth" : "disassoc",
                                 unsigned(station.departure_reason()));
            else write_serial_fmt("wifi: link stopped waiting for a beacon\n");
        }
        if (error != BootError::None)
        {
            log_radio_counters(station, link, transport.now_us());
            log_link_counters("link exit", transport.now_us() - start, link, incoming, port);
            return !online && error == BootError::Disconnected ? BootError::WpaFailed : error;
        }
        const uint64_t now = transport.now_us();
        if (!online && now - start >= 10000000)
        {
            log_link_counters("link timeout", now - start, link, incoming, port);
            return BootError::WpaTimeout;
        }
        if (online && now - authorized_at >= next_report)
        {
            log_link_counters("link summary", now - authorized_at, link, incoming, port);
            log_radio_counters(station, link, now);
            next_report += report_interval;
        }
        uint8_t frame[MAX_WIFI_DATA];
        EthernetFrame ethernet;
        bool notify = false;
        for (unsigned i = 0; i < TX_RX_SLOTS; ++i)
        {
            const auto next = receive.next(ethernet);
            if (next == RxFrame::Empty) break;
            if (next == RxFrame::Invalid) continue;
            if (get_be16(ethernet.data + 12) == EAPOL_ETHERTYPE)
            {
                ++link.eapol;
                KeyResponse reply;
                const bool accepted = security.handle_key(ethernet.data + ETHERNET_HEADER,
                                                           ethernet.bytes - ETHERNET_HEADER,
                                                           ethernet.protected_frame, reply);
                if (reply.stage == KeyStage::Message1) ++link.m1;
                else if (reply.stage == KeyStage::Message3) ++link.m3;
                if (!accepted)
                {
                    if (++link.rejected_keys <= 4)
                        write_serial_fmt("wifi: WPA2 %s rejected: %s\n", key_stage_string(reply.stage),
                                         key_reject_string(reply.rejection));
                    continue;
                }
                // Report milestones, never the key frame, nonce or key material.
                const unsigned step = reply.stage == KeyStage::Message3 ? 3 : reply.stage == KeyStage::Message1 ? 1 : 0;
                if (step && !online && link.handshake < step)
                {
                    link.handshake = step;
                    write_serial_fmt("wifi: WPA2 message %u accepted\n", step);
                }
                error = send_eapol(station, security, nvm.mac, ap.bssid, reply);
                if (error == BootError::TxRejected)
                {
                    ++link.key_tx_retries;
                    continue;
                }
                if (error != BootError::None)
                {
                    log_link_counters("link exit", now - start, link, incoming, port);
                    return error;
                }
                if (step && !online && link.handshake < step + 1)
                {
                    link.handshake = step + 1;
                    write_serial_fmt("wifi: WPA2 message %u transmitted\n", step + 1);
                }
                if (reply.authorizes_port && !online)
                {
                    if (command_pending())
                    {
                        log_link_counters("link exit", now - start, link, incoming, port);
                        return BootError::None;
                    }
                    if (save_profile || forget_profile)
                    {
                        int result = save_profile ?
                            xnet_wifi_profile_save(save_profile->ssid, save_profile->ssid_bytes, save_profile->pmk) :
                            xnet_wifi_profile_forget();
                        if (!result)
                        {
                            if (save_profile)
                            {
                                publish_profile_status(*save_profile);
                                write_serial_fmt("wifi: automatic connection profile saved\n");
                            }
                            else
                            {
                                Profile empty = {};
                                publish_profile_status(empty);
                                write_serial_fmt("wifi: automatic connection profile forgotten\n");
                            }
                        }
                        else
                        {
                            write_serial_fmt("wifi: automatic connection profile %s failed (%d)\n",
                                             save_profile ? "save" : "removal", result);
                            set_profile_error(result == -EOPNOTSUPP || result == -EROFS ?
                                              XNET_WIFI_PROFILE_ERROR_UNSUPPORTED_FS :
                                              XNET_WIFI_PROFILE_ERROR_STORAGE);
                        }
                        if (save_profile)
                        {
                            save_profile->clear();
                            save_profile = nullptr;
                        }
                        forget_profile = false;
                    }
                    online = true;
                    authorized_at = now;
                    set_port_link(port, true);
                    set_state(XNET_WIFI_CONNECTED);
                    write_serial_fmt("wifi: %s: WPA2 port authorized on channel %u\n", device.model->name,
                                     unsigned(ap.channel));
                }
            }
            else if (online) notify |= receive.forward(ethernet);
        }
        if (notify) netdev_notify_rx(port.netdev);

        int tx_bytes = 0;
        if (online)
        {
            spin_lock(&port.lock);
            tx_bytes = port.tx.pop(ethernet.data, sizeof(ethernet.data));
            spin_unlock(&port.lock);
        }
        if (tx_bytes > 0)
        {
            size_t bytes = security.transmit(ethernet.data, size_t(tx_bytes), true, frame);
            if (!bytes)
            {
                log_link_counters("link exit", now - start, link, incoming, port);
                return BootError::WpaFailed;
            }
            const uint64_t tx_started = transport.now_us();
            receive.service_during_poll = true;
            error = station.send(frame, bytes);
            receive.service_during_poll = false;
            const uint64_t tx_elapsed = transport.now_us() - tx_started;
            ++link.tx_samples;
            link.tx_service_us += tx_elapsed;
            if (tx_elapsed > link.tx_max_us) link.tx_max_us = tx_elapsed;
            if (tx_elapsed >= 4000) ++link.tx_over_4ms;
            if (error == BootError::None)
            {
                ++link.tx;
                link.tx_bytes += tx_bytes;
            }
            else if (error == BootError::TxRejected) ++link.tx_rejected;
            else
            {
                log_link_counters("link exit", now - start, link, incoming, port);
                return error;
            }
        }
        else if (!incoming.count) transport.delay_us(1000);
    }
}

uint32_t scan_and_connect(Device &device, PcieTransport &transport, Boot8260 &boot, const FirmwareView &firmware,
                          Profile &profile, const XNetWifiAccessPoint *target, uint8_t profile_action)
{
    Mvm8260 mvm(boot, transport);
    auto error = mvm.initialize(firmware);
    const auto calibration = mvm.calibration_progress();
    if (calibration.started)
        write_serial_fmt("wifi: INIT calibration records=%u completion=%u malformed=%u\n",
                         calibration.records, unsigned(calibration.complete), unsigned(calibration.invalid));
    if (error != BootError::None)
    {
        const auto &nvm_access = mvm.nvm_access_trace();
        if (nvm_access.attempted)
            write_serial_fmt("wifi: NVM_ACCESS section=%u offset=%u requested=%u reply_bytes=%u header=%u "
                             "response_offset=%u response_length=%u response_section=%u status=%04x used=%u\n",
                             unsigned(nvm_access.section), unsigned(nvm_access.offset), unsigned(nvm_access.requested),
                             nvm_access.reply_bytes, unsigned(nvm_access.has_header),
                             unsigned(nvm_access.response_offset), unsigned(nvm_access.response_length),
                             unsigned(nvm_access.response_section), unsigned(nvm_access.response_status),
                             unsigned(nvm_access.used));
        const char *description = error == BootError::Hardware ?
            hardware_error_string(mvm.hardware_error() != HardwareError::None ? mvm.hardware_error() : boot.hardware_error()) :
            boot_error_string(error);
        write_serial_fmt("wifi: %s: %s failed: %s\n", device.model->name, mvm.step(), description);
        return error == BootError::RadioDisabled ? XNET_WIFI_ERROR_RADIO : XNET_WIFI_ERROR_DRIVER;
    }
    const auto &nvm = mvm.nvm();
    write_serial_fmt("wifi: %s: runtime PHY ready, firmware %u.%u, NVM %04x\n", device.model->name,
                     boot.alive().version_major, boot.alive().version_minor, unsigned(nvm.version));
    if (command_pending()) return 0;
    Scan8260 scan(boot, transport);
    ScanResults8260 results;
    error = scan.run(firmware, nvm, results);
    const auto progress = scan.progress();
    write_serial_fmt("wifi: scan channels=%u PHY=%u valid=%u short=%u unmatched=%u MPDUs=%u invalid=%u "
                     "without-PHY=%u non-beacon=%u beacons=%u candidates=%u completed=%u status=%u\n",
                     progress.channels, progress.phy_notifications, progress.valid_phy, progress.short_phy,
                     progress.unmatched_phy, progress.frames, progress.invalid_mpdus, progress.no_phy_channel,
                     progress.non_beacons, progress.decoded_beacons, progress.candidates, unsigned(progress.complete),
                     unsigned(progress.completion));
    write_serial_fmt("wifi: scan rejects short=%u frame=%u BSSID=%u capabilities=%u IE=%u SSID=%u rates=%u "
                     "channel=%u TIM=%u RSN=%u missing-SSID=%u\n",
                     progress.rejected_short_frame, progress.rejected_frame_control, progress.rejected_bssid,
                     progress.rejected_capabilities, progress.rejected_ie, progress.rejected_ssid,
                     progress.rejected_rates, progress.rejected_channel, progress.rejected_tim, progress.rejected_rsn,
                     progress.missing_ssid);
    if (error != BootError::None)
    {
        write_serial_fmt("wifi: %s: %s failed: %s\n", device.model->name, scan.step(), boot_error_string(error));
        return error == BootError::RadioDisabled ? XNET_WIFI_ERROR_RADIO : XNET_WIFI_ERROR_SCAN;
    }
    publish_scan(nvm, results);
    publish_scan_report(device, results);
    if (!profile.ssid_bytes || command_pending()) return 0;
    // Revalidate against a fresh beacon after each transport restart. During
    // a switch, never silently migrate to a different BSSID with the same SSID.
    const auto *ap = find_access_point(nvm, results, profile, target);
    if (!ap)
    {
        write_serial_fmt("wifi: %s: configured WPA2 network not found on an active channel\n", device.model->name);
        return XNET_WIFI_ERROR_NOT_FOUND;
    }
    const auto selected = describe_point(nvm, *ap);
    write_serial_fmt("wifi: station association starting on channel %u\n", unsigned(ap->channel));
    set_state(XNET_WIFI_CONNECTING, 0, &selected);
    if (command_pending()) return 0;
    uint8_t nonce[WPA2_NONCE_BYTES];
    if (!get_secure_random_bytes(nonce, sizeof(nonce)))
    {
        erase_secret(nonce, sizeof(nonce));
        write_serial_fmt("wifi: secure random source unavailable for WPA2\n");
        return XNET_WIFI_ERROR_WPA;
    }
    Wpa2 security(nvm.mac, ap->bssid, profile.pmk, nonce, ap->rsn, ap->rsn_bytes);
    erase_secret(nonce, sizeof(nonce));
    Profile profile_to_save = {};
    bool save_profile = (profile_action & XNET_WIFI_CONNECT_SAVE_PROFILE) != 0;
    bool forget_profile = (profile_action & XNET_WIFI_CONNECT_FORGET_PROFILE) != 0;
    if (target && save_profile)
    {
        __builtin_memcpy(profile_to_save.ssid, profile.ssid, profile.ssid_bytes);
        profile_to_save.ssid_bytes = profile.ssid_bytes;
        __builtin_memcpy(profile_to_save.pmk, profile.pmk, sizeof(profile_to_save.pmk));
    }
    if (target) profile.clear();
    if (!security.association_rsn()) return XNET_WIFI_ERROR_WPA;
    if (!register_port(device, nvm.mac))
    {
        write_serial_fmt("wifi: %s: could not register Ethernet service with XNet\n", device.model->name);
        return XNET_WIFI_ERROR_DRIVER;
    }
    LinkReceive receive(security, *device.port);
    Station8260 station(boot, transport, nvm, *ap);
    error = station.associate(firmware, security.association_rsn(), WPA2_RSN_IE_BYTES, LinkReceive::receive_mpdu,
                              &receive);
    const char *step = station.step();
    if (error == BootError::None && !command_pending())
    {
        write_serial_fmt("wifi: station associated; starting WPA2 (pairwise CCMP, group %s)\n",
                         security.group_cipher() == Wpa2GroupCipher::Tkip ? "TKIP" : "CCMP");
        step = "WPA2 station";
        error = run_link(device, transport, station, receive, nvm, *ap,
                         save_profile ? &profile_to_save : nullptr, forget_profile);
    }
    // Registration can select the first netdev before association completes.
    // Always clear that candidate on failure and let a live Ethernet device
    // take over; successful sessions also leave through this same path.
    set_port_link(*device.port, false);
    if (error != BootError::None)
        write_serial_fmt("wifi: %s: %s: %s\n", device.model->name, step,
                         error == BootError::Hardware ? hardware_error_string(boot.hardware_error()) :
                                                       boot_error_string(error));
    if (error == BootError::AssociationRejected)
        write_serial_fmt("wifi: station management response status=%u\n", unsigned(station.response_status()));
    switch (error)
    {
    case BootError::None: return 0;
    case BootError::RadioDisabled: return XNET_WIFI_ERROR_RADIO;
    case BootError::WpaTimeout:
    case BootError::WpaFailed: return XNET_WIFI_ERROR_WPA;
    case BootError::Disconnected: return XNET_WIFI_ERROR_LINK_LOST;
    case BootError::AssociationTimeout:
    case BootError::AssociationRejected: return XNET_WIFI_ERROR_ASSOCIATION;
    default: return XNET_WIFI_ERROR_DRIVER;
    }
}

uint32_t run_attempt(Device &device, Profile &profile, const XNetWifiAccessPoint *target, uint8_t profile_action = 0)
{
    const auto &pci = *device.pci;
    const auto subsystem = config_read(pci, PCI_SUBSYSTEM_IDS);
    write_serial_fmt("wifi: 8260-r7-scan-rx-relax %04x:%02x:%02x.%u PCI=%04x:%04x rev=%02x subsystem=%04x:%04x operation=%s\n",
                     unsigned(pci.segment), unsigned(pci.bus), unsigned(pci.slot), unsigned(pci.func),
                     unsigned(pci.vendor_id), unsigned(pci.device_id), unsigned(pci.revision_id),
                     subsystem & 0xffffU, subsystem >> 16, profile.ssid_bytes ? "connect" : "scan");
    FirmwareView firmware;
    auto *image = read_firmware(*device.model, firmware);
    if (!image) return XNET_WIFI_ERROR_FIRMWARE;

    uint32_t error = XNET_WIFI_ERROR_DRIVER;
    if (!prepare_pci(device))
        write_serial_fmt("wifi: %s: PCIe setup failed\n", device.model->name);
    else
    {
        PcieTransport transport(*device.model, {&device, read_register, write_register, delay_us, now_us});
        Boot8260 boot(transport, {nullptr, allocate_dma, release_dma});
        boot.set_progress_handler(log_boot_progress, nullptr);
        error = scan_and_connect(device, transport, boot, firmware, profile, target, profile_action);
        if (error == XNET_WIFI_ERROR_DRIVER || error == XNET_WIFI_ERROR_SCAN) log_attempt_failure(device, boot);
        if (target) profile.clear();

        auto stop = boot.shutdown();
        auto command = config_read(pci, PCI_CONF_COMMAND);
        if (command != 0xffffffffU) config_write(pci, PCI_CONF_COMMAND, (command & 0xffffU) & ~PCI_COMMAND_MASTER);
        if (stop != HardwareError::None)
        {
            write_serial_fmt("wifi: %s: %s\n", device.model->name, hardware_error_string(stop));
            spin_lock(&control_lock);
            recovering = true;
            // A switch may have been queued while the old link was stopping.
            // Fail it now; recovery can keep waiting for DMA indefinitely.
            erase_secret(&pending_connect, sizeof(pending_connect));
            set_pending(Action::None);
            status.state = XNET_WIFI_FAILED;
            status.error = XNET_WIFI_ERROR_DRIVER;
            status.target = {};
            spin_unlock(&control_lock);
            // Keep ownership metadata and every published DMA page available
            // for a later stop acknowledgement from the controller.
            do
            {
                scheduler_sleep_ns(1000000000ULL);
                stop = boot.shutdown();
            } while (stop != HardwareError::None);
            spin_lock(&control_lock);
            recovering = false;
            spin_unlock(&control_lock);
            error = XNET_WIFI_ERROR_DRIVER;
        }
    }
    free(image);
    return error;
}

void wifi_worker(void *context)
{
    auto &device = *static_cast<Device *>(context);
    Profile boot_profile = {};
    load_profile(boot_profile);
    publish_profile_status(boot_profile);
    bool first_scan = true;
    uint64_t retry_after = 0;
    for (;;)
    {
        XNetWifiConnectDesc request = {};
        XNetWifiAccessPoint target = {};
        bool manual;
        auto action = take_command(request, target, manual);
        uint8_t connect_flags = request.reserved;
        if (manual && boot_profile.ssid_bytes) boot_profile.clear();
        if (action == Action::Disconnect)
        {
            // run_attempt has already stopped the station and published link-down.
            set_state(XNET_WIFI_IDLE);
            continue;
        }
        if (action == Action::None && !first_scan &&
            (!boot_profile.ssid_bytes || bootNanoTime() < retry_after))
        {
            scheduler_sleep_ns(100000000ULL);
            continue;
        }
        first_scan = false;
        if (action != Action::Connect) set_state(XNET_WIFI_SCANNING);

        Profile one_shot = {};
        bool valid = action != Action::Connect ||
                     configure_profile(one_shot, target.ssid, target.ssid_bytes, request.password, request.password_bytes);
        erase_secret(&request, sizeof(request));
        if (command_pending()) continue;
        uint32_t error = valid ? run_attempt(device, action == Action::Connect ? one_shot : boot_profile,
                                            action == Action::Connect ? &target : nullptr,
                                            action == Action::Connect ? connect_flags : 0) :
                                XNET_WIFI_ERROR_WPA;
        set_state(error ? XNET_WIFI_FAILED : XNET_WIFI_IDLE, error);
        retry_after = bootNanoTime() + 5000000000ULL;
    }
}
}
}

extern "C" __attribute__((used, visibility("default"))) int dlmain(void)
{
    pci_device_t *candidates[PCI_DEVICE_MAX];
    uint32_t count = 0;
    const wifi::Model *unsupported = nullptr;
    pci_find_class_n(candidates, &count, wifi::WIFI_PCI_CLASS);
    for (uint32_t i = 0; i < count; ++i)
    {
        auto *pci = candidates[i];
        if (pci->vendor_id != 0x8086 || !pci->op || !pci->op->read || !pci->op->write) continue;
        uint16_t subsystem = wifi::config_read(*pci, wifi::PCI_SUBSYSTEM_IDS) >> 16;
        auto *model = wifi::find_model(pci->vendor_id, pci->device_id, subsystem);
        if (!model) continue;
        if (model->family != wifi::DeviceFamily::Intel8000)
        {
            if (!unsupported || model->family == wifi::DeviceFamily::IntelAx210) unsupported = model;
            write_serial_fmt("wifi: %s: device detected, transport unavailable\n", model->name);
            continue;
        }

        if (!wifi::device.pci) wifi::device = {pci, model, nullptr, {}, nullptr, false};
    }
    auto &status = wifi::status;
    status.size = sizeof(status);
    status.version = XNET_ABI_VERSION;
    status.state = wifi::device.pci ? XNET_WIFI_SCANNING : count ? XNET_WIFI_UNSUPPORTED : XNET_WIFI_NO_ADAPTER;
    const auto *model = wifi::device.pci ? wifi::device.model : unsupported;
    if (model) snprintf(status.adapter, sizeof(status.adapter), "%s", model->name);
    const XNetWifiProvider provider = {sizeof(provider), XNET_ABI_VERSION, wifi::wifi_status,
                                     wifi::wifi_scan, wifi::wifi_connect, wifi::wifi_disconnect};
    int result = xnet_register_wifi_provider(&provider);
    if (result) return result;
    if (wifi::device.pci)
    {
        spin_lock(&wifi::control_lock);
        wifi::worker_available = true;
        spin_unlock(&wifi::control_lock);
        auto tid = create_kernel_thread(reinterpret_cast<void *>(wifi::wifi_worker), &wifi::device, (char *)"wifi", nullptr);
        if (static_cast<intptr_t>(tid) <= 0)
        {
            spin_lock(&wifi::control_lock);
            wifi::worker_available = false;
            spin_unlock(&wifi::control_lock);
            wifi::set_state(XNET_WIFI_FAILED, XNET_WIFI_ERROR_DRIVER);
            write_serial_fmt("wifi: %s: could not start driver worker\n", model->name);
        }
    }
    return 0;
}
