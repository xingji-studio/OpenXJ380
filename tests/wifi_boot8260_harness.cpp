// SPDX-License-Identifier: Apache-2.0
#include "../kmod/wifi/scan8260.h"
#include "../kmod/wifi/station8260.h"
#include "../kmod/wifi/upstream/iwm-registers.h"
#define BIT(n) (uint32_t(1) << (n))
#include "../kmod/wifi/upstream/iwl-csr.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <vector>

namespace protocol
{
using u8 = uint8_t;
using __le16 = uint16_t;
using __le32 = uint32_t;
using __le64 = uint64_t;
#define __packed __attribute__((packed))
#include "../kmod/wifi/upstream/fw/api/alive.h"
#undef __packed
}

using namespace wifi;

struct Transfer
{
    uint32_t address;
    std::vector<uint8_t> data;
    bool extended;
};

enum class CommandMode { Echo, Unrelated, Rejected, Silent };
enum class FrameMode { Success, RetryLimit, BadSequence, Silent };
enum class BootFault
{
    None,
    DmaDuringTransfer,
    FirmwareDuringTransfer,
    FirmwareAfterCommit,
    UnreadableAfterCommit,
    DmaBeforeTransfer,
    CsrDmaDuringTransfer,
};

struct Adapter
{
    uint32_t registers[0x2000 / 4] = {};
    std::map<uint64_t, DmaBuffer> allocations;
    std::map<uint32_t, uint32_t> peripheral;
    std::vector<Transfer> transfers;
    uint64_t next_physical = 0x100000, clock = 0;
    int fail_allocation = -1;
    unsigned allocation_count = 0, resets = 0, callbacks = 0, rx_slot = 0, command_writes = 0;
    bool master_stops = true, rx_idle = true, transfer_completes = true;
    BootFault boot_fault = BootFault::None;
    bool emit_alive = true, malformed = false, reject = false, invalid_dma = false;
    bool emulate_commands = false, byte_count_dwords = false;
    CommandMode command_mode = CommandMode::Echo;
    FrameMode frame_mode = FrameMode::Success;
    unsigned frame_writes = 0;
    uint32_t frame_delay_us = 0, frame_reply_doorbell = 0;
    uint64_t frame_reply_due = 0;
    uint8_t expected_station = 3;
    bool station_queue = false;
    uint64_t published_frame = 0;
    uint64_t published_firmware = 0;
    std::vector<uint8_t> expected_frame;
    std::vector<uint8_t> expected_command;
    void (*firmware_command)(Adapter &, uint16_t id, uint16_t sequence, const uint8_t *data, size_t bytes) = nullptr;
    void (*firmware_frame)(Adapter &, const uint8_t *frame, size_t bytes) = nullptr;
    void *firmware_context = nullptr;
    std::vector<uint64_t> published_paging;
    bool dma_stopped = true;

    ~Adapter() { assert(allocations.empty()); }

    DmaBuffer &memory(uint64_t physical)
    {
        auto it = allocations.find(physical);
        assert(it != allocations.end());
        return it->second;
    }

    uint32_t *descriptors()
    {
        return static_cast<uint32_t *>(memory(uint64_t(registers[IWM_FH_RSCSR_CHNL0_RBDCB_BASE_REG / 4]) << 8).data);
    }

    void notify(unsigned slot, uint16_t id, const void *body, uint32_t bytes, uint16_t sequence = 0x8000)
    {
        auto *packet = static_cast<uint8_t *>(memory(uint64_t(descriptors()[slot]) << 8).data);
        uint32_t length = malformed ? 4095 : bytes + 4;
        std::memset(packet, 0, 4096);
        std::memcpy(packet, &length, 4);
        packet[4] = uint8_t(id);
        packet[5] = uint8_t(id >> 8);
        packet[6] = uint8_t(sequence);
        packet[7] = uint8_t(sequence >> 8);
        if (bytes) std::memcpy(packet + 8, body, bytes);
        auto *status = static_cast<uint16_t *>(memory(uint64_t(registers[IWM_FH_RSCSR_CHNL0_STTS_WPTR_REG / 4]) << 4).data);
        rx_slot = (slot + 1) & 255;
        *status = uint16_t(rx_slot);
        registers[IWM_CSR_INT / 4] |= CSR_INT_BIT_SW_RX;
    }

    void alive()
    {
        dma_stopped = false;
        protocol::iwl_alive_ntf_v3 reply = {};
        reply.status = reject ? 0xdead : 0xcafe;
        reply.lmac_data.ucode_major = 36;
        reply.lmac_data.ucode_minor = 0xabcdef01;
        reply.lmac_data.dbg_ptrs.scd_base_ptr = 0x123400;
        reply.lmac_data.dbg_ptrs.error_event_table_ptr = 0x456700;
        reply.umac_data.dbg_ptrs.error_info_addr = 0x789000;
        peripheral[IWM_SCD_SRAM_BASE_ADDR & 0xfffff] = reply.lmac_data.dbg_ptrs.scd_base_ptr;
        notify(0, IWM_ALIVE, &reply, sizeof(reply));
    }

    void command(uint32_t doorbell)
    {
        // The queue index one behind the submitted write pointer owns this command.
        unsigned index = (doorbell - 1) & 255;
        unsigned qid = doorbell >> 8;
        ++command_writes;
        const auto *ring = static_cast<const uint8_t *>(
            memory(uint64_t(registers[IWM_FH_MEM_CBBC_QUEUE(qid) / 4]) << 8).data);
        const uint8_t *tfd = ring + 128 * index;
        assert(tfd[0] == 0 && tfd[1] == 0 && tfd[2] == 0 && tfd[3] == 1);
        uint32_t physical;
        uint16_t length;
        std::memcpy(&physical, tfd + 4, 4);
        std::memcpy(&length, tfd + 8, 2);
        const auto *command = static_cast<const uint8_t *>(memory(physical).data);
        assert(!(length & 15) && (length >> 4) >= 4);
        size_t bytes = length >> 4;
        assert(command[2] == index && command[3] == qid);
        const auto *counts = static_cast<const uint16_t *>(
            memory(uint64_t(peripheral[IWM_SCD_DRAM_BASE_ADDR & 0xfffff]) << 10).data) + 320 * qid;
        assert(counts[index] == (byte_count_dwords ? 2 : 8));
        if (index < 64) assert(counts[256 + index] == counts[index]);
        uint16_t sequence = uint16_t(qid * 256 + index);
        uint16_t id = uint16_t(command[0] | uint16_t(command[1]) << 8);
        if (firmware_command)
        {
            size_t header = command[1] ? 8 : 4;
            assert(bytes >= header);
            if (header == 8) assert(size_t(command[4] | (unsigned(command[5]) << 8)) == bytes - header);
            firmware_command(*this, id, sequence, command + header, bytes - header);
            return;
        }
        assert(bytes == expected_command.size() && std::memcmp(command, expected_command.data(), bytes) == 0);
        uint32_t payload = 0x1234abcd;
        if (command_mode == CommandMode::Silent) return;
        if (command_mode == CommandMode::Unrelated)
        {
            // Neither an unrelated command sequence nor an unsolicited
            // notification with the same command ID may finish a command.
            notify(rx_slot, 0x27a, &payload, sizeof(payload), sequence ^ 0x01);
            notify(rx_slot, id, nullptr, 0, sequence | 0x8000);
        }
        if (command_mode == CommandMode::Rejected) id |= 0x4000;
        notify(rx_slot, id, &payload, sizeof(payload), sequence);
    }

    void send_frame_reply(uint32_t doorbell)
    {
        const unsigned index = (doorbell - 1) & 255;
        uint8_t reply[44] = {1};
        reply[36] = frame_mode == FrameMode::RetryLimit ? 0x82 : 1;
        reply[40] = uint8_t(doorbell + (frame_mode == FrameMode::BadSequence));
        uint16_t sequence = uint16_t((5 << 8) | index);
        notify(rx_slot, 0x1c, reply, sizeof(reply), sequence | 0x8000); // Unsolicited.
        notify(rx_slot, 0x1c, reply, sizeof(reply), sequence ^ 1); // Different ring slot.
        notify(rx_slot, 0x1c, reply, sizeof(reply), sequence);
    }

