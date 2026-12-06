// SPDX-License-Identifier: Apache-2.0
#include "control.h"
#include "station8260.h"
#include "wpa2.h"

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
constexpr uint32_t PCI_CAP_MSIX = 0x11;
constexpr uint32_t BAR_BYTES = 0x2000;
constexpr uint64_t MMIO_FLAGS = PTE_PRESENT | PTE_WRITEABLE | PTE_NO_EXECUTE | (1ULL << 3) | (1ULL << 4);
constexpr char FIRMWARE_ROOT[] = "/system/firmware/iwlwifi/";
constexpr char PROFILE_PATH[] = "/config/network/wifi.conf";
constexpr size_t TX_RX_SLOTS = 32;

template <size_t Bytes>
struct FrameQueue
{
    struct Frame
    {
        size_t bytes;
        uint8_t data[Bytes];
    } frames[TX_RX_SLOTS];
    unsigned read, count;

    bool push(const void *data, size_t bytes)
    {
        if (!bytes || bytes > Bytes || count == TX_RX_SLOTS) return false;
        auto &frame = frames[(read + count) % TX_RX_SLOTS];
        __builtin_memcpy(frame.data, data, bytes);
        frame.bytes = bytes;
        ++count;
        return true;
    }

    int pop(void *data, size_t capacity)
    {
        if (!count) return 0;
        const auto &frame = frames[read];
        read = (read + 1) % TX_RX_SLOTS;
        --count;
        if (frame.bytes > capacity) return -EMSGSIZE;
        __builtin_memcpy(data, frame.data, frame.bytes);
        return int(frame.bytes);
    }
};

struct Port
{
    spin_t lock;
    FrameQueue<ETHERNET_MAX> rx, tx;
    netdev_t *netdev;
    bool online;
};

struct Profile
{
    uint8_t ssid[32];
    size_t ssid_bytes;
    uint8_t pmk[WPA2_PMK_BYTES];
    ~Profile() { erase_secret(pmk, sizeof(pmk)); }

    void clear()
    {
        erase_secret(pmk, sizeof(pmk));
        ssid_bytes = 0;
    }
};

struct Device
{
    pci_device_t *pci;
    const Model *model;
    volatile uint32_t *mmio;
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
    spin_lock(&control_lock);
    *out = status;
    spin_unlock(&control_lock);
    return 0;
}

