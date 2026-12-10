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
enum class MpduReject8260 : uint8_t { None, Format, Crc, Overrun };
bool decode_mpdu8260(const RxNotification &packet, RxMpdu8260 &mpdu, MpduReject8260 *reject = nullptr);
bool decode_beacon8260(const RxMpdu8260 &mpdu, uint8_t channel, uint32_t device_timestamp, AccessPoint8260 &point);

enum class BeaconReject8260 : uint8_t
{
    None,
    NoChannel,
    ShortFrame,
    FrameControl,
    InvalidBssid,
    InvalidCapabilities,
    MalformedIe,
    InvalidSsid,
    InvalidRates,
    ChannelMismatch,
    InvalidTim,
    InvalidRsn,
    MissingSsid,
};

BeaconReject8260 decode_beacon_diagnostic8260(const RxMpdu8260 &mpdu, uint8_t channel,
                                             uint32_t device_timestamp, AccessPoint8260 &point);

struct ScanResults8260
{
    AccessPoint8260 points[64];
    unsigned count;
};

struct ScanProgress8260
{
    unsigned channels;
    unsigned phy_notifications, valid_phy, short_phy, unmatched_phy;
    unsigned frames, invalid_mpdus, no_phy_channel, non_beacons, decoded_beacons;
    unsigned rejected_short_frame, rejected_frame_control, rejected_bssid, rejected_capabilities, rejected_ie;
    unsigned rejected_ssid, rejected_rates, rejected_channel, rejected_tim, rejected_rsn, missing_ssid;
    unsigned candidates;
    uint8_t completion;
    bool complete;
};

class Scan8260
{
public:
    Scan8260(Boot8260 &boot, PcieTransport &transport) : boot_(boot), transport_(transport) {}
    BootError run(const FirmwareView &firmware, const Nvm8260 &nvm, ScanResults8260 &results);
    const char *step() const { return step_; }
    ScanProgress8260 progress() const;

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
    unsigned phy_notifications_ = 0, valid_phy_ = 0, short_phy_ = 0, unmatched_phy_ = 0;
    unsigned frames_ = 0, invalid_mpdus_ = 0, no_phy_channel_ = 0, non_beacons_ = 0, decoded_beacons_ = 0;
    unsigned rejected_short_frame_ = 0, rejected_frame_control_ = 0, rejected_bssid_ = 0;
    unsigned rejected_capabilities_ = 0, rejected_ie_ = 0;
    unsigned rejected_ssid_ = 0, rejected_rates_ = 0, rejected_channel_ = 0, rejected_tim_ = 0, rejected_rsn_ = 0;
    unsigned missing_ssid_ = 0, candidates_ = 0;
    uint32_t uid_ = 0;
    uint32_t device_timestamp_ = 0;
    uint8_t channel_ = 0, completion_ = 0;
    int16_t rssi_dbm_ = -256;
    const char *step_ = "idle";
    bool complete_ = false;
    bool configured_ = false;
};
}