    void send_frame(uint32_t doorbell)
    {
        const unsigned index = (doorbell - 1) & 255;
        assert((doorbell >> 8) == 5 && index == (frame_writes++ & 255));
        const auto *ring = static_cast<const uint8_t *>(
            memory(uint64_t(registers[IWM_FH_MEM_CBBC_QUEUE(5) / 4]) << 8).data);
        const auto *tfd = ring + 128 * index;
        assert(tfd[3] == 3);
        uint32_t address, segment;
        uint16_t length, count;
        std::memcpy(&address, tfd + 4, 4);
        std::memcpy(&length, tfd + 8, 2);
        assert(length == 16 * 16);
        std::memcpy(&segment, tfd + 10, 4);
        std::memcpy(&length, tfd + 14, 2);
        assert(segment == address + 16 && length == 68 * 16);
        std::memcpy(&segment, tfd + 16, 4);
        std::memcpy(&length, tfd + 20, 2);
        assert(segment == address + 84);
        const uint16_t payload = length;

        published_frame = address;
        auto *command = static_cast<uint8_t *>(memory(address).data);
        const uint8_t header[] = {0x1c, 0, uint8_t(index), 5};
        assert(std::memcmp(command, header, sizeof(header)) == 0);
        std::memcpy(&segment, command + 48, 4);
        assert(segment == address + 12 && !command[52]);
        const bool management = !(command[60] & 0x0c);
        assert(command[20] == expected_station && command[21] == 0 && command[55] == (management ? 8 : 0));
        std::memcpy(&length, command + 4, 2);
        assert(length >= 24 && payload == (length - 24) * 16);
        if (!firmware_frame)
            assert(length == expected_frame.size() && std::memcmp(command + 60, expected_frame.data(), length) == 0);
        auto *counts = static_cast<const uint16_t *>(
            memory(uint64_t(peripheral[IWM_SCD_DRAM_BASE_ADDR & 0xfffff]) << 10).data) + 320 * 5;
        count = uint16_t((expected_station << 12) | (byte_count_dwords ? (length + 11) / 4 : length + 8));
        assert(counts[index] == count && (index >= 64 || counts[256 + index] == count));

        if (frame_mode == FrameMode::Silent) return;
        if (frame_delay_us)
        {
            assert(!frame_reply_due);
            frame_reply_doorbell = doorbell;
            frame_reply_due = clock + frame_delay_us;
        }
        else send_frame_reply(doorbell);
        if (firmware_frame) firmware_frame(*this, command + 60, length);
    }
};

static bool allocate(void *context, size_t bytes, size_t alignment, uint64_t maximum, DmaBuffer *out)
{
    auto &a = *static_cast<Adapter *>(context);
    if (int(a.allocation_count++) == a.fail_allocation) return false;
    void *data = nullptr;
    assert(posix_memalign(&data, alignment, bytes) == 0);
    uint64_t physical = a.invalid_dma ? 0xfffffff0ULL : a.next_physical;
    a.next_physical += (bytes + 4095) & ~size_t(4095);
    assert(maximum == 0xffffffffULL);
    *out = {data, physical, bytes};
    assert(a.allocations.emplace(physical, *out).second);
    return true;
}

static void release(void *context, DmaBuffer *buffer)
{
    auto &a = *static_cast<Adapter *>(context);
    if (buffer->physical == a.published_frame || buffer->physical == a.published_firmware) assert(a.dma_stopped);
    for (uint64_t address : a.published_paging)
        if (address == buffer->physical) assert(a.dma_stopped);
    assert(a.allocations.erase(buffer->physical) == 1);
    std::free(buffer->data);
    *buffer = {};
}

static uint32_t read(void *context, uint32_t address)
{
    auto &a = *static_cast<Adapter *>(context);
    assert(address < sizeof(a.registers) && !(address & 3));
    uint32_t value = a.registers[address / 4];
    if (address == CSR_GP_CNTRL && (value & CSR_GP_CNTRL_REG_FLAG_INIT_DONE))
        value |= CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY;
    if (address == CSR_RESET && (value & CSR_RESET_REG_FLAG_STOP_MASTER) && a.master_stops)
    {
        value |= CSR_RESET_REG_FLAG_MASTER_DISABLED;
        a.dma_stopped = true;
    }
    if (address == IWM_FH_MEM_RSSR_RX_STATUS_REG && a.rx_idle) value |= IWM_FH_RSSR_CHNL0_RX_STATUS_CHNL_IDLE;
    if (address == HBUS_TARG_PRPH_RDAT) value = a.peripheral[a.registers[HBUS_TARG_PRPH_RADDR / 4] & 0x00ffffff];
    return value;
}

static void write(void *context, uint32_t address, uint32_t value)
{
    auto &a = *static_cast<Adapter *>(context);
    assert(address < sizeof(a.registers) && !(address & 3));
    if (address == IWM_CSR_INT || address == IWM_CSR_FH_INT_STATUS)
    {
        a.registers[address / 4] &= ~value;
        return;
    }
    a.registers[address / 4] = value;
    if (address == CSR_RESET && (value & CSR_RESET_REG_FLAG_SW_RESET))
    {
        ++a.resets;
        a.registers[CSR_RESET / 4] = 0;
        a.registers[CSR_GP_CNTRL / 4] = CSR_GP_CNTRL_REG_FLAG_HW_RF_KILL_SW;
        a.registers[IWM_FH_UCODE_LOAD_STATUS / 4] = 0;
    }
    if (address == HBUS_TARG_PRPH_WDAT)
    {
        assert(a.registers[CSR_GP_CNTRL / 4] & CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
        const auto reg = a.registers[HBUS_TARG_PRPH_WADDR / 4] & 0xffffff;
        a.peripheral[reg] = value;
        if (reg == IWM_RELEASE_CPU_RESET && a.boot_fault == BootFault::DmaBeforeTransfer)
            a.registers[IWM_CSR_INT / 4] |= IWM_CSR_INT_BIT_HW_ERR;
    }
    if (address == IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL) &&
        (value & IWM_FH_TCSR_TX_CONFIG_REG_VAL_CIRQ_HOST_ENDTFD))
    {
        assert(a.registers[IWM_CSR_INT_MASK / 4] & IWM_CSR_INT_BIT_FH_TX);
        uint32_t control = a.registers[IWM_FH_TFDIB_CTRL1_REG(IWM_FH_SRVC_CHNL) / 4];
        uint32_t bytes = control & 0xfffff;
        uint64_t physical = a.registers[IWM_FH_TFDIB_CTRL0_REG(IWM_FH_SRVC_CHNL) / 4];
        physical |= uint64_t(control >> IWM_FH_MEM_TFDIB_REG1_ADDR_BITSHIFT) << 32;
        const DmaBuffer &buffer = a.memory(physical);
        a.published_firmware = physical;
        a.dma_stopped = false;
        assert(bytes > 0 && bytes <= buffer.bytes);
        const auto *data = static_cast<const uint8_t *>(buffer.data);
        bool extended = a.peripheral[IWM_LMPM_CHICK & 0xfffff] & IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE;
        a.transfers.push_back({a.registers[IWM_FH_SRVC_CHNL_SRAM_ADDR_REG(IWM_FH_SRVC_CHNL) / 4],
                               std::vector<uint8_t>(data, data + bytes), extended});
        if (a.boot_fault == BootFault::DmaDuringTransfer)
            a.registers[IWM_CSR_FH_INT_STATUS / 4] |= IWM_CSR_FH_INT_BIT_ERR;
        else if (a.boot_fault == BootFault::CsrDmaDuringTransfer)
        {
            // Real 8260 R1 trace: CSR hardware error, FH interrupt still zero.
            a.registers[IWM_CSR_INT / 4] |= IWM_CSR_INT_BIT_HW_ERR;
            a.registers[IWM_FH_TSSR_TX_ERROR_REG / 4] = 0x40000000;
        }
        else if (a.boot_fault == BootFault::FirmwareDuringTransfer)
            a.registers[IWM_CSR_INT / 4] |= IWM_CSR_INT_BIT_SW_ERR;
        else if (a.transfer_completes) a.registers[IWM_CSR_INT / 4] |= IWM_CSR_INT_BIT_FH_TX;
    }
    if (address == IWM_FH_UCODE_LOAD_STATUS && value == 0xffffffffU)
    {
        assert((a.registers[IWM_CSR_INT_MASK / 4] & (IWM_CSR_INT_BIT_ALIVE | IWM_CSR_INT_BIT_FH_RX)) ==
               (IWM_CSR_INT_BIT_ALIVE | IWM_CSR_INT_BIT_FH_RX));
        if (a.boot_fault == BootFault::FirmwareAfterCommit)
            a.registers[IWM_CSR_INT / 4] |= IWM_CSR_INT_BIT_SW_ERR;
        else if (a.boot_fault == BootFault::UnreadableAfterCommit)
            a.registers[IWM_CSR_INT / 4] = 0xa5a5a5a0U;
        else if (a.emit_alive) a.alive();
    }
    if (address == IWM_HBUS_TARG_WRPTR && a.emulate_commands)
    {
        if ((value >> 8) == 5)
        {
            if (a.station_queue) a.send_frame(value);
            else assert(!(value & 255));
        }
        else if (!a.firmware_command || (value & 255)) a.command(value);
    }
}

