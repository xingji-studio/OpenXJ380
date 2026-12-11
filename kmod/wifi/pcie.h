// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "models.h"

namespace wifi
{
struct PciLocation
{
    uint8_t bus, slot, function;
};

struct PciConfigIo
{
    void *context;
    uint32_t (*read)(void *, PciLocation, uint32_t);
    void (*write)(void *, PciLocation, uint32_t, uint32_t);
};

struct PciBridgePath
{
    PciLocation hops[8]; // Root first, then any switch ports leading to the endpoint.
    unsigned count;
};

// The kernel's device list exposes endpoints only. Follow the firmware's
// bridge bus ranges from the segment root, without programming bus numbers.
bool find_pci_bridge_path(PciConfigIo io, uint8_t endpoint_bus, PciBridgePath &path);
bool enable_pci_bridge_master(PciConfigIo io, PciLocation bridge, uint32_t &before, uint32_t &after);

struct RegisterIo
{
    void *context;
    uint32_t (*read)(void *, uint32_t);
    void (*write)(void *, uint32_t, uint32_t);
    void (*delay_us)(void *, uint32_t);
    uint64_t (*now_us)(void *);
};

enum class HardwareError
{
    None,
    InvalidArgument,
    InvalidState,
    DeviceGone,
    OwnershipTimeout,
    ClockTimeout,
    AccessTimeout,
    MasterStopTimeout,
};

inline bool unreadable_register(uint32_t value)
{
    // The adapter can return a hardware error pattern instead of all ones.
    return value == 0xffffffffU || (value & 0xfffffff0U) == 0xa5a5a5a0U;
}

// One driver worker owns this transport. Hard IRQ handlers may acknowledge CSR
// registers but must never touch the indirect peripheral/SRAM windows. MAC
// access ownership is a hardware handshake, not a scheduler/spin-lock scope.
class PcieTransport
{
public:
    PcieTransport(const Model &model, RegisterIo io) : model_(model), io_(io) {}

    HardwareError initialize();
    // A non-success result does not prove DMA has stopped: the owner must keep
    // all published DMA memory pinned until it can quiesce the device.
    HardwareError stop();
    HardwareError acquire_nic();
    void release_nic();
    HardwareError read_peripheral(uint32_t address, uint32_t *value);
    HardwareError write_peripheral(uint32_t address, uint32_t value);
    HardwareError read_sram(uint32_t address, uint32_t *value);
    HardwareError write_sram(uint32_t address, uint32_t value);

    uint32_t read_csr(uint32_t address) const;
    void write_csr(uint32_t address, uint32_t value) const;
    bool radio_enabled() const;
    DeviceFamily family() const { return model_.family; }
    void delay_us(uint32_t microseconds) const { io_.delay_us(io_.context, microseconds); }
    uint64_t now_us() const { return io_.now_us(io_.context); }

private:
    bool valid_io() const;
    void set_bits(uint32_t address, uint32_t bits) const;
    void clear_bits(uint32_t address, uint32_t bits) const;
    HardwareError poll(uint32_t address, uint32_t mask, uint32_t wanted, uint32_t timeout_us,
                       HardwareError timeout) const;
    HardwareError set_ready();
    HardwareError prepare();
    uint32_t peripheral_mask() const;

    const Model &model_;
    RegisterIo io_;
    unsigned nic_depth_ = 0;
    bool powered_ = false;
};

const char *hardware_error_string(HardwareError error);
}
