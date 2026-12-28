// SPDX-License-Identifier: BSD-3-Clause
/*
 * Native adaptation of the BSD alternative of Intel iwlwifi v6.6 PCIe APM,
 * ownership and register-window operations. See NOTICE and upstream/SOURCE.json.
 * Copyright (C) 2005-2014, 2018-2021 Intel Corporation
 * Copyright (C) 2013-2015 Intel Mobile Communications GmbH
 * Copyright (C) 2016-2017 Intel Deutschland GmbH
 */
#include "pcie.h"

#define BIT(n) (uint32_t(1) << (n))
#include "upstream/iwl-csr.h"

namespace wifi
{
bool find_pci_bridge_path(PciConfigIo io, uint8_t endpoint_bus, PciBridgePath &path)
{
    path.count = 0;
    unsigned count = 0;
    for (uint8_t bus = 0, limit = 255; bus != endpoint_bus;)
    {
        if (count == sizeof(path.hops) / sizeof(path.hops[0])) return false;
        bool found = false;
        uint8_t child = 0, child_limit = 0;
        for (uint8_t slot = 0; slot < 32; ++slot)
        {
            uint8_t functions = 1;
            for (uint8_t function = 0; function < functions; ++function)
            {
                const PciLocation port = {bus, slot, function};
                const auto id = io.read(io.context, port, 0);
                if ((id & 0xffffU) == 0xffffU || (id & 0xffffU) == 0) continue;
                const auto header = io.read(io.context, port, 0x0c);
                if (function == 0 && (header & (1U << 23))) functions = 8;
                if (((header >> 16) & 0x7f) != 1) continue;
                if ((io.read(io.context, port, 0x08) >> 16) != 0x0604) continue;
                const auto buses = io.read(io.context, port, 0x18);
                const auto secondary = uint8_t(buses >> 8);
                const auto subordinate = uint8_t(buses >> 16);
                if (uint8_t(buses) != bus || secondary <= bus || secondary > endpoint_bus ||
                    subordinate < endpoint_bus || subordinate > limit)
                    continue;
                if (found) return false; // Overlapping ranges: do not write either bridge.
                path.hops[count] = port;
                child = secondary;
                child_limit = subordinate;
                found = true;
            }
        }
        if (!found) return false;
        bus = child;
        limit = child_limit;
        ++count;
    }
    path.count = count;
    return true;
}

bool enable_pci_bridge_master(PciConfigIo io, PciLocation bridge, uint32_t &before, uint32_t &after)
{
    constexpr uint32_t COMMAND = 0x04;
    constexpr uint32_t MASTER = 1U << 2;
    before = after = io.read(io.context, bridge, COMMAND);
    if (before == 0xffffffffU) return false;
    if (!(before & MASTER))
    {
        // A bridge with Bus Master Enable clear can reject upstream memory
        // requests even when the endpoint's own command bit is set.
        // Write zero to the W1C PCI Status bits in the upper half.
        io.write(io.context, bridge, COMMAND, (before & 0xffffU) | MASTER);
        after = io.read(io.context, bridge, COMMAND);
    }
    return after != 0xffffffffU && (after & MASTER);
}

bool PcieTransport::valid_io() const
{
    return io_.read && io_.write && io_.delay_us && io_.now_us;
}

uint32_t PcieTransport::read_csr(uint32_t address) const
{
    return io_.read(io_.context, address);
}

void PcieTransport::write_csr(uint32_t address, uint32_t value) const
{
    io_.write(io_.context, address, value);
}

void PcieTransport::set_bits(uint32_t address, uint32_t bits) const
{
    write_csr(address, read_csr(address) | bits);
}

void PcieTransport::clear_bits(uint32_t address, uint32_t bits) const
{
    write_csr(address, read_csr(address) & ~bits);
}

HardwareError PcieTransport::poll(uint32_t address, uint32_t mask, uint32_t wanted, uint32_t timeout_us,
                                  HardwareError timeout) const
{
    uint64_t started = io_.now_us(io_.context);
    // The iteration bound also makes a failed/stalled platform clock finite.
    for (uint32_t elapsed = 0;;)
    {
        uint32_t value = read_csr(address);
        if (unreadable_register(value)) return HardwareError::DeviceGone;
        if ((value & mask) == wanted) return HardwareError::None;
        if (elapsed >= timeout_us || io_.now_us(io_.context) - started >= timeout_us) return timeout;
        uint32_t step = timeout_us - elapsed < 10 ? timeout_us - elapsed : 10;
        io_.delay_us(io_.context, step);
        elapsed += step;
    }
}

HardwareError PcieTransport::set_ready()
{
    if (unreadable_register(read_csr(CSR_HW_IF_CONFIG_REG))) return HardwareError::DeviceGone;
    set_bits(CSR_HW_IF_CONFIG_REG, CSR_HW_IF_CONFIG_REG_BIT_NIC_READY);
    auto error = poll(CSR_HW_IF_CONFIG_REG, CSR_HW_IF_CONFIG_REG_BIT_NIC_READY,
                      CSR_HW_IF_CONFIG_REG_BIT_NIC_READY, 50, HardwareError::OwnershipTimeout);
    if (error == HardwareError::None) set_bits(CSR_MBOX_SET_REG, CSR_MBOX_SET_REG_OS_ALIVE);
    return error;
}

HardwareError PcieTransport::prepare()
{
    auto error = set_ready();
    if (error != HardwareError::OwnershipTimeout) return error;
    set_bits(CSR_DBG_LINK_PWR_MGMT_REG, CSR_RESET_LINK_PWR_MGMT_DISABLED);
    io_.delay_us(io_.context, 1000);
    for (unsigned attempt = 0; attempt < 10; ++attempt)
    {
        set_bits(CSR_HW_IF_CONFIG_REG, CSR_HW_IF_CONFIG_REG_PREPARE);
        for (uint32_t waited = 0; waited < 150000; waited += 200)
        {
            error = set_ready();
            if (error != HardwareError::OwnershipTimeout) return error;
            io_.delay_us(io_.context, 200);
        }
        io_.delay_us(io_.context, 25000);
    }
    return HardwareError::OwnershipTimeout;
}

HardwareError PcieTransport::initialize()
{
    if (!valid_io()) return HardwareError::InvalidArgument;
    if (powered_) return HardwareError::InvalidState;
    if (unreadable_register(read_csr(CSR_HW_REV))) return HardwareError::DeviceGone;
    auto error = prepare();
    if (error != HardwareError::None) return error;

    write_csr(CSR_INT_MASK, 0);
    set_bits(CSR_RESET, CSR_RESET_REG_FLAG_SW_RESET);
    io_.delay_us(io_.context, 5000);
    nic_depth_ = 0;
    write_csr(CSR_INT_MASK, 0);
    // A software reset may hand ownership back to platform firmware.
    if (model_.family == DeviceFamily::Intel8000)
    {
        error = prepare();
        if (error != HardwareError::None) return error;
    }
    write_csr(CSR_INT, 0xffffffffU);
    write_csr(CSR_FH_INT_STATUS, 0xffffffffU);

    set_bits(CSR_GIO_CHICKEN_BITS, CSR_GIO_CHICKEN_BITS_REG_BIT_L1A_NO_L0S_RX);
    set_bits(CSR_DBG_HPET_MEM_REG, CSR_DBG_HPET_MEM_REG_VAL);
    set_bits(CSR_HW_IF_CONFIG_REG, CSR_HW_IF_CONFIG_REG_BIT_HAP_WAKE_L1A);
    // All three supported generations require L0s disabled; do not infer this
    // workaround from the platform's current ASPM L1 setting.
    set_bits(CSR_GIO_REG, CSR_GIO_REG_VAL_L0S_DISABLED);
    if (model_.bisr_workaround) io_.delay_us(io_.context, 2000);
    set_bits(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
    powered_ = true; // stop() must be available even when clock startup fails.
    if (model_.family == DeviceFamily::Intel8000) io_.delay_us(io_.context, 2);
    error = poll(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY,
                 CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY, 25000, HardwareError::ClockTimeout);
    if (model_.bisr_workaround) io_.delay_us(io_.context, 200);
    return error;
}

HardwareError PcieTransport::acquire_nic()
{
    if (!powered_) return HardwareError::InvalidState;
    if (nic_depth_)
    {
        ++nic_depth_;
        return HardwareError::None;
    }
    set_bits(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
    io_.delay_us(io_.context, 2);
    auto error = poll(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY | CSR_GP_CNTRL_REG_FLAG_GOING_TO_SLEEP,
                      CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY, 15000, HardwareError::AccessTimeout);
    if (error == HardwareError::None) nic_depth_ = 1;
    else
    {
        clear_bits(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
        read_csr(CSR_GP_CNTRL);
    }
    return error;
}

void PcieTransport::release_nic()
{
    if (!nic_depth_) return;
    if (--nic_depth_) return;
    clear_bits(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
    // Drain the posted release before another worker action may reset/power
    // down the MAC. The indirect windows are no longer owned after this read.
    read_csr(CSR_GP_CNTRL);
}

uint32_t PcieTransport::peripheral_mask() const
{
    return model_.family == DeviceFamily::IntelAx210 ? 0x00ffffffU : 0x000fffffU;
}

HardwareError PcieTransport::read_peripheral(uint32_t address, uint32_t *value)
{
    if (!value || (address & 3) || address > 0x00ffffffU) return HardwareError::InvalidArgument;
    auto error = acquire_nic();
    if (error != HardwareError::None) return error;
    write_csr(HBUS_TARG_PRPH_RADDR, (address & peripheral_mask()) | (3U << 24));
    *value = read_csr(HBUS_TARG_PRPH_RDAT);
    release_nic();
    return HardwareError::None;
}

HardwareError PcieTransport::write_peripheral(uint32_t address, uint32_t value)
{
    if ((address & 3) || address > 0x00ffffffU) return HardwareError::InvalidArgument;
    auto error = acquire_nic();
    if (error != HardwareError::None) return error;
    write_csr(HBUS_TARG_PRPH_WADDR, (address & peripheral_mask()) | (3U << 24));
    write_csr(HBUS_TARG_PRPH_WDAT, value);
    release_nic();
    return HardwareError::None;
}

HardwareError PcieTransport::read_sram(uint32_t address, uint32_t *value)
{
    if (!value || (address & 3)) return HardwareError::InvalidArgument;
    auto error = acquire_nic();
    if (error != HardwareError::None) return error;
    write_csr(HBUS_TARG_MEM_RADDR, address);
    *value = read_csr(HBUS_TARG_MEM_RDAT);
    release_nic();
    return HardwareError::None;
}

HardwareError PcieTransport::write_sram(uint32_t address, uint32_t value)
{
    if (address & 3) return HardwareError::InvalidArgument;
    auto error = acquire_nic();
    if (error != HardwareError::None) return error;
    write_csr(HBUS_TARG_MEM_WADDR, address);
    write_csr(HBUS_TARG_MEM_WDAT, value);
    release_nic();
    return HardwareError::None;
}

bool PcieTransport::radio_enabled() const
{
    if (!valid_io()) return false;
    uint32_t value = read_csr(CSR_GP_CNTRL);
    return !unreadable_register(value) && (value & CSR_GP_CNTRL_REG_FLAG_HW_RF_KILL_SW);
}

HardwareError PcieTransport::stop()
{
    if (!valid_io()) return HardwareError::InvalidArgument;
    write_csr(CSR_INT_MASK, 0);
    if (!powered_) return HardwareError::None;
    const uint32_t control = read_csr(CSR_GP_CNTRL);
    const uint32_t reset = read_csr(CSR_RESET);
    if (unreadable_register(control) || unreadable_register(reset)) return HardwareError::DeviceGone;
    write_csr(CSR_GP_CNTRL, control & ~CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
    nic_depth_ = 0;
    write_csr(CSR_RESET, reset | CSR_RESET_REG_FLAG_STOP_MASTER);
    auto error = poll(CSR_RESET, CSR_RESET_REG_FLAG_MASTER_DISABLED, CSR_RESET_REG_FLAG_MASTER_DISABLED,
                      100, HardwareError::MasterStopTimeout);
    if (error != HardwareError::None) return error;
    set_bits(CSR_RESET, CSR_RESET_REG_FLAG_SW_RESET);
    io_.delay_us(io_.context, 5000);
    clear_bits(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
    read_csr(CSR_GP_CNTRL);
    powered_ = false;
    return HardwareError::None;
}

const char *hardware_error_string(HardwareError error)
{
    switch (error)
    {
    case HardwareError::None: return "ok";
    case HardwareError::InvalidArgument: return "invalid register operation";
    case HardwareError::InvalidState: return "invalid power state";
    case HardwareError::DeviceGone: return "PCIe device is unavailable";
    case HardwareError::OwnershipTimeout: return "NIC ownership timeout";
    case HardwareError::ClockTimeout: return "MAC clock timeout";
    case HardwareError::AccessTimeout: return "MAC access timeout";
    case HardwareError::MasterStopTimeout: return "DMA master stop timeout; buffers remain pinned";
    }
    return "unknown hardware error";
}
}
