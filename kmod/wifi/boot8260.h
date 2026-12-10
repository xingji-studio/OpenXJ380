// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dma.h"
#include "firmware.h"
#include "pcie.h"

namespace wifi
{
enum class BootError
{
    None,
    InvalidArgument,
    InvalidState,
    UnsupportedDevice,
    DmaAllocation,
    Hardware,
    RxIdleTimeout,
    FirmwareTransferTimeout,
    DmaFault,
    FirmwareFault,
    MalformedRx,
    FirmwareRejected,
    AliveTimeout,
    CommandTimeout,
    CommandRejected,
    ResponseTooLarge,
    TxTimeout,
    TxRejected,
    RadioDisabled,
    InvalidNvm,
    InvalidCalibration,
    CalibrationTimeout,
    InvalidRegulatoryProfile,
    UnsupportedScanApi,
    NoScanChannels,
    ScanTimeout,
    ScanFailed,
    AssociationTimeout,
    AssociationRejected,
    Disconnected,
    WpaTimeout,
    WpaFailed,
};

struct AliveInfo
{
    uint32_t scheduler_base;
    uint32_t lmac_error;
    uint32_t umac_error;
    uint32_t version_major;
    uint32_t version_minor;
};

struct RxNotification
{
    uint16_t id;
    uint16_t sequence;
    const uint8_t *data;
    uint32_t bytes;
};

struct TxRadio8260
{
    unsigned replied, rejected, unexpected, malformed;
    unsigned last_status, last_rejected;
};

struct CommandReply
{
    void *data;
    size_t capacity;
    size_t bytes = 0;
};

enum class BootStage8260 { Power, Revision, Queues, ReleaseCpu, Transfer, Commit, WaitAlive, Ready };

struct BootProgress8260
{
    ImageType image;
    BootStage8260 stage;
    uint32_t revision, aux_misc, mac_step, interface_config;
    unsigned cpu, section;
    uint32_t destination, bytes;
};

struct BootRegisters8260
{
    uint32_t csr_int, csr_mask, fh_int, gp_control, reset, firmware_load;
    uint32_t service_config, service_status, rx_read, rx_write;
    uint32_t service_address, service_source, service_control, fh_tx_error, fh_tx_status;
    uint32_t cpu1, cpu2;
    HardwareError peripheral_error;
    unsigned rx_closed, rx_finished, rx_cursor;
    uint64_t firmware_dma, rx_ring_dma, rx_status_dma;
    uint32_t alive_bytes;
    uint16_t alive_status;
};

struct CommandTrace8260
{
    uint32_t id;
    uint16_t sequence, reply_id;
    uint32_t reply_bytes;
    bool replied;
};

using BootProgressHandler8260 = void (*)(void *, const BootProgress8260 &);

// A callback runs in the driver worker and must finish using the borrowed
// payload before returning. It may copy data into a bounded software queue.
// It must not call boot, poll_rx, shutdown or send_command recursively.
using RxHandler = void (*)(void *, const RxNotification &);

// PCIe gen1 transport for 8260's two-CPU secured firmware. Queue/buffer memory
// survives every failed boot until shutdown() confirms that DMA has stopped.
class Boot8260
{
public:
    Boot8260(PcieTransport &transport, DmaAllocator allocator) : transport_(transport), allocator_(allocator) {}
    BootError boot(const FirmwareView &firmware, ImageType image);
    BootError start_commands(const FirmwareView &firmware);
    BootError configure_paging(const FirmwareView &firmware, ImageType image);
    // id encodes the opcode, optional group, and optional command version.
    // A timeout or transport fault requires a firmware reset before reuse.
    BootError send_command(uint32_t id, const void *payload, size_t bytes, CommandReply *reply = nullptr);
    BootError enable_tx_queue(uint8_t station, uint8_t queue, uint8_t fifo, uint8_t tid);
    BootError start_station_tx(uint8_t station);
    BootError send_frame(const uint8_t *frame, size_t bytes, uint32_t rate_flags);
    BootError poll_rx();
    HardwareError shutdown();
    void set_rx_handler(RxHandler handler, void *context) { handler_ = handler; handler_context_ = context; }
    void set_progress_handler(BootProgressHandler8260 handler, void *context)
    {
        progress_handler_ = handler;
        progress_context_ = context;
    }
    const AliveInfo &alive() const { return alive_; }
    HardwareError hardware_error() const { return hardware_error_; }
    const BootProgress8260 &progress() const { return progress_; }
    const CommandTrace8260 &last_command() const { return last_command_; }
    const TxRadio8260 &tx_radio() const { return tx_radio_; }
    // Read at failure, before shutdown clears the device's boot state.
    BootRegisters8260 registers();

private:
    bool allocate(DmaBuffer &buffer, size_t bytes, size_t alignment);
    bool allocate_queues();
    void release_buffers();
    BootError configure_queues();
    BootError configure_revision(uint32_t phy_config);
    BootError load_chunk(uint32_t address, const uint8_t *data, uint32_t bytes);
    BootError load_cpu(const FirmwareImage &image, unsigned cpu, unsigned &cursor);
    BootError check_interrupts(uint32_t &causes);
    void report_progress() const;
    BootError drain_rx(bool &alive_received);
    BootError receive(bool &alive_received);
    BootError wait_alive();
    bool enable_command_queue(uint32_t scheduler_base);
    bool handle_command_reply(const RxNotification &notification);
    bool handle_tx_reply(const RxNotification &notification);
    void set_byte_count(unsigned queue, unsigned index, uint16_t length, uint8_t station);
    bool peripheral_bits(uint32_t address, uint32_t set, uint32_t clear = 0);

    PcieTransport &transport_;
    DmaAllocator allocator_;
    DmaBuffer rx_ring_ = {}, rx_status_ = {}, keep_warm_ = {}, firmware_dma_ = {};
    DmaBuffer scheduler_dma_ = {}, command_dma_ = {}, frame_dma_ = {};
    DmaBuffer paging_[33] = {};
    DmaBuffer rx_buffers_[256] = {};
    DmaBuffer tx_rings_[31] = {};
    AliveInfo alive_ = {};
    BootProgress8260 progress_ = {};
    CommandTrace8260 last_command_ = {};
    TxRadio8260 tx_radio_ = {};
    uint32_t alive_bytes_ = 0;
    uint16_t alive_status_ = 0;
    HardwareError hardware_error_ = HardwareError::None;
    unsigned rx_cursor_ = 0;
    unsigned command_queue_ = 0, command_cursor_ = 0;
    uint32_t enabled_queues_ = 0;
    uint8_t tx_station_ = 0, tx_cursor_ = 0;
    uint16_t pending_id_ = 0, pending_sequence_ = 0;
    CommandReply *pending_reply_ = nullptr;
    BootError command_result_ = BootError::None, tx_result_ = BootError::None;
    bool commands_ready_ = false, command_pending_ = false, byte_count_dwords_ = false;
    bool tx_ready_ = false, tx_pending_ = false;
    bool allocated_ = false;
    bool published_ = false;
    RxHandler handler_ = nullptr;
    void *handler_context_ = nullptr;
    BootProgressHandler8260 progress_handler_ = nullptr;
    void *progress_context_ = nullptr;
};

const char *boot_error_string(BootError error);
const char *boot_stage_string(BootStage8260 stage);
}