static void delay(void *context, uint32_t microseconds)
{
    auto &a = *static_cast<Adapter *>(context);
    a.clock += microseconds;
    if (a.frame_reply_due && a.clock >= a.frame_reply_due)
    {
        a.frame_reply_due = 0;
        a.send_frame_reply(a.frame_reply_doorbell);
    }
}

static uint64_t now(void *context)
{
    return static_cast<Adapter *>(context)->clock;
}

static void notification(void *context, const RxNotification &packet)
{
    auto &a = *static_cast<Adapter *>(context);
    ++a.callbacks;
    if (packet.id == IWM_ALIVE) assert(packet.bytes == sizeof(protocol::iwl_alive_ntf_v3));
    else if (packet.id == 0x27a)
    {
        assert(packet.id == 0x27a && packet.bytes == 4);
        uint32_t value;
        std::memcpy(&value, packet.data, sizeof(value));
        assert(value == 0x1234abcd);
    }
    else assert(packet.id == 0x016c && packet.bytes == 0 && (packet.sequence & 0x8000));
}

static FirmwareView image(const std::vector<uint8_t> &first, const std::vector<uint8_t> &second)
{
    FirmwareView view = {};
    view.cpus = 2;
    view.version = 36;
    view.images[1].count = 4;
    view.images[1].sections[0] = {0, uint32_t(first.size()), first.data()};
    view.images[1].sections[1] = {CPU_SEPARATOR, 0, nullptr};
    view.images[1].sections[2] = {0x80458000, uint32_t(second.size()), second.data()};
    view.images[1].sections[3] = {PAGING_SEPARATOR, 0, nullptr};
    return view;
}

static void check_silicon(const FirmwareView &view, const Model &model)
{
    for (uint32_t aux : {0x01000000U, 0x03000000U})
    {
        Adapter a;
        a.registers[IWM_CSR_HW_REV / 4] = 0x231U;
        a.registers[IWM_CSR_HW_IF_CONFIG_REG / 4] = IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_DASH;
        a.peripheral[IWM_AUX_MISC_REG & 0xfffffU] = aux;
        a.peripheral[IWM_WFPM_CTRL_REG & 0xfffffU] = 0x10;
        PcieTransport transport(model, {&a, read, write, delay, now});
        Boot8260 boot(transport, {&a, allocate, release});
        assert(boot.boot(view, ImageType::Init) == BootError::None);
        const unsigned expected = aux == 0x03000000U ? 2 : 1;
        const uint32_t interface = a.registers[IWM_CSR_HW_IF_CONFIG_REG / 4];
        assert(((interface & IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_STEP) >> IWM_CSR_HW_IF_CONFIG_REG_POS_MAC_STEP) ==
               expected);
        assert(!(interface & IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_DASH));
        assert(a.peripheral[IWM_WFPM_CTRL_REG & 0xfffffU] == 0x80000010U);
        assert(boot.progress().revision == 0x231U && boot.progress().aux_misc == aux);
        assert(boot.progress().mac_step == expected && boot.progress().stage == BootStage8260::Ready);
        assert(boot.shutdown() == HardwareError::None);
    }
}

static void check_commands(FirmwareView view, const Model &model, bool dqa)
{
    Adapter a;
    a.byte_count_dwords = dqa;
    unsigned qid = dqa ? 0 : 9;
    if (dqa)
    {
        view.capabilities[IWM_UCODE_TLV_CAPA_DQA_SUPPORT / 32] = 1U << (IWM_UCODE_TLV_CAPA_DQA_SUPPORT % 32);
        view.flags |= IWM_UCODE_TLV_FLAGS_DW_BC_TABLE;
    }
    PcieTransport transport(model, {&a, read, write, delay, now});
    Boot8260 boot(transport, {&a, allocate, release});
    boot.set_rx_handler(notification, &a);
    assert(boot.send_command(0x88, nullptr, 0) == BootError::InvalidState);
    assert(boot.boot(view, ImageType::Init) == BootError::None);
    assert(boot.start_commands(view) == BootError::None);
    assert(a.peripheral[IWM_SCD_EN_CTRL & 0xfffff] == (1U << qid));
    assert(a.peripheral[IWM_SCD_TXFACT & 0xfffff] == 0xff);
    assert(a.registers[IWM_HBUS_TARG_WRPTR / 4] == qid << 8);
    assert(boot.start_commands(view) == BootError::InvalidState);
    assert(boot.send_command(0x88, nullptr, 1) == BootError::InvalidArgument);
    a.emulate_commands = true;
    for (unsigned i = 0; i < 260; ++i)
    {
        const uint8_t payload[] = {17, 42, 255};
        bool wide = i & 1;
        a.expected_command = {uint8_t(wide ? 0x6c : 0x88), uint8_t(wide), uint8_t(i), uint8_t(qid)};
        if (wide) a.expected_command.insert(a.expected_command.end(), {3, 0, 0, 2});
        a.expected_command.insert(a.expected_command.end(), payload, payload + sizeof(payload));
        uint32_t response = 0;
        CommandReply reply = {&response, i == 2 ? 1U : sizeof(response)};
        a.command_mode = i == 1 ? CommandMode::Unrelated : (i == 3 ? CommandMode::Rejected : CommandMode::Echo);
        BootError expected = i == 2 ? BootError::ResponseTooLarge :
                             (i == 3 ? BootError::CommandRejected : BootError::None);
        assert(boot.send_command(wide ? 0x2016c : 0x88, payload, sizeof(payload), &reply) == expected);
        if (expected == BootError::None) assert(reply.bytes == 4 && response == 0x1234abcd);
        else assert(reply.bytes == 0 && response == 0);
    }
    assert(a.callbacks == 3 && a.command_writes == 260);
    a.command_mode = CommandMode::Silent;
    a.expected_command = {0x88, 0, 4, uint8_t(qid)};
    assert(boot.send_command(0x88, nullptr, 0) == BootError::CommandTimeout);
    assert(boot.send_command(0x88, nullptr, 0) == BootError::InvalidState);
    a.master_stops = false;
    const auto owned = a.allocations.size();
    assert(boot.shutdown() == HardwareError::MasterStopTimeout && a.allocations.size() == owned);
    a.master_stops = true;
    assert(boot.shutdown() == HardwareError::None && a.allocations.empty());
}

