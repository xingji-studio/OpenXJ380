// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "mvm8260.h"

namespace wifi
{
struct AccessPoint8260
{
    uint64_t tsf;
    uint32_t device_timestamp;
    uint8_t bssid[6];
    uint8_t ssid[32], ssid_bytes;
    uint8_t channel;
    int16_t rssi_dbm;
    uint16_t beacon_interval;
    uint16_t capabilities;
    uint16_t rates, basic_rates;
    uint8_t dtim_count, dtim_period;
    uint8_t rsn[255], rsn_bytes;
    bool unsupported_basic_rate;
};

struct RxMpdu8260
{
    const uint8_t *frame;
    size_t bytes;
    uint32_t status;
};

// The first four bits correspond to CCK; the rest are OFDM in firmware order.
inline constexpr uint8_t LEGACY_RATES_500_KBPS[] = {2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108};
bool decode_mpdu8260(const RxNotification &packet, RxMpdu8260 &mpdu);
bool decode_beacon8260(const RxMpdu8260 &mpdu, uint8_t channel, uint32_t device_timestamp, AccessPoint8260 &point);

struct ScanResults8260
{
    AccessPoint8260 points[64];
    unsigned count;
};

class Scan8260
{
public:
    Scan8260(Boot8260 &boot, PcieTransport &transport) : boot_(boot), transport_(transport) {}
    BootError run(const FirmwareView &firmware, const Nvm8260 &nvm, ScanResults8260 &results);
    const char *step() const { return step_; }

private:
    BootError add_aux_station(bool station_type);
    BootError add_phy_contexts(const Nvm8260 &nvm, uint8_t channel);
    BootError configure(const Nvm8260 &nvm);
    BootError wait_for_scan();
    void receive_phy(const RxNotification &notification);
    void receive_frame(const RxNotification &notification);
    static void receive(void *context, const RxNotification &notification);

    Boot8260 &boot_;
    PcieTransport &transport_;
    ScanResults8260 *results_ = nullptr;
    // The pinned 8000C-36 image allocates 52 entries for each scan channel list.
    static constexpr unsigned CHANNEL_SLOTS = 52;
    uint8_t channels_[CHANNEL_SLOTS] = {};
    unsigned channel_count_ = 0;
    uint32_t uid_ = 0;
    uint32_t device_timestamp_ = 0;
    uint8_t channel_ = 0, completion_ = 0;
    int16_t rssi_dbm_ = -256;
    const char *step_ = "idle";
    bool complete_ = false;
    bool configured_ = false;
};
}
