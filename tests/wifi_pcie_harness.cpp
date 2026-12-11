// SPDX-License-Identifier: Apache-2.0
#include "../kmod/wifi/pcie.h"
#include <cassert>
#include <cstdio>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

#define BIT(n) (uint32_t(1) << (n))
#include "../kmod/wifi/upstream/iwl-csr.h"

using namespace wifi;

struct Adapter
{
    uint32_t registers[0x1000 / 4] = {};
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    uint64_t clock = 0, delayed = 0;
    unsigned resets = 0;
    bool ownership = true, clock_ready = true, sleeping = false;
    bool master_stops = true, gone = false, frozen_clock = false;
};

struct PciConfig
{
    using Address = std::tuple<unsigned, unsigned, unsigned, unsigned>;
    std::map<Address, uint32_t> registers;
    std::vector<Address> writes;
    bool deny_master = false;

    static Address key(PciLocation at, uint32_t offset) { return {at.bus, at.slot, at.function, offset}; }

    void bridge(PciLocation at, uint8_t secondary, uint8_t subordinate, uint32_t command)
    {
        registers[key(at, 0)] = 0x9d128086U;
        registers[key(at, 0x04)] = command;
        registers[key(at, 0x08)] = 0x060400f1U;
        registers[key(at, 0x0c)] = 0x00010000U;
        registers[key(at, 0x18)] = (uint32_t(subordinate) << 16) | (uint32_t(secondary) << 8) | at.bus;
    }

    static uint32_t read(void *context, PciLocation at, uint32_t offset)
    {
        const auto &regs = static_cast<const PciConfig *>(context)->registers;
        auto it = regs.find(key(at, offset));
        return it != regs.end() ? it->second : 0xffffffffU;
    }

    static void write(void *context, PciLocation at, uint32_t offset, uint32_t value)
    {
        auto &cfg = *static_cast<PciConfig *>(context);
        assert(offset == 4);
        const auto address = key(at, offset);
        auto &reg = cfg.registers.at(address);
        cfg.writes.push_back(address);
        // Real PCI Status is write-one-to-clear; preserve the initial error evidence.
        reg = (reg & ~value & 0xffff0000U) | (value & (cfg.deny_master ? 0xfffbU : 0xffffU));
    }
};

static void check_bridge_path()
{
    PciConfig cfg;
    const PciLocation root = {0, 28, 3}, sibling = {0, 28, 0}, branch = {2, 4, 0}, unrelated = {2, 3, 0};
    constexpr uint32_t COMMAND = 4;
    cfg.bridge(root, 2, 8, 0x20100002U);
    cfg.bridge(sibling, 1, 1, 0x00100002U);
    cfg.registers[PciConfig::key(sibling, 0x0c)] |= 0x00800000;
    cfg.bridge(branch, 4, 5, 0x00100006U);
    cfg.bridge(unrelated, 3, 3, 0x00100002U);
    const PciConfigIo io = {&cfg, PciConfig::read, PciConfig::write};
    PciBridgePath path = {};
    assert(find_pci_bridge_path(io, 4, path) && path.count == 2);
    assert(PciConfig::key(path.hops[0], COMMAND) == PciConfig::key(root, COMMAND));
    assert(PciConfig::key(path.hops[1], COMMAND) == PciConfig::key(branch, COMMAND));
    uint32_t before, after;
    assert(enable_pci_bridge_master(io, path.hops[0], before, after));
    assert(before == 0x20100002U && after == 0x20100006U);
    assert(enable_pci_bridge_master(io, path.hops[1], before, after) && before == after);
    assert(cfg.writes.size() == 1 && cfg.writes[0] == PciConfig::key(root, COMMAND));
    assert(find_pci_bridge_path(io, 0, path) && path.count == 0);
    assert(!find_pci_bridge_path(io, 9, path) && path.count == 0);
    cfg.bridge({0, 29, 0}, 3, 4, 0x00100002U);
    assert(!find_pci_bridge_path(io, 4, path) && path.count == 0 && cfg.writes.size() == 1);
    cfg.deny_master = true;
    assert(!enable_pci_bridge_master(io, sibling, before, after) && before == after);
}