static void check_tx(FirmwareView view, const Model &model, FrameMode terminal)
{
    Adapter a;
    view.capabilities[IWM_UCODE_TLV_CAPA_DQA_SUPPORT / 32] = 1U << (IWM_UCODE_TLV_CAPA_DQA_SUPPORT % 32);
    view.flags |= IWM_UCODE_TLV_FLAGS_DW_BC_TABLE;
    a.byte_count_dwords = true;
    PcieTransport transport(model, {&a, read, write, delay, now});
    Boot8260 boot(transport, {&a, allocate, release});
    assert(boot.start_station_tx(3) == BootError::InvalidState);
    assert(boot.boot(view, ImageType::Runtime) == BootError::InvalidArgument); // Only INIT in synthetic fixture.
    assert(boot.boot(view, ImageType::Init) == BootError::None);
    assert(boot.start_commands(view) == BootError::None);
    a.emulate_commands = true;
    a.expected_command = {0x1d, 0, 0, 0, 0, 3, 0, 5, 1, 0, 1, 64, 0, 0, 0, 0};
    assert(boot.start_station_tx(3) == BootError::None);
    assert(boot.start_station_tx(3) == BootError::InvalidState);
    a.station_queue = true;
    a.expected_frame.resize(33);
    a.expected_frame[0] = 0xb0; // Open System authentication.
    a.expected_frame[4] = 2;
    a.expected_frame[24] = 0x20;
    const auto send = [&] { return boot.send_frame(a.expected_frame.data(), a.expected_frame.size(), 0x420a); };
    assert(boot.send_frame(a.expected_frame.data(), 23, 0x420a) == BootError::InvalidArgument);
    for (unsigned i = 0; i < 260; ++i)
    {
        a.expected_frame[0] = i == 1 || i == 2 ? 0x08 : 0xb0;
        a.expected_frame.back() = uint8_t(i);
        a.frame_mode = i == 3 ? FrameMode::RetryLimit : FrameMode::Success;
        a.frame_delay_us = i == 1 ? 235 : i == 2 ? 2500 : 0;
        const uint64_t start = a.clock;
        assert(send() == (i == 3 ? BootError::TxRejected : BootError::None));
        if (i == 1) assert(a.clock - start >= a.frame_delay_us && a.clock - start < 1000);
        if (i == 2) assert(a.clock - start >= a.frame_delay_us);
    }
    a.frame_mode = terminal;
    assert(send() == (terminal == FrameMode::Silent ? BootError::TxTimeout : BootError::MalformedRx));
    assert(send() == BootError::InvalidState && a.frame_writes == 261);
    size_t pinned = a.allocations.size();
    a.master_stops = false;
    assert(boot.shutdown() == HardwareError::MasterStopTimeout && a.allocations.size() == pinned);
    a.master_stops = true;
    assert(boot.shutdown() == HardwareError::None && a.allocations.empty());
}

enum class MvmCase
{
    Normal,
    MacFallback,
    BadNvm,
    MissingCalibration,
    BadCalibration,
    BadMcc,
    ScanTimeout,
    ScanAborted,
};

enum class StationCase { None, Online, AuthDenied, AssocDenied, NoAuthReply, NoAssocReply, BindDenied, EventDenied };

struct StationFirmware
{
    const AccessPoint8260 &ap;
    const Nvm8260 &nvm;
    const FirmwareView &view;
    StationCase test;
    std::vector<uint16_t> commands;
    unsigned auth = 0, assoc = 0, data = 0;
};

struct MvmFirmware
{
    const FirmwareView &view;
    MvmCase test;
    unsigned images = 0;
    std::vector<uint16_t> init_commands, runtime_commands;
    std::vector<std::vector<uint8_t>> replay;
    unsigned scans = 0;
    StationFirmware *station = nullptr;
};

static const uint8_t calibration[][10] = {
    {1, 0, 2, 0, 0xf1, 0x9c},
    {2, 0, 2, 0, 0x9d, 0x99},
    {4, 0, 2, 0, 2, 0},
    {5, 0, 6, 0, 1, 0, 0, 0, 23, 0},
};

static uint16_t word(const uint8_t *data)
{
    return uint16_t(data[0] | unsigned(data[1]) << 8);
}

static uint32_t dword(const uint8_t *data)
{
    return word(data) | uint32_t(word(data + 2)) << 16;
}

static constexpr uint8_t test_rsn[] = {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 2, 0, 0};

static void station_command(Adapter &a, StationFirmware &station, uint16_t id, uint16_t sequence,
                            const uint8_t *data, size_t bytes)
{
    station.commands.push_back(id);
    const auto &ap = station.ap;
    switch (id)
    {
    case 0x08: // Select the scanned channel on the existing PHY context.
        assert(bytes == 36 && !dword(data) && dword(data + 4) == 2);
        assert(data[16] == 1 && data[17] == ap.channel && data[18] == 0);
        assert(dword(data + 20) == station.nvm.tx_antennas && dword(data + 24) == 0x1406);
        break;
    case 0x28: // MAC_CONTEXT_CMD: addresses, RX filter, and post-association timings.
        assert(bytes == 148 && !dword(data) && !dword(data + 12));
        assert(!std::memcmp(data + 16, station.nvm.mac, 6) && !std::memcmp(data + 24, ap.bssid, 6));
        assert(dword(data + 52) == 0x5c);
        if (station.commands.size() == 2)
            assert(dword(data + 4) == 1 && !dword(data + 100) && !dword(data + 136));
        else
        {
            assert(dword(data + 4) == 2 && dword(data + 100) == 1);
            assert(dword(data + 120) == 0xffffffffU / 100 && dword(data + 124) == 200);
            assert(dword(data + 132) == 10 && dword(data + 136) == 73);
        }
        break;
    case 0x2b: // Binding replies report status in their payload.
    {
        bool cdb = station.view.capabilities[1] & (1U << 7);
        assert(bytes == (cdb ? 28 : 24) && !dword(data) && dword(data + 4) == 1 && !dword(data + 8));
        assert(dword(data + 12) == 0xffffffffU && dword(data + 16) == 0xffffffffU && !dword(data + 20));
        const uint32_t status = station.test == StationCase::BindDenied;
        a.notify(a.rx_slot, id, &status, sizeof(status), sequence);
        return;
    }
    case 0x1d: // AP station's non-QoS TX queue.
    {
        const uint8_t queue[] = {0, 0, 0, 5, 1, 0, 1, 64, 0, 0, 0, 0};
        assert(bytes == sizeof(queue) && !std::memcmp(data, queue, bytes));
        a.station_queue = true;
        break;
    }
    case 0x18:
    {
        assert(bytes == (station.view.api[0] & (1U << 30) ? 48 : 44));
        assert(word(data + 2) == 0xffff && !dword(data + 4) && !std::memcmp(data + 8, ap.bssid, 6));
        assert(!data[16] && !data[35] && dword(data + 40) == 32);
        const uint32_t status = 1;
        a.notify(a.rx_slot, id, &status, sizeof(status), sequence);
        return;
    }
    case 0x29:
    {
        assert(bytes == 36 && !dword(data) && dword(data + 4) == 1 && !dword(data + 8));
        assert(dword(data + 16) == 50 && dword(data + 24) == 1 && dword(data + 28) == 1000 && data[32] == 1);
        const uint32_t event[] = {station.test == StationCase::EventDenied, 0, 42, 0};
        a.notify(a.rx_slot, id, event, sizeof(event), sequence);
        return;
    }
    case 0xd0:
        assert(bytes == 12 && dword(data) == 0x01000001 && !std::memcmp(data + 4, ap.bssid, 6));
        break;
    case 0x2c:
        assert(bytes == (station.view.api[1] & (1U << 6) ? 64 : 48));
        assert(!dword(data) && dword(data + 4) == 128);
        for (size_t i = bytes / 4; i < bytes; i += bytes / 4) assert(dword(data + i) == 0xffffffffU);
        break;
    default:
        assert(false);
    }
    a.notify(a.rx_slot, id, nullptr, 0, sequence);
}

