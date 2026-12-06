// SPDX-License-Identifier: Apache-2.0
#include "../kmod/wifi/pcie.h"
#include <cassert>
#include <cstdio>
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
        assert(a.registers[CSR_MBOX_SET_REG / 4] & CSR_MBOX_SET_REG_OS_ALIVE);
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