static uint32_t read(void *context, uint32_t address)
{
    auto &a = *static_cast<Adapter *>(context);
    assert(address < sizeof(a.registers) && !(address & 3));
    if (a.gone) return 0xffffffffU;
    uint32_t value = a.registers[address / 4];
    if (address == CSR_GP_CNTRL)
    {
        if (a.clock_ready && (value & CSR_GP_CNTRL_REG_FLAG_INIT_DONE))
            value |= CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY;
        else value &= ~CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY;
        if (a.sleeping) value |= CSR_GP_CNTRL_REG_FLAG_GOING_TO_SLEEP;
        else value &= ~CSR_GP_CNTRL_REG_FLAG_GOING_TO_SLEEP;
    }
    if (address == CSR_RESET && (value & CSR_RESET_REG_FLAG_STOP_MASTER) && a.master_stops)
        value |= CSR_RESET_REG_FLAG_MASTER_DISABLED;
    if (address == HBUS_TARG_PRPH_RDAT || address == HBUS_TARG_MEM_RDAT)
    {
        assert(a.registers[CSR_GP_CNTRL / 4] & CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
        assert(a.clock_ready && !a.sleeping);
        return 0x37195abc;
    }
    return value;
}

static void write(void *context, uint32_t address, uint32_t value)
{
    auto &a = *static_cast<Adapter *>(context);
    assert(address < sizeof(a.registers) && !(address & 3));
    a.writes.emplace_back(address, value);
    a.registers[address / 4] = value;
    if (address == CSR_HW_IF_CONFIG_REG && !a.ownership)
        a.registers[address / 4] &= ~CSR_HW_IF_CONFIG_REG_BIT_NIC_READY;
    if (address == CSR_RESET && (value & CSR_RESET_REG_FLAG_SW_RESET))
    {
        ++a.resets;
        a.registers[CSR_GP_CNTRL / 4] &= CSR_GP_CNTRL_REG_FLAG_HW_RF_KILL_SW;
        a.registers[CSR_RESET / 4] = 0;
        a.registers[CSR_HW_IF_CONFIG_REG / 4] &= ~CSR_HW_IF_CONFIG_REG_BIT_NIC_READY;
        a.registers[CSR_MBOX_SET_REG / 4] &= ~CSR_MBOX_SET_REG_OS_ALIVE;
    }
    if (address >= HBUS_TARG_PRPH_WADDR && address <= HBUS_TARG_PRPH_RDAT)
        assert(a.registers[CSR_GP_CNTRL / 4] & CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
}

static void delay(void *context, uint32_t us)
{
    auto &a = *static_cast<Adapter *>(context);
    a.delayed += us;
    if (!a.frozen_clock) a.clock += us;
}

static uint64_t now(void *context)
{
    return static_cast<Adapter *>(context)->clock;
}

static RegisterIo io(Adapter &adapter)
{
    return {&adapter, read, write, delay, now};
}

int main()
{
    check_bridge_path();
    for (uint16_t id : {uint16_t(0x24f3), uint16_t(0x2723), uint16_t(0x2725)})
    {
        Adapter a;
        a.registers[CSR_GP_CNTRL / 4] = CSR_GP_CNTRL_REG_FLAG_HW_RF_KILL_SW;
        const Model &model = *find_model(0x8086, id);
        PcieTransport transport(model, io(a));
        uint32_t value = 0;
        assert(transport.read_peripheral(0xa03000, &value) == HardwareError::InvalidState);
        assert(transport.initialize() == HardwareError::None && a.resets == 1);
        assert(transport.initialize() == HardwareError::InvalidState && a.resets == 1);
        assert(a.registers[CSR_GIO_REG / 4] & CSR_GIO_REG_VAL_L0S_DISABLED);
        if (id == 0x24f3)
        {
            assert(a.registers[CSR_HW_IF_CONFIG_REG / 4] & CSR_HW_IF_CONFIG_REG_BIT_NIC_READY);
            assert(a.registers[CSR_MBOX_SET_REG / 4] & CSR_MBOX_SET_REG_OS_ALIVE);
        }
        assert(a.delayed == (model.bisr_workaround ? 7200U : 5000U + (id == 0x24f3 ? 2U : 0U)));
        assert(transport.radio_enabled());
        assert(transport.acquire_nic() == HardwareError::None);
        assert(transport.acquire_nic() == HardwareError::None);
        assert(transport.read_peripheral(0xa03000, &value) == HardwareError::None && value == 0x37195abc);
        uint32_t mask = id == 0x2725 ? 0xffffff : 0xfffff;
        assert(a.registers[HBUS_TARG_PRPH_RADDR / 4] == ((0xa03000 & mask) | (3U << 24)));
        assert(transport.write_peripheral(0xa03004, 0x12345678) == HardwareError::None);
        assert(a.registers[HBUS_TARG_PRPH_WDAT / 4] == 0x12345678);
        assert(transport.read_sram(0x800000, &value) == HardwareError::None && value == 0x37195abc);
        assert(transport.write_sram(0x800004, 0xabcddcba) == HardwareError::None);
        transport.release_nic();
        assert(a.registers[CSR_GP_CNTRL / 4] & CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
        transport.release_nic();
        assert(!(a.registers[CSR_GP_CNTRL / 4] & CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ));
        assert(transport.read_peripheral(1, &value) == HardwareError::InvalidArgument);
        assert(transport.read_peripheral(0x1000000, &value) == HardwareError::InvalidArgument);
        assert(transport.read_sram(0x1000, nullptr) == HardwareError::InvalidArgument);
        a.sleeping = true;
        size_t writes_before = a.writes.size();
        assert(transport.read_peripheral(0xa03000, &value) == HardwareError::AccessTimeout);
        for (size_t i = writes_before; i < a.writes.size(); ++i)
            assert(a.writes[i].first != HBUS_TARG_PRPH_RADDR);
        assert(!(a.registers[CSR_GP_CNTRL / 4] & CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ));
        a.sleeping = false;
        a.master_stops = false;
        assert(transport.stop() == HardwareError::MasterStopTimeout && a.resets == 1);
        a.master_stops = true;
        assert(transport.stop() == HardwareError::None && a.resets == 2);
        assert(transport.acquire_nic() == HardwareError::InvalidState);
        assert(transport.initialize() == HardwareError::None && a.resets == 3);
        assert(transport.stop() == HardwareError::None && a.resets == 4);
    }
    const Model &model = *find_model(0x8086, 0x24f3);
    Adapter a;
    a.ownership = false;
    a.frozen_clock = true;
    PcieTransport busy(model, io(a));
    assert(busy.initialize() == HardwareError::OwnershipTimeout && a.resets == 0 && a.delayed < 3000000);
    Adapter b;
    b.clock_ready = false;
    PcieTransport clock_failure(model, io(b));
    assert(clock_failure.initialize() == HardwareError::ClockTimeout && b.delayed < 40000);
    assert(clock_failure.stop() == HardwareError::None);
    Adapter c;
    c.gone = true;
    PcieTransport gone(model, io(c));
    assert(gone.initialize() == HardwareError::DeviceGone && c.resets == 0 && !gone.radio_enabled());
    PcieTransport invalid(model, {});
    assert(invalid.initialize() == HardwareError::InvalidArgument && invalid.stop() == HardwareError::InvalidArgument);
    assert(!find_model(0x8086, 0x24f3, 0));
    std::puts("PCIe power, register windows, RF-kill, finite waits and DMA-stop ownership: ok");
    return 0;
}