static void station_response(Adapter &a, StationFirmware &station, uint8_t type, uint16_t status)
{
    uint8_t packet[4 + 30 + 4] = {30};
    uint8_t *frame = packet + 4;
    frame[0] = type;
    std::memcpy(frame + 4, station.nvm.mac, 6);
    std::memcpy(frame + 10, station.ap.bssid, 6);
    std::memcpy(frame + 16, station.ap.bssid, 6);
    if (type == 0xb0)
    {
        frame[26] = 2;
        frame[28] = uint8_t(status);
    }
    else if (type == 0x10)
    {
        frame[24] = 0x11;
        frame[26] = uint8_t(status);
        frame[28] = 73;
        frame[29] = 0xc0;
    }
    packet[34] = 3;
    if (type == 0xb0 || type == 0x10)
    {
        frame[15] ^= 1;
        if (!status) frame[type == 0xb0 ? 28 : 26] = 1;
        a.notify(a.rx_slot, 0xc1, packet, sizeof(packet)); // Not from our AP.
        frame[15] ^= 1;
        frame[type == 0xb0 ? 28 : 26] = uint8_t(status);
    }
    a.notify(a.rx_slot, 0xc1, packet, sizeof(packet));
}

static void station_frame(Adapter &a, const uint8_t *frame, size_t bytes);

static void scan_frames(Adapter &a, uint32_t uid, uint8_t status)
{
    uint8_t phy[72] = {};
    phy[1] = 24; // Configurable PHY data can extend beyond the fixed 68-byte header.
    phy[22] = 1;
    phy[28] = 47;
    phy[29] = 53;
    a.notify(a.rx_slot, 0xc0, phy, sizeof(phy));
    const uint8_t beacon[] = {
        0x80, 0x00, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0x02, 0x30, 0x31, 0x32, 0x33, 0x34, 0x02, 0x30, 0x31, 0x32, 0x33, 0x34, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 100, 0, 0x11, 0,
        0, 4, 't', 'e', 's', 't', 3, 1, 1, 48, 2, 1, 0,
        1, 4, 0x82, 0x84, 0x8b, 0x96, 5, 4, 0, 2, 0, 0,
    };
    uint8_t frame[sizeof(beacon) + 8] = {sizeof(beacon), 0, 0, 0};
    std::memcpy(frame + 4, beacon, sizeof(beacon));
    frame[sizeof(beacon) + 4] = 3;
    a.notify(a.rx_slot, 0xc1, frame, sizeof(frame)); // Valid beacon.
    frame[4] = 0x50;
    a.notify(a.rx_slot, 0xc1, frame, sizeof(frame)); // Same BSSID, probe response.
    frame[4 + 15] = frame[4 + 21] = 0x35;
    frame[sizeof(beacon) + 4] = 2;
    a.notify(a.rx_slot, 0xc1, frame, sizeof(frame)); // CRC error.
    frame[sizeof(beacon) + 4] = 3;
    a.notify(a.rx_slot, 0xc1, frame, sizeof(frame) - 1); // Truncated status.
    uint8_t invalid_ssid[sizeof(beacon) + 41] = {};
    constexpr uint16_t invalid_ssid_mpdu_bytes = sizeof(beacon) + 33;
    invalid_ssid[0] = uint8_t(invalid_ssid_mpdu_bytes);
    invalid_ssid[1] = uint8_t(invalid_ssid_mpdu_bytes >> 8);
    std::memcpy(invalid_ssid + 4, beacon, sizeof(beacon));
    invalid_ssid[4 + 37] = 33;
    invalid_ssid[4 + invalid_ssid_mpdu_bytes] = 3;
    a.notify(a.rx_slot, 0xc1, invalid_ssid, sizeof(invalid_ssid)); // Overlong SSID with an in-bounds IE.
    phy[22] = 40;
    a.notify(a.rx_slot, 0xc0, phy, sizeof(phy));
    a.notify(a.rx_slot, 0xc1, frame, sizeof(frame)); // PHY channel excluded by the plan.
    uint32_t complete[4] = {uid + 1};
    reinterpret_cast<uint8_t *>(complete)[6] = 2;
    a.notify(a.rx_slot, 0x0f, complete, sizeof(complete)); // Different scan UID.
    complete[0] = uid;
    reinterpret_cast<uint8_t *>(complete)[6] = status;
    a.notify(a.rx_slot, 0x010f, complete, sizeof(complete));
}

