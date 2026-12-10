// SPDX-License-Identifier: ISC AND BSD-3-Clause
/*
 * Intel scan and station command layouts and sequencing adapted from OpenBSD iwm.
 * See NOTICE.iwm and upstream/SOURCE.json for notices, terms, and revision.
 */
#include "scan8260.h"
#include "upstream/iwm-registers.h"

namespace wifi
{
namespace
{
constexpr uint8_t AUX_STATION = 1;
constexpr uint8_t ACTIVE_DWELL_TU = 10;
constexpr uint8_t PASSIVE_DWELL_TU = 110;
constexpr uint8_t FRAGMENTED_DWELL_TU = 44;
constexpr uint8_t EXTENDED_DWELL_TU = 90;
constexpr uint64_t SCAN_TIMEOUT_US = 15000000;
constexpr unsigned MANAGEMENT_HEADER_BYTES = 24;
constexpr unsigned BEACON_FIXED_BYTES = 12;
constexpr unsigned PHY_BYTES = 68;
constexpr unsigned MPDU_HEADER_BYTES = 4;
constexpr unsigned MPDU_STATUS_BYTES = 4;

uint16_t read16(const uint8_t *data)
{
    return uint16_t(data[0] | uint16_t(data[1]) << 8);
}

uint32_t read32(const uint8_t *data)
{
    return uint32_t(read16(data)) | uint32_t(read16(data + 2)) << 16;
}

bool flag(const uint32_t *words, unsigned bit)
{
    return (words[bit / 32] & (1U << (bit % 32))) != 0;
}

struct ScanConfiguration
{
    uint32_t flags, tx_chains, rx_chains, legacy_rates;
    uint32_t out_of_channel_time, suspend_time;
    uint8_t active_dwell, passive_dwell, fragmented_dwell, extended_dwell;
    uint8_t mac[6], auxiliary_station, channel_flags;
};
static_assert(sizeof(ScanConfiguration) == 36);

struct ScanRequest
{
    uint32_t flags, uid, out_of_channel_priority;
    uint16_t general_flags;
    uint8_t reserved, start_mac_id;
    uint8_t active_dwell, passive_dwell, fragmented_dwell, default_aps, social_aps, reserved2;
    uint16_t max_budget;
    uint32_t max_out_time[2], suspend_time[2], priority;
    uint8_t channel_flags, channel_count;
    uint16_t reserved3;
};
static_assert(sizeof(ScanRequest) == IWM_SCAN_REQ_UMAC_SIZE_V7);

struct ScanChannel
{
    uint32_t flags;
    uint8_t channel, iterations;
    uint16_t interval;
};
static_assert(sizeof(ScanChannel) == 8);

struct Segment
{
    uint16_t offset, length;
};

struct ScanTail
{
    struct
    {
        uint16_t interval;
        uint8_t iterations, reserved;
    } schedule[IWM_MAX_SCHED_SCAN_PLANS];
    uint16_t delay, reserved;
    Segment header, band[2], common;
    uint8_t probe[IWM_SCAN_OFFLOAD_PROBE_REQ_SIZE];
    uint8_t direct_scan[IWM_PROBE_OPTION_MAX][34];
};
static_assert(sizeof(ScanTail) == 1220);

void fill_probe_template(ScanTail &tail, const uint8_t *mac)
{
    // The firmware expects a valid probe template even for a passive request.
    auto *probe = tail.probe;
    probe[0] = 0x40;
    __builtin_memset(probe + 4, 0xff, 6);
    __builtin_memcpy(probe + 10, mac, 6);
    __builtin_memset(probe + 16, 0xff, 6);
    tail.header.length = MANAGEMENT_HEADER_BYTES + 2; // Include the empty SSID IE.
    constexpr uint8_t rates_24[] = {1, 8, 0x82, 0x84, 0x8b, 0x96, 12, 18, 24, 36,
                                    50, 4, 48, 72, 96, 108};
    constexpr uint8_t rates_5[] = {1, 8, 0x8c, 18, 0x98, 36, 0xb0, 72, 96, 108};
    tail.band[0] = {tail.header.length, sizeof(rates_24)};
    tail.band[1] = {uint16_t(tail.band[0].offset + sizeof(rates_24)), sizeof(rates_5)};
    __builtin_memcpy(probe + tail.band[0].offset, rates_24, sizeof(rates_24));
    __builtin_memcpy(probe + tail.band[1].offset, rates_5, sizeof(rates_5));
    tail.common.offset = tail.band[1].offset + sizeof(rates_5);
}
}

BootError Scan8260::add_aux_station(bool station_type)
{
    auto error = boot_.enable_tx_queue(AUX_STATION, IWM_DQA_AUX_QUEUE, IWM_TX_FIFO_MCAST, IWM_MAX_TID_COUNT);
    if (error != BootError::None) return error;

    return add_station8260(boot_, station_type, AUX_STATION, IWM_STA_AUX_ACTIVITY, IWM_MAC_INDEX_AUX,
                           1U << IWM_DQA_AUX_QUEUE);
}

BootError Scan8260::add_phy_contexts(const Nvm8260 &nvm, uint8_t channel)
{
    for (unsigned i = 0; i < IWM_NUM_PHY_CTX; ++i)
    {
        auto error = configure_phy8260(boot_, nvm, i, IWM_FW_CTXT_ACTION_ADD, channel);
        if (error != BootError::None) return error;
    }
    const uint16_t power[] = {IWM_DEVICE_POWER_FLAGS_POWER_SAVE_ENA_MSK, 0};
    return boot_.send_command(IWM_POWER_TABLE_CMD, power, sizeof(power));
}

BootError Scan8260::configure(const Nvm8260 &nvm)
{
    struct
    {
        ScanConfiguration settings;
        uint8_t channels[CHANNEL_SLOTS];
    } command = {};
    static_assert(sizeof(command) == 88);
    auto &settings = command.settings;
    settings.flags = IWM_SCAN_CONFIG_FLAG_ACTIVATE | IWM_SCAN_CONFIG_FLAG_ALLOW_CHUB_REQS |
                     IWM_SCAN_CONFIG_FLAG_SET_TX_CHAINS | IWM_SCAN_CONFIG_FLAG_SET_RX_CHAINS |
                     IWM_SCAN_CONFIG_FLAG_SET_AUX_STA_ID | IWM_SCAN_CONFIG_FLAG_SET_ALL_TIMES |
                     IWM_SCAN_CONFIG_FLAG_SET_LEGACY_RATES | IWM_SCAN_CONFIG_FLAG_SET_MAC_ADDR |
                     IWM_SCAN_CONFIG_FLAG_SET_CHANNEL_FLAGS | IWM_SCAN_CONFIG_FLAG_CLEAR_FRAGMENTED |
                     IWM_SCAN_CONFIG_N_CHANNELS(channel_count_);
    settings.tx_chains = nvm.tx_antennas;
    settings.rx_chains = nvm.rx_antennas;
    constexpr uint32_t rates = IWM_SCAN_CONFIG_RATE_6M | IWM_SCAN_CONFIG_RATE_9M | IWM_SCAN_CONFIG_RATE_12M |
                               IWM_SCAN_CONFIG_RATE_18M | IWM_SCAN_CONFIG_RATE_24M | IWM_SCAN_CONFIG_RATE_36M |
                               IWM_SCAN_CONFIG_RATE_48M | IWM_SCAN_CONFIG_RATE_54M | IWM_SCAN_CONFIG_RATE_1M |
                               IWM_SCAN_CONFIG_RATE_2M | IWM_SCAN_CONFIG_RATE_5M | IWM_SCAN_CONFIG_RATE_11M;
    settings.legacy_rates = rates | IWM_SCAN_CONFIG_SUPPORTED_RATE(rates);
    settings.active_dwell = ACTIVE_DWELL_TU;
    settings.passive_dwell = PASSIVE_DWELL_TU;
    settings.fragmented_dwell = FRAGMENTED_DWELL_TU;
    settings.extended_dwell = EXTENDED_DWELL_TU;
    settings.auxiliary_station = AUX_STATION;
    __builtin_memcpy(settings.mac, nvm.mac, sizeof(nvm.mac));
    __builtin_memcpy(command.channels, channels_, channel_count_);
    return boot_.send_command(IWM_WIDE_ID(IWM_LONG_GROUP, IWM_SCAN_CFG_CMD), &command, sizeof(command));
}

void Scan8260::receive_phy(const RxNotification &packet)
{
    ++phy_notifications_;
    channel_ = 0;
    rssi_dbm_ = -256;
    if (packet.bytes < PHY_BYTES)
    {
        ++short_phy_;
        return;
    }
    uint16_t channel = read16(packet.data + 22);
    device_timestamp_ = read32(packet.data + 4);
    for (unsigned i = 0; i < channel_count_; ++i)
        if (channels_[i] == channel) channel_ = uint8_t(channel);
    if (!channel_)
    {
        ++unmatched_phy_;
        return;
    }
    ++valid_phy_;
    uint32_t energy = read32(packet.data + 24 + sizeof(uint32_t) * IWM_RX_INFO_ENERGY_ANT_ABC_IDX);
    for (unsigned i = 0; i < 3; ++i)
    {
        int dbm = -int((energy >> (8 * i)) & 0xff);
        if (dbm < 0 && dbm > rssi_dbm_) rssi_dbm_ = int16_t(dbm);
    }
}

bool decode_mpdu8260(const RxNotification &packet, RxMpdu8260 &mpdu, MpduReject8260 *reject)
{
    if (reject) *reject = MpduReject8260::Format;
    if (packet.id != IWM_REPLY_RX_MPDU_CMD || !(packet.sequence & 0x8000) ||
        packet.bytes < MPDU_HEADER_BYTES + MPDU_STATUS_BYTES + MANAGEMENT_HEADER_BYTES)
        return false;
    unsigned bytes = read16(packet.data);
    if (bytes < MANAGEMENT_HEADER_BYTES || bytes > packet.bytes - MPDU_HEADER_BYTES - MPDU_STATUS_BYTES) return false;
    const auto *frame = packet.data + MPDU_HEADER_BYTES;
    uint32_t status = read32(frame + bytes);
    constexpr uint32_t good = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK;
    if ((status & good) != good)
    {
        if (reject)
            *reject = status & IWM_RX_MPDU_RES_STATUS_OVERRUN_OK ? MpduReject8260::Crc : MpduReject8260::Overrun;
        return false;
    }
    mpdu = {frame, bytes, status};
    if (reject) *reject = MpduReject8260::None;
    return true;
}

BeaconReject8260 decode_beacon_diagnostic8260(const RxMpdu8260 &mpdu, uint8_t channel,
                                              uint32_t device_timestamp, AccessPoint8260 &point)
{
    constexpr unsigned fixed_bytes = MANAGEMENT_HEADER_BYTES + BEACON_FIXED_BYTES;
    if (!channel) return BeaconReject8260::NoChannel;
    if (mpdu.bytes < fixed_bytes) return BeaconReject8260::ShortFrame;
    const auto *frame = mpdu.frame;
    if ((frame[0] != 0x80 && frame[0] != 0x50) || (frame[1] & 0xc7) || (read16(frame + 22) & 0x000f))
        return BeaconReject8260::FrameControl;

    point = {};
    point.channel = channel;
    point.device_timestamp = device_timestamp;
    point.tsf = uint64_t(read32(frame + 24)) | (uint64_t(read32(frame + 28)) << 32);
    point.beacon_interval = read16(frame + 32);
    point.capabilities = read16(frame + 34);
    if (!(point.capabilities & 1) || !point.beacon_interval) return BeaconReject8260::InvalidCapabilities;
    if ((frame[16] & 1) || __builtin_memcmp(frame + 10, frame + 16, sizeof(point.bssid)) != 0)
        return BeaconReject8260::InvalidBssid;
    constexpr uint8_t zero[6] = {};
    if (__builtin_memcmp(frame + 16, zero, sizeof(zero)) == 0) return BeaconReject8260::InvalidBssid;
    __builtin_memcpy(point.bssid, frame + 16, sizeof(point.bssid));
    bool ssid_seen = false;
    for (size_t offset = fixed_bytes; offset < mpdu.bytes;)
    {
        if (mpdu.bytes - offset < 2) return BeaconReject8260::MalformedIe;
        unsigned id = frame[offset++], length = frame[offset++];
        if (length > mpdu.bytes - offset) return BeaconReject8260::MalformedIe;
        if (id == 0)
        {
            if (ssid_seen || length > sizeof(point.ssid)) return BeaconReject8260::InvalidSsid;
            ssid_seen = true;
            point.ssid_bytes = uint8_t(length);
            __builtin_memcpy(point.ssid, frame + offset, length);
        }
        else if (id == 1 || id == 50)
        {
            if (!length || (id == 1 && length > 8)) return BeaconReject8260::InvalidRates;
            for (unsigned i = 0; i < length; ++i)
            {
                unsigned j = 0;
                uint8_t rate = frame[offset + i];
                while (j < sizeof(LEGACY_RATES_500_KBPS) && LEGACY_RATES_500_KBPS[j] != (rate & 0x7f)) ++j;
                if (j < sizeof(LEGACY_RATES_500_KBPS))
                {
                    point.rates |= 1U << j;
                    if (rate & 0x80) point.basic_rates |= 1U << j;
                }
                else if (rate & 0x80) point.unsupported_basic_rate = true;
            }
        }
        else if (id == 3)
        {
            if (length != 1 || frame[offset] != point.channel) return BeaconReject8260::ChannelMismatch;
        }
        else if (id == 5 && frame[0] == 0x80)
        {
            if (length < 4 || !frame[offset + 1] || frame[offset] >= frame[offset + 1])
                return BeaconReject8260::InvalidTim;
            point.dtim_count = frame[offset];
            point.dtim_period = frame[offset + 1];
        }
        else if (id == 48 && length >= 2)
        {
            if (point.rsn_bytes || read16(frame + offset) != 1) return BeaconReject8260::InvalidRsn;
            point.rsn_bytes = uint8_t(length);
            __builtin_memcpy(point.rsn, frame + offset, length);
        }
        offset += length;
    }
    return ssid_seen ? BeaconReject8260::None : BeaconReject8260::MissingSsid;
}

bool decode_beacon8260(const RxMpdu8260 &mpdu, uint8_t channel, uint32_t device_timestamp, AccessPoint8260 &point)
{
    return decode_beacon_diagnostic8260(mpdu, channel, device_timestamp, point) == BeaconReject8260::None;
}

void Scan8260::receive_frame(const RxNotification &packet)
{
    ++frames_;
    RxMpdu8260 mpdu;
    AccessPoint8260 point;
    if (!decode_mpdu8260(packet, mpdu))
    {
        ++invalid_mpdus_;
        return;
    }
    if (!channel_)
    {
        ++no_phy_channel_;
        return;
    }
    if (mpdu.frame[0] != 0x80 && mpdu.frame[0] != 0x50)
    {
        ++non_beacons_;
        return;
    }
    switch (decode_beacon_diagnostic8260(mpdu, channel_, device_timestamp_, point))
    {
    case BeaconReject8260::None: ++decoded_beacons_; break;
    case BeaconReject8260::ShortFrame: ++rejected_short_frame_; return;
    case BeaconReject8260::FrameControl: ++rejected_frame_control_; return;
    case BeaconReject8260::InvalidBssid: ++rejected_bssid_; return;
    case BeaconReject8260::InvalidCapabilities: ++rejected_capabilities_; return;
    case BeaconReject8260::MalformedIe: ++rejected_ie_; return;
    case BeaconReject8260::InvalidSsid: ++rejected_ssid_; return;
    case BeaconReject8260::InvalidRates: ++rejected_rates_; return;
    case BeaconReject8260::ChannelMismatch: ++rejected_channel_; return;
    case BeaconReject8260::InvalidTim: ++rejected_tim_; return;
    case BeaconReject8260::InvalidRsn: ++rejected_rsn_; return;
    case BeaconReject8260::MissingSsid: ++missing_ssid_; return;
    case BeaconReject8260::NoChannel: ++no_phy_channel_; return;
    }
    point.rssi_dbm = rssi_dbm_;

    auto &result = *results_;
    unsigned slot = result.count, weakest = 0;
    for (unsigned i = 0; i < result.count; ++i)
    {
        const auto &seen = result.points[i];
        if (__builtin_memcmp(seen.bssid, point.bssid, sizeof(point.bssid)) == 0)
        {
            slot = i;
            if (!point.ssid_bytes && seen.ssid_bytes)
            {
                point.ssid_bytes = seen.ssid_bytes;
                __builtin_memcpy(point.ssid, seen.ssid, seen.ssid_bytes);
            }
            if (!point.dtim_period && seen.dtim_period && point.channel == seen.channel)
            {
                point.dtim_period = seen.dtim_period;
                point.dtim_count = seen.dtim_count;
                point.device_timestamp = seen.device_timestamp;
                point.tsf = seen.tsf;
            }
            break;
        }
        if (seen.rssi_dbm < result.points[weakest].rssi_dbm) weakest = i;
    }
    if (slot == result.count)
    {
        if (result.count < sizeof(result.points) / sizeof(result.points[0])) ++result.count;
        else
        {
            if (point.rssi_dbm <= result.points[weakest].rssi_dbm) return;
            slot = weakest;
        }
    }
    result.points[slot] = point;
}

ScanProgress8260 Scan8260::progress() const
{
    return {channel_count_, phy_notifications_, valid_phy_, short_phy_, unmatched_phy_, frames_, invalid_mpdus_,
            no_phy_channel_, non_beacons_, decoded_beacons_, rejected_short_frame_, rejected_frame_control_,
            rejected_bssid_, rejected_capabilities_, rejected_ie_, rejected_ssid_, rejected_rates_, rejected_channel_,
            rejected_tim_, rejected_rsn_, missing_ssid_, candidates_, completion_, complete_};
}

void Scan8260::receive(void *context, const RxNotification &packet)
{
    auto &scan = *static_cast<Scan8260 *>(context);
    if (!(packet.sequence & 0x8000) || scan.complete_) return;
    switch (packet.id)
    {
    case IWM_REPLY_RX_PHY_CMD: scan.receive_phy(packet); break;
    case IWM_REPLY_RX_MPDU_CMD: scan.receive_frame(packet); break;
    case IWM_SCAN_COMPLETE_UMAC:
    case IWM_WIDE_ID(IWM_LONG_GROUP, IWM_SCAN_COMPLETE_UMAC):
        if (packet.bytes == 16 && read32(packet.data) == scan.uid_)
        {
            scan.completion_ = packet.data[6];
            scan.complete_ = true;
        }
        break;
    }
}

BootError Scan8260::wait_for_scan()
{
    uint64_t start = transport_.now_us();
    for (unsigned tries = 0; tries < SCAN_TIMEOUT_US / 1000;)
    {
        if (!transport_.radio_enabled()) return BootError::RadioDisabled;
        if (complete_) return completion_ == IWM_SCAN_OFFLOAD_COMPLETED ? BootError::None : BootError::ScanFailed;
        if (transport_.now_us() - start >= SCAN_TIMEOUT_US) break;
        ++tries;
        transport_.delay_us(1000);
        auto error = boot_.poll_rx();
        if (error != BootError::None) return error;
    }
    return BootError::ScanTimeout;
}

BootError Scan8260::run(const FirmwareView &fw, const Nvm8260 &nvm, ScanResults8260 &results)
{
    results.count = 0;
    channel_count_ = 0;
    phy_notifications_ = valid_phy_ = short_phy_ = unmatched_phy_ = 0;
    frames_ = invalid_mpdus_ = no_phy_channel_ = non_beacons_ = decoded_beacons_ = 0;
    rejected_short_frame_ = rejected_frame_control_ = rejected_bssid_ = rejected_capabilities_ = rejected_ie_ = 0;
    rejected_ssid_ = rejected_rates_ = rejected_channel_ = rejected_tim_ = rejected_rsn_ = missing_ssid_ = 0;
    candidates_ = 0;
    complete_ = false;
    completion_ = 0;
    step_ = "scan API";
    if (fw.scan_channels != CHANNEL_SLOTS || !flag(fw.capabilities, IWM_UCODE_TLV_CAPA_DQA_SUPPORT) ||
        !flag(fw.capabilities, IWM_UCODE_TLV_CAPA_UMAC_SCAN) || !flag(fw.api, IWM_UCODE_TLV_API_ADAPTIVE_DWELL) ||
        flag(fw.api, IWM_UCODE_TLV_API_ADAPTIVE_DWELL_V2) || flag(fw.api, IWM_UCODE_TLV_API_SCAN_EXT_CHAN_VER))
        return BootError::UnsupportedScanApi;

    step_ = "scan channel selection";
    for (const auto &channel : nvm.channels)
        if ((channel.factory_flags & channel.regulatory_flags) & IWM_NVM_CHANNEL_VALID)
            channels_[channel_count_++] = channel.number;
    if (!channel_count_) return BootError::NoScanChannels;

    if (!configured_)
    {
        step_ = "scan auxiliary station";
        auto error = add_aux_station(flag(fw.api, IWM_UCODE_TLV_API_STA_TYPE));
        if (error != BootError::None) return error;
        step_ = "scan PHY contexts";
        error = add_phy_contexts(nvm, channels_[0]);
        if (error != BootError::None) return error;
        configured_ = true;
    }
    step_ = "scan configuration";
    auto error = configure(nvm);
    if (error != BootError::None) return error;

    struct
    {
        ScanRequest request;
        ScanChannel channels[CHANNEL_SLOTS];
        ScanTail tail;
    } command = {};
    static_assert(sizeof(command) == 1684);
    auto &req = command.request;
    req.uid = uid_;
    req.out_of_channel_priority = req.priority = IWM_SCAN_PRIORITY_HIGH;
    req.general_flags = IWM_UMAC_SCAN_GEN_FLAGS_PASS_ALL | IWM_UMAC_SCAN_GEN_FLAGS_PASSIVE |
                        IWM_UMAC_SCAN_GEN_FLAGS_ITER_COMPLETE | IWM_UMAC_SCAN_GEN_FLAGS_ADAPTIVE_DWELL;
    req.active_dwell = ACTIVE_DWELL_TU;
    req.passive_dwell = PASSIVE_DWELL_TU;
    req.fragmented_dwell = FRAGMENTED_DWELL_TU;
    req.default_aps = 2;
    req.social_aps = 10;
    req.max_budget = 300;
    req.channel_count = uint8_t(channel_count_);
    for (unsigned i = 0; i < channel_count_; ++i)
        command.channels[i] = {0, channels_[i], 1, 0};
    command.tail.schedule[0].iterations = 1;
    fill_probe_template(command.tail, nvm.mac);

    step_ = "passive scan";
    results_ = &results;
    channel_ = 0;
    boot_.set_rx_handler(receive, this);
    error = boot_.send_command(IWM_WIDE_ID(IWM_LONG_GROUP, IWM_SCAN_REQ_UMAC), &command, sizeof(command));
    if (error == BootError::None) error = wait_for_scan();
    boot_.set_rx_handler(nullptr, nullptr);
    results_ = nullptr;
    uid_ += 1U << IWM_UMAC_SCAN_UID_SEQ_OFFSET;
    candidates_ = results.count;
    if (error != BootError::None) results.count = 0;
    return error;
}
}