int submit(Action action, const XNetWifiConnectDesc *request = nullptr)
{
    int error = 0;
    spin_lock(&control_lock);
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
    else if (action == Action::Connect) error = select_target(status, *request, target);

    if (!error)
    {
        manual_control = true;
        // Disconnect can supersede a connect that the worker has not consumed.
        erase_secret(&pending_connect, sizeof(pending_connect));
        if (action == Action::Connect)
        {
            pending_connect = *request;
            status.target = target;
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
                break;
            }
            case PCI_CAP_ID_MSI:
                config_write(pci, pos, capability & ~(1U << 16));
                break;
            case PCI_CAP_MSIX:
                config_write(pci, pos, capability & ~(1U << 31));
                break;
            }
            pos = (capability >> 8) & 0xfc;
        }
    }

    page_map_range(get_current_directory(), address, bar.address, BAR_BYTES, MMIO_FLAGS);
    device.mmio = static_cast<volatile uint32_t *>(base);
    constexpr uint16_t enable = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | PCI_RCMD_DISABLE_INTR;
    config_write(pci, PCI_CONF_COMMAND, command | enable);
    status = config_read(pci, PCI_CONF_COMMAND);
    if (status != 0xffffffffU && (status & enable) == enable) return true;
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
        if (error == FirmwareError::None) return buffer;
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
    auto node = vfs_open(PROFILE_PATH);
    if (!node) return;
    uint8_t buffer[128];
    size_t bytes = node->size;
    bool read = (node->type & file_none) && bytes && bytes <= sizeof(buffer) && vfs_read(node, buffer, 0, bytes) == bytes;
    vfs_close(node);
    if (!read || !parse_profile(buffer, bytes, profile))
    {
        erase_secret(profile.pmk, sizeof(profile.pmk));
        write_serial_fmt("wifi: invalid profile at %s\n", PROFILE_PATH);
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

void queue_mpdu(void *context, const RxMpdu8260 &mpdu)
{
    static_cast<FrameQueue<MAX_WIFI_DATA> *>(context)->push(mpdu.frame, mpdu.bytes);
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

BootError run_link(Device &device, PcieTransport &transport, Station8260 &station, FrameQueue<MAX_WIFI_DATA> &incoming,
                   const Nvm8260 &nvm, const AccessPoint8260 &ap, Profile &profile, bool one_shot)
{
    uint8_t nonce[WPA2_NONCE_BYTES];
    if (!get_secure_random_bytes(nonce, sizeof(nonce))) return BootError::WpaFailed;
    Wpa2 security(nvm.mac, ap.bssid, profile.pmk, nonce, ap.rsn, ap.rsn_bytes);
    if (one_shot) profile.clear();
    erase_secret(nonce, sizeof(nonce));
    const uint64_t start = transport.now_us();
    auto &port = *device.port;
    bool online = false;
    for (;;)
    {
        if (command_pending()) return BootError::None;
        auto error = station.poll();
        if (error != BootError::None)
            return !online && error == BootError::Disconnected ? BootError::WpaFailed : error;
        if (!online && transport.now_us() - start >= 10000000) return BootError::WpaTimeout;
        uint8_t frame[MAX_WIFI_DATA];
        EthernetFrame ethernet;
        bool notify = false;
        for (unsigned i = 0; i < TX_RX_SLOTS; ++i)
        {
            int bytes = incoming.pop(frame, sizeof(frame));
            if (bytes <= 0) break;
            if (!security.receive(frame, size_t(bytes), ethernet)) continue;
            if (get_be16(ethernet.data + 12) == EAPOL_ETHERTYPE)
            {
                KeyResponse reply;
                if (!security.handle_key(ethernet.data + ETHERNET_HEADER, ethernet.bytes - ETHERNET_HEADER,
                                         ethernet.protected_frame, reply)) continue;
                error = send_eapol(station, security, nvm.mac, ap.bssid, reply);
                if (error == BootError::TxRejected) continue;
                if (error != BootError::None) return error;
                if (reply.authorizes_port && !online)
                {
                    if (command_pending()) return BootError::None;
                    online = true;
                    set_port_link(port, true);
                    set_state(XNET_WIFI_CONNECTED);
                    write_serial_fmt("wifi: %s: WPA2 port authorized on channel %u\n", device.model->name,
                                     unsigned(ap.channel));
                }
            }
            else if (online && ethernet.protected_frame)
            {
                spin_lock(&port.lock);
                notify |= port.rx.push(ethernet.data, ethernet.bytes);
                spin_unlock(&port.lock);
            }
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
            if (!bytes) return BootError::WpaFailed;
            error = station.send(frame, bytes);
            if (error != BootError::None && error != BootError::TxRejected) return error;
        }
        else if (!incoming.count) transport.delay_us(1000);
    }
}

uint32_t scan_and_connect(Device &device, PcieTransport &transport, Boot8260 &boot, const FirmwareView &firmware,
                          Profile &profile, const XNetWifiAccessPoint *target)
{
    Mvm8260 mvm(boot, transport);
    auto error = mvm.initialize(firmware);
    if (error != BootError::None)
    {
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
    set_state(XNET_WIFI_CONNECTING, 0, &selected);
    if (command_pending()) return 0;
    if (!register_port(device, nvm.mac))
    {
        write_serial_fmt("wifi: %s: could not register Ethernet service with XNet\n", device.model->name);
        return XNET_WIFI_ERROR_DRIVER;
    }
    FrameQueue<MAX_WIFI_DATA> incoming;
    incoming.read = incoming.count = 0;
    Station8260 station(boot, transport, nvm, *ap);
    error = station.associate(firmware, WPA2_RSN_IE, sizeof(WPA2_RSN_IE), queue_mpdu, &incoming);
    const char *step = station.step();
    if (error == BootError::None && !command_pending())
    {
        step = "WPA2 station";
        error = run_link(device, transport, station, incoming, nvm, *ap, profile, target != nullptr);
    }
    // Registration can select the first netdev before association completes.
    // Always clear that candidate on failure and let a live Ethernet device
    // take over; successful sessions also leave through this same path.
    set_port_link(*device.port, false);
    if (error != BootError::None)
        write_serial_fmt("wifi: %s: %s: %s\n", device.model->name, step,
                         error == BootError::Hardware ? hardware_error_string(boot.hardware_error()) :
                                                       boot_error_string(error));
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

uint32_t run_attempt(Device &device, Profile &profile, const XNetWifiAccessPoint *target)
{
    FirmwareView firmware;
    auto *image = read_firmware(*device.model, firmware);
    if (!image) return XNET_WIFI_ERROR_FIRMWARE;

    uint32_t error = XNET_WIFI_ERROR_DRIVER;
    if (!prepare_pci(device))
        write_serial_fmt("wifi: %s: could not enable PCI BAR0\n", device.model->name);
    else
    {
        PcieTransport transport(*device.model, {&device, read_register, write_register, delay_us, now_us});
        Boot8260 boot(transport, {nullptr, allocate_dma, release_dma});
        error = scan_and_connect(device, transport, boot, firmware, profile, target);
        if (target) profile.clear();

        const auto &pci = *device.pci;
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
    bool first_scan = true;
    uint64_t retry_after = 0;
    for (;;)
    {
        XNetWifiConnectDesc request = {};
        XNetWifiAccessPoint target = {};
        bool manual;
        auto action = take_command(request, target, manual);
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
                                            action == Action::Connect ? &target : nullptr) : XNET_WIFI_ERROR_WPA;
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

        if (!wifi::device.pci) wifi::device = {pci, model, nullptr, nullptr, false};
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