static void mvm_command(Adapter &a, uint16_t id, uint16_t sequence, const uint8_t *data, size_t bytes)
{
    auto &fw = *static_cast<MvmFirmware *>(a.firmware_context);
    if (fw.station) return station_command(a, *fw.station, id, sequence, data, bytes);
    auto acknowledge = [&] { a.notify(a.rx_slot, id, nullptr, 0, sequence); };
    if (id == 0x014f)
    {
        auto image_index = fw.images++ == 0 ? ImageType::Init : ImageType::Runtime;
        const auto &image = fw.view.images[unsigned(image_index)];
        const auto &css = image.sections[image.count - 2];
        const auto &paging = image.sections[image.count - 1];
        auto blocks = (paging.length + 32767) / 32768;
        auto leftover = (paging.length - (blocks - 1) * 32768) / 4096;
        assert(bytes == 144 && dword(data) == ((1U << 9) | (1U << 8) | leftover));
        assert(dword(data + 4) == 15 && dword(data + 8) == blocks);
        for (unsigned i = 0; i <= blocks; ++i)
        {
            uint64_t address = uint64_t(dword(data + 12 + i * 4)) << 12;
            const auto &block = a.memory(address);
            const size_t offset = i ? size_t(i - 1) * 32768 : 0;
            const auto &section = i ? paging : css;
            const size_t used = section.length - offset < block.bytes ? section.length - offset : block.bytes;
            assert(block.bytes == (i ? 32768 : 4096));
            assert(std::memcmp(block.data, section.data + offset, used) == 0);
            const auto *payload = static_cast<const uint8_t *>(block.data);
            for (size_t j = used; j < block.bytes; ++j) assert(!payload[j]);
            a.published_paging.push_back(address);
        }
        for (unsigned i = blocks + 1; i < 33; ++i) assert(dword(data + 12 + i * 4) == 0);
    }
    assert(fw.images == 1 || fw.images == 2);
    (fw.images == 1 ? fw.init_commands : fw.runtime_commands).push_back(id);

    if (id == 0x88)
    {
        assert(fw.images == 1 && bytes == 8 && data[0] == 0 && data[1] == 0);
        uint16_t section = word(data + 2), offset = word(data + 4), request_length = word(data + 6);
        uint16_t response[4 + 1024] = {};
        response[0] = offset;
        response[2] = section;
        uint16_t response_length = 0;
        assert(request_length == 2048);
        switch (section)
        {
        case 1:
            assert(offset == 0);
            response_length = 4;
            response[4] = fw.test == MvmCase::MacFallback ? 0xe38 : 0xe39;
            if (fw.test == MvmCase::BadNvm) ++response[0];
            break;
        case 12:
            assert(offset == 0);
            response_length = 8;
            response[6] = 3; // Both bands.
            break;
        case 3:
            if (!offset)
            {
                response_length = request_length; // The regulatory section continues past the caller's prefix.
                response[4] = 9;   // Channel 1 can be scanned actively.
                response[9] = 1;   // Channel 6 is passive only.
                response[18] = 17; // Channel 36 requires radar detection.
            }
            else
            {
                assert(offset == 2048);
                unsigned lar_offset = (fw.test == MvmCase::MacFallback ? 0x4c7 : 0x507) * 2;
                response_length = lar_offset + sizeof(uint16_t) - offset;
                reinterpret_cast<uint8_t *>(response + 4)[lar_offset - offset] = 1;
            }
            break;
        case 11:
        {
            assert(offset == 0);
            response_length = 8;
            auto *mac = reinterpret_cast<uint8_t *>(response + 5);
            const uint8_t override[] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
            std::memcpy(mac, override, sizeof(override));
            if (fw.test == MvmCase::MacFallback)
            {
                response_length = 0;
            }
            break;
        }
        case 10:
            assert(fw.test == MvmCase::MacFallback && offset == 0);
            response_length = 4;
            a.peripheral[IWM_WFMP_MAC_ADDR_0 & 0xfffff] = 0x02998877;
            a.peripheral[IWM_WFMP_MAC_ADDR_1 & 0xfffff] = 0x6655;
            break;
        default:
            assert(false);
        }
        response[1] = response_length;
        size_t reply_bytes = response_length + 8;
        if (section == 11 && fw.test == MvmCase::MacFallback)
        {
            // Match the 8260 hardware response: a header-only error with a
            // nonzero status other than READ_NVM_CHUNK_NOT_VALID_ADDRESS.
            response[1] = request_length;
            response[2] = 0x5a0b;
            response[3] = 0x0100;
            reply_bytes = 8;
        }
        a.notify(a.rx_slot, id, response, reply_bytes, sequence);
        return;
    }
    if (id == 0x6a)
    {
        const auto &config = fw.view.calibration[fw.images == 1 ? 1 : 0];
        assert(bytes == 12 && dword(data) == fw.view.phy_config);
        assert(dword(data + 4) == config.flow_trigger && dword(data + 8) == config.event_trigger);
        if (fw.images == 1 && fw.test != MvmCase::MissingCalibration)
        {
            for (unsigned i : {3, 2, 0, 1}) // Deliberately out of replay order.
                a.notify(a.rx_slot, 0x6b, calibration[i], word(calibration[i] + 2) + 4);
            if (fw.test == MvmCase::BadCalibration)
            {
                const uint8_t invalid[] = {4, 0, 2, 0, 9, 0};
                a.notify(a.rx_slot, 0x6b, invalid, sizeof(invalid));
            }
            a.notify(a.rx_slot, 0x04, nullptr, 0);
        }
    }
    if (id == 0x6c) fw.replay.emplace_back(data, data + bytes);
    if (id == 0xc8)
    {
        const bool v3 = fw.view.capabilities[73 / 32] & (1U << (73 % 32));
        assert(bytes == (v3 ? 28U : 4U) && word(data) == 0x5a5a && data[2] == 0x10);
        uint32_t response[4 + 51] = {0, 0x5a5a};
        unsigned header = v3 ? 4 : 3;
        response[header - 1] = fw.test == MvmCase::BadMcc ? 52 : 51;
        response[header] = 9;
        response[header + 5] = 1;
        response[header + 14] = 17;
        a.notify(a.rx_slot, id, response, (header + 51) * sizeof(uint32_t), sequence);
        return;
    }
    if (id == 0x1d)
    {
        const uint8_t aux_queue[] = {0, 1, 8, 1, 1, 0, 5, 64, 0, 0, 0, 0};
        assert(bytes == sizeof(aux_queue) && std::memcmp(aux_queue, data, bytes) == 0);
        assert(a.registers[IWM_HBUS_TARG_WRPTR / 4] < 256);
    }
    if (id == 0x18)
    {
        const bool station_type = fw.view.api[0] & (1U << 30);
        assert(bytes == (station_type ? 48 : 44));
        assert(word(data + 2) == 0xffff && dword(data + 4) == 4 && data[16] == 1);
        assert(data[35] == (station_type ? 4 : 0) && dword(data + 40) == 2);
        const uint32_t success = 1;
        a.notify(a.rx_slot, id, &success, sizeof(success), sequence);
        return;
    }
    if (id == 0x010c)
    {
        assert(bytes == 88 && dword(data) >> 26 == 3 && data[34] == 1);
        assert(data[36] == 1 && data[37] == 6 && data[38] == 36 && data[39] == 0);
    }
    if (id == 0x010d)
    {
        assert(bytes == 1684 && word(data + 12) == 0x202c);
        assert(data[45] == 3);
        for (unsigned i = 0; i < 3; ++i)
        {
            const uint8_t channels[] = {1, 6, 36};
            const auto *channel = data + 48 + 8 * i;
            assert(dword(channel) == 0 && channel[4] == channels[i] && channel[5] == 1);
        }
        assert(data[48 + 52 * 8 + 2] == 1); // First schedule iteration.
        assert(data[48 + 52 * 8 + 12 + 16] == 0x40); // Probe frame control.
        uint32_t uid = dword(data + 4);
        assert(uid == fw.scans++ * 256);
        if (fw.test != MvmCase::ScanTimeout) scan_frames(a, uid, fw.test == MvmCase::ScanAborted ? 2 : 1);
    }
    acknowledge();
}

static void station_frame(Adapter &a, const uint8_t *frame, size_t bytes)
{
    auto &station = *static_cast<MvmFirmware *>(a.firmware_context)->station;
    assert(!frame[1] && !std::memcmp(frame + 4, station.ap.bssid, 6));
    assert(!std::memcmp(frame + 10, station.nvm.mac, 6) && !std::memcmp(frame + 16, station.ap.bssid, 6));
    if (frame[0] == 0xb0)
    {
        ++station.auth;
        assert(bytes == 30 && !word(frame + 24) && word(frame + 26) == 1 && !word(frame + 28));
        if (station.test != StationCase::NoAuthReply)
            station_response(a, station, 0xb0, station.test == StationCase::AuthDenied ? 13 : 0);
    }
    else
    {
        ++station.assoc;
        const uint8_t ies[] = {0, 4, 't', 'e', 's', 't', 1, 4, 0x82, 0x84, 0x8b, 0x96};
        assert(!frame[0] && bytes == 28 + sizeof(ies) + sizeof(test_rsn));
        assert(word(frame + 24) == 0x11 && word(frame + 26) == 10);
        assert(!std::memcmp(frame + 28, ies, sizeof(ies)) && !std::memcmp(frame + 28 + sizeof(ies), test_rsn,
                                                                          sizeof(test_rsn)));
        if (station.test != StationCase::NoAssocReply)
            station_response(a, station, 0x10, station.test == StationCase::AssocDenied ? 17 : 0);
    }
}

static void station_data(void *context, const RxMpdu8260 &mpdu)
{
    assert(mpdu.frame[0] == 0x08 && mpdu.bytes == 30);
    ++static_cast<StationFirmware *>(context)->data;
}

static void check_station(Adapter &a, MvmFirmware &fw, Boot8260 &boot, PcieTransport &transport,
                          const Nvm8260 &nvm, const AccessPoint8260 &point, StationCase test)
{
    StationFirmware fixture = {point, nvm, fw.view, test, {}};
    fw.station = &fixture;
    a.expected_station = 0;
    a.firmware_frame = station_frame;
    Station8260 station(boot, transport, nvm, point);
    const auto result = station.associate(fw.view, test_rsn, sizeof(test_rsn), station_data, &fixture);
    const BootError expected[] = {BootError::InvalidState, BootError::None, BootError::AssociationRejected,
                                  BootError::AssociationRejected, BootError::AssociationTimeout,
                                  BootError::AssociationTimeout, BootError::CommandRejected, BootError::CommandRejected};
    if (result != expected[unsigned(test)])
        std::fprintf(stderr, "Station case %u, %s: %s\n", unsigned(test), station.step(), boot_error_string(result));
    assert(result == expected[unsigned(test)]);
    std::vector<uint16_t> commands = {0x08, 0x28, 0x2b};
    if (test != StationCase::BindDenied) commands.insert(commands.end(), {0x1d, 0x18, 0x29});
    if (test == StationCase::Online)
    {
        commands.insert(commands.end(), {0x28, 0xd0});
        if (!(fw.view.capabilities[1] & (1U << 12))) commands.push_back(0x2c);
        station_response(a, fixture, 0x08, 0);
        assert(station.poll() == BootError::None && fixture.data == 1);
        station_response(a, fixture, 0xc0, 0);
        assert(station.poll() == BootError::Disconnected);
    }
    assert(fixture.commands == commands);
    unsigned auth_attempts = test == StationCase::BindDenied || test == StationCase::EventDenied ? 0 :
                             test == StationCase::NoAuthReply ? 2 : 1;
    unsigned assoc_attempts = test == StationCase::NoAssocReply ? 2 :
                              test == StationCase::AssocDenied || test == StationCase::Online ? 1 : 0;
    assert(fixture.auth == auth_attempts && fixture.assoc == assoc_attempts);
    assert(a.frame_writes == auth_attempts + assoc_attempts);
    fw.station = nullptr;
}

