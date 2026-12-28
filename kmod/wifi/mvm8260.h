// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "boot8260.h"

namespace wifi
{
struct NvmChannel8260
{
    uint16_t factory_flags;
    uint16_t regulatory_flags;
    uint8_t number;
};

struct Nvm8260
{
    uint8_t mac[6];
    uint8_t tx_antennas, rx_antennas;
    uint16_t version;
    bool lar;
    NvmChannel8260 channels[51];
    uint16_t mcc;
};

struct NvmAccessTrace8260
{
    uint16_t section, offset, requested, response_offset, response_length, response_section, response_status, used;
    uint32_t reply_bytes;
    bool attempted, has_header;
};

struct CalibrationProgress8260
{
    unsigned records;
    bool started, complete, invalid;
};

BootError configure_phy8260(Boot8260 &boot, const Nvm8260 &nvm, uint32_t id, uint32_t action, uint8_t channel);
BootError add_station8260(Boot8260 &boot, bool typed, uint8_t id, uint8_t type, uint32_t mac_context,
                          uint32_t queues, const uint8_t *address = nullptr);
bool can_associate8260(const Nvm8260 &nvm, uint8_t channel);

// Owns the software state for the INIT and runtime images. The caller owns
// the transport and must shut it down on exit, including after an error.
class Mvm8260
{
public:
    Mvm8260(Boot8260 &boot, PcieTransport &transport) : boot_(boot), transport_(transport) {}
    BootError initialize(const FirmwareView &firmware);
    const char *step() const { return step_; }
    HardwareError hardware_error() const { return hardware_error_; }
    const Nvm8260 &nvm() const { return nvm_; }
    const NvmAccessTrace8260 &nvm_access_trace() const { return nvm_access_trace_; }
    CalibrationProgress8260 calibration_progress() const;

private:
    static constexpr unsigned CHANNEL_GROUPS = 9;
    struct Calibration
    {
        uint16_t bytes;
        uint8_t packet[4088];
    };

    BootError load(const FirmwareView &firmware, ImageType image);
    BootError read_nvm_chunk(uint16_t section, uint16_t offset, uint8_t *data, uint16_t capacity, uint16_t &used);
    BootError read_nvm(uint32_t phy_config);
    BootError read_mac(uint8_t (&mac)[6]);
    BootError configure_antennas();
    BootError configure_phy(const FirmwareView &firmware, ImageType image);
    BootError collect_calibration(const FirmwareView &firmware);
    static void receive_calibration(void *context, const RxNotification &notification);
    BootError wait_for_calibration();
    BootError replay_calibration();
    BootError configure_regulatory(const FirmwareView &firmware);

    Boot8260 &boot_;
    PcieTransport &transport_;
    Nvm8260 nvm_ = {};
    NvmAccessTrace8260 nvm_access_trace_ = {};
    Calibration calibration_[2 + 2 * CHANNEL_GROUPS] = {};
    const char *step_ = "idle";
    HardwareError hardware_error_ = HardwareError::None;
    bool calibration_started_ = false, init_complete_ = false, invalid_calibration_ = false;
};
}