static void check_mvm(const FirmwareView &view, const Model &model, MvmCase test, StationCase station = StationCase::None)
{
    Adapter a;
    MvmFirmware firmware = {view, test, 0, {}, {}, {}, 0};
    a.byte_count_dwords = (view.flags & IWM_UCODE_TLV_FLAGS_DW_BC_TABLE) != 0;
    a.emulate_commands = true;
    a.firmware_command = mvm_command;
    a.firmware_context = &firmware;
    PcieTransport transport(model, {&a, read, write, delay, now});
    Boot8260 boot(transport, {&a, allocate, release});
    Mvm8260 mvm(boot, transport);
    const BootError expected[] = {BootError::None, BootError::None, BootError::InvalidNvm,
                                  BootError::CalibrationTimeout, BootError::InvalidCalibration,
                                  BootError::InvalidRegulatoryProfile, BootError::None, BootError::None};
    const auto result = mvm.initialize(view);
    if (result != expected[unsigned(test)])
        std::fprintf(stderr, "MVM case %u, %s: %s\n", unsigned(test), mvm.step(), boot_error_string(result));
    assert(result == expected[unsigned(test)]);
    if (result == BootError::None)
    {
        std::vector<uint16_t> init = {0x014f, 0x88, 0x88, 0x88, 0x88, 0x88};
        if (test == MvmCase::MacFallback) init.push_back(0x88);
        init.insert(init.end(), {0xd1, 0x98, 0x6a});
        assert(firmware.init_commands == init);
        assert(firmware.runtime_commands ==
               std::vector<uint16_t>({0x014f, 0x98, 0x6c, 0x6c, 0x6c, 0x6c, 0x6a, 0x9b, 0x0500, 0xc8}));
        assert(firmware.replay.size() == 4);
        for (unsigned i = 0; i < firmware.replay.size(); ++i)
            assert(firmware.replay[i] == std::vector<uint8_t>(calibration[i], calibration[i] + word(calibration[i] + 2) + 4));
        const auto &nvm = mvm.nvm();
        const uint8_t override[] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
        const uint8_t hardware[] = {0x02, 0x99, 0x88, 0x77, 0x66, 0x55};
        assert(std::memcmp(nvm.mac, test == MvmCase::MacFallback ? hardware : override, sizeof(nvm.mac)) == 0);
        assert(nvm.lar && nvm.mcc == 0x5a5a);
        assert(nvm.channels[0].number == 1 && nvm.channels[0].regulatory_flags == 9);
        assert(nvm.channels[14].number == 36 && nvm.channels[14].regulatory_flags == 17);

        Scan8260 scan(boot, transport);
        ScanResults8260 results;
        Nvm8260 no_channels = nvm;
        for (auto &channel : no_channels.channels) channel.regulatory_flags = 0;
        assert(scan.run(view, no_channels, results) == BootError::NoScanChannels && results.count == 0);
        auto scan_error = scan.run(view, nvm, results);
        if (test == MvmCase::ScanTimeout) assert(scan_error == BootError::ScanTimeout && results.count == 0);
        else if (test == MvmCase::ScanAborted) assert(scan_error == BootError::ScanFailed && results.count == 0);
        else
        {
            assert(scan_error == BootError::None && results.count == 1);
            const auto progress = scan.progress();
            assert(progress.phy_notifications == 2 && progress.valid_phy == 1 && progress.short_phy == 0 &&
                   progress.unmatched_phy == 1);
            assert(progress.frames == 6 && progress.invalid_mpdus == 2 && progress.no_phy_channel == 1 &&
                   progress.decoded_beacons == 2 && progress.candidates == 1 && progress.rejected_ssid == 1);
            const auto &point = results.points[0];
            assert(point.ssid_bytes == 4 && std::memcmp(point.ssid, "test", 4) == 0);
            assert(point.bssid[5] == 0x34 && point.channel == 1 && point.rssi_dbm == -47);
            assert(point.beacon_interval == 100 && point.rsn_bytes == 2);
            assert(point.dtim_period == 2 && point.rates == 15 && point.basic_rates == 15);
            assert(scan.run(view, nvm, results) == BootError::None && results.count == 1);
            const std::vector<uint16_t> expected_scan = {0x1d, 0x18, 8, 8, 8, 0x77, 0x010c, 0x010d, 0x010c, 0x010d};
            assert(std::vector<uint16_t>(firmware.runtime_commands.begin() + 10, firmware.runtime_commands.end()) ==
                   expected_scan);
            if (station != StationCase::None)
                check_station(a, firmware, boot, transport, nvm, results.points[0], station);
        }
    }
    assert(!a.published_paging.empty());
    const auto pinned = a.allocations.size();
    a.master_stops = false;
    assert(boot.shutdown() == HardwareError::MasterStopTimeout && a.allocations.size() == pinned);
    a.master_stops = true;
    assert(boot.shutdown() == HardwareError::None && a.allocations.empty());
}

int main(int argc, char **argv)
{
    std::vector<uint8_t> first(2 * IWM_FH_MEM_TB_MAX_LENGTH + 17), second(33);
    for (size_t i = 0; i < first.size(); ++i) first[i] = uint8_t(i * 29 + 17);
    for (size_t i = 0; i < second.size(); ++i) second[i] = uint8_t(i * 7 + 31);
    FirmwareView view = image(first, second);
    const Model &model = *find_model(0x8086, 0x24f3);
    check_silicon(view, model);
    check_commands(view, model, false);
    check_tx(view, model, FrameMode::Silent);
    check_tx(view, model, FrameMode::BadSequence);
    check_commands(view, model, true);
    for (int failure : {-1, 0, 3, 4, 127, 260, 290})
    {
        Adapter a;
        a.fail_allocation = failure;
        PcieTransport transport(model, {&a, read, write, delay, now});
        Boot8260 boot(transport, {&a, allocate, release});
        boot.set_rx_handler(notification, &a);
        auto error = boot.boot(view, ImageType::Init);
        if (failure >= 0)
        {
            assert(error == BootError::DmaAllocation && a.allocations.empty() && !a.resets);
            continue;
        }
        assert(error == BootError::None && boot.alive().scheduler_base == 0x123400);
        assert(boot.alive().lmac_error == 0x456700 && boot.alive().umac_error == 0x789000);
        assert(a.callbacks == 1 && a.transfers.size() == 4);
        assert(a.transfers[0].address == 0 && a.transfers[1].address == 0x20000 && a.transfers[2].address == 0x40000);
        assert(!a.transfers[0].extended && !a.transfers[1].extended && a.transfers[2].extended);
        std::vector<uint8_t> downloaded;
        for (unsigned i = 0; i < 3; ++i)
            downloaded.insert(downloaded.end(), a.transfers[i].data.begin(), a.transfers[i].data.end());
        assert(downloaded == first && a.transfers[3].data == second);
        assert(a.transfers[3].address == 0x80458000 && !a.transfers[3].extended);
        assert(boot.boot(view, ImageType::Init) == BootError::InvalidState);
        for (unsigned i = 1; i <= 520; ++i)
        {
            uint32_t payload = 0x1234abcd;
            a.notify(i & 255, 0x27a, &payload, sizeof(payload));
            assert(boot.poll_rx() == BootError::None);
        }
        assert(a.callbacks == 521);
        a.master_stops = false;
        size_t owned = a.allocations.size();
        assert(boot.shutdown() == HardwareError::MasterStopTimeout && a.allocations.size() == owned);
        a.master_stops = true;
        assert(boot.shutdown() == HardwareError::None && a.allocations.empty());
        assert(boot.poll_rx() == BootError::InvalidState);
    }
    const BootError expected[] = {BootError::RxIdleTimeout, BootError::FirmwareTransferTimeout,
                                  BootError::AliveTimeout, BootError::FirmwareFault, BootError::MalformedRx,
                                  BootError::FirmwareRejected, BootError::DmaFault, BootError::FirmwareFault,
                                  BootError::Hardware, BootError::DmaFault, BootError::DmaFault};
    for (unsigned mode = 0; mode < sizeof(expected) / sizeof(expected[0]); ++mode)
    {
        Adapter a;
        a.rx_idle = mode != 0;
        a.transfer_completes = mode != 1;
        a.emit_alive = mode != 2;
        if (mode == 3) a.boot_fault = BootFault::FirmwareDuringTransfer;
        if (mode == 6) a.boot_fault = BootFault::DmaDuringTransfer;
        if (mode == 7) a.boot_fault = BootFault::FirmwareAfterCommit;
        if (mode == 8) a.boot_fault = BootFault::UnreadableAfterCommit;
        if (mode == 9) a.boot_fault = BootFault::DmaBeforeTransfer;
        if (mode == 10) a.boot_fault = BootFault::CsrDmaDuringTransfer;
        a.malformed = mode == 4;
        a.reject = mode == 5;
        a.peripheral[IWM_SB_CPU_1_STATUS & 0xfffffU] = 0x12ab;
        a.peripheral[IWM_SB_CPU_2_STATUS & 0xfffffU] = 0x34cd;
        PcieTransport transport(model, {&a, read, write, delay, now});
        Boot8260 boot(transport, {&a, allocate, release});
        assert(boot.boot(view, ImageType::Init) == expected[mode]);
        const auto &progress = boot.progress();
        const auto regs = boot.registers();
        if (mode == 0) assert(progress.stage == BootStage8260::Queues);
        else if (mode == 9)
            assert(progress.stage == BootStage8260::ReleaseCpu && a.transfers.empty() && regs.firmware_load == 0);
        else if (mode == 1 || mode == 3 || mode == 6 || mode == 10)
        {
            assert(progress.stage == BootStage8260::Transfer && progress.cpu == 1 && progress.section == 0);
            assert(progress.destination == 0 && progress.bytes == IWM_FH_MEM_TB_MAX_LENGTH);
            assert(a.transfers.size() == 1 && regs.firmware_load == 0);
        }
        else
        {
            assert(progress.stage == BootStage8260::WaitAlive);
            if (mode != 8) assert(regs.firmware_load == 0xffffffffU);
            assert(a.transfers.size() == 4);
        }
        if (mode == 6) assert(regs.fh_int == IWM_CSR_FH_INT_BIT_ERR);
        if (mode == 9 || mode == 10) assert(regs.csr_int == IWM_CSR_INT_BIT_HW_ERR && regs.fh_int == 0);
        if (mode == 10)
            assert(regs.fh_tx_error == 0x40000000 && regs.service_source == regs.firmware_dma &&
                   regs.service_control == IWM_FH_MEM_TB_MAX_LENGTH);
        if (mode == 3 || mode == 7) assert(regs.csr_int == IWM_CSR_INT_BIT_SW_ERR);
        if (mode == 8)
        {
            assert(boot.hardware_error() == HardwareError::DeviceGone && regs.csr_int == 0xa5a5a5a0U);
            assert(regs.peripheral_error == HardwareError::DeviceGone);
            a.registers[CSR_RESET / 4] = 0xa5a5a5a0U;
            const auto owned = a.allocations.size();
            assert(boot.shutdown() == HardwareError::DeviceGone && a.allocations.size() == owned);
            a.registers[CSR_RESET / 4] = 0;
        }
        else
            assert(regs.peripheral_error == HardwareError::None && regs.cpu1 == 0x12ab && regs.cpu2 == 0x34cd);
        if (mode == 5) assert(regs.alive_status == 0xdead && regs.rx_closed == 1 && regs.rx_cursor == 0);
        if (mode != 0)
        {
            a.master_stops = false;
            auto owned = a.allocations.size();
            assert(owned && boot.shutdown() == HardwareError::MasterStopTimeout && a.allocations.size() == owned);
            a.master_stops = true;
        }
        assert(boot.shutdown() == HardwareError::None && a.allocations.empty());
    }
    Adapter invalid;
    invalid.invalid_dma = true;
    PcieTransport transport(model, {&invalid, read, write, delay, now});
    Boot8260 boot(transport, {&invalid, allocate, release});
    assert(boot.boot(view, ImageType::Init) == BootError::DmaAllocation && invalid.allocations.empty());
    PcieTransport newer(*find_model(0x8086, 0x2725), {&invalid, read, write, delay, now});
    Boot8260 wrong(newer, {&invalid, allocate, release});
    assert(wrong.boot(view, ImageType::Init) == BootError::UnsupportedDevice);
    std::puts("8260 secured download, host commands, RX wrap, allocation failures and pinned DMA recovery: ok");

    auto mvm_view = view;
    std::vector<uint8_t> css(664, 0x53), paging(155648, 0x29);
    mvm_view.images[0] = view.images[1];
    for (unsigned i : {0, 1})
    {
        auto &sections = mvm_view.images[i];
        sections.sections[sections.count++] = {0, uint32_t(css.size()), css.data()};
        sections.sections[sections.count++] = {0, uint32_t(paging.size()), paging.data()};
    }
    mvm_view.phy_config = (3U << 16) | (3U << 20);
    mvm_view.paging_bytes = paging.size();
    mvm_view.scan_channels = 52;
    mvm_view.api[0] = (1U << 9) | (1U << 30);
    mvm_view.api[1] = 1;
    mvm_view.capabilities[0] = (1U << 1) | (1U << 2) | (1U << 29);
    mvm_view.capabilities[IWM_UCODE_TLV_CAPA_DQA_SUPPORT / 32] |= 1U << (IWM_UCODE_TLV_CAPA_DQA_SUPPORT % 32);
    mvm_view.capabilities[2] |= 1U << (73 % 32);
    mvm_view.calibration[0] = {11, 12};
    mvm_view.calibration[1] = {21, 22};
    for (unsigned i = 0; i <= unsigned(MvmCase::ScanAborted); ++i)
        check_mvm(mvm_view, model, static_cast<MvmCase>(i));
    for (unsigned i = unsigned(StationCase::Online); i <= unsigned(StationCase::EventDenied); ++i)
        check_mvm(mvm_view, model, MvmCase::Normal, static_cast<StationCase>(i));
    if (argc > 1)
    {
        std::ifstream file(argv[1], std::ios::binary);
        assert(file);
        const std::vector<uint8_t> blob((std::istreambuf_iterator<char>(file)), {});
        assert(parse_firmware(blob.data(), blob.size(), model, &mvm_view) == FirmwareError::None);
        check_mvm(mvm_view, model, MvmCase::Normal, StationCase::Online);
    }
    std::puts("8260 INIT/runtime paging, NVM, PHY calibration, LAR profile and passive scan: ok");
    std::puts("8260 station commands, authentication, association, rejection, retry and disconnect: ok");
    return 0;
}
