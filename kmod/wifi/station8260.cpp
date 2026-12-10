// Copyright (c) 2014, 2016 genua gmbh <info@genua.de>
// Copyright (c) 2014 Fixup Software Ltd.
// Copyright (c) 2017 Stefan Sperling <stsp@openbsd.org>
// Copyright (c) 2005-2013 Intel Corporation
// Copyright (c) 2013-2015 Intel Mobile Communications GmbH
// Copyright (c) 2016 Intel Deutschland GmbH
// SPDX-License-Identifier: ISC AND BSD-3-Clause
// Firmware context operations reference OpenBSD if_iwm.c. See NOTICE.iwm.
#include "station8260.h"
#include "upstream/iwm-registers.h"
#include "wire80211.h"

namespace wifi
{
namespace
{
constexpr uint32_t CONTEXT = 0;
constexpr uint8_t AP_STATION = 0;
constexpr uint16_t LISTEN_INTERVAL = 10;
constexpr uint8_t AUTHENTICATION = 0xb0, ASSOCIATION_RESPONSE = 0x10;
constexpr uint16_t SHORT_PREAMBLE = 0x0020, SHORT_SLOT = 0x0400;

bool has_bit(const uint32_t *words, unsigned bit)
{
    return (words[bit / 32] >> (bit % 32)) & 1;
}

uint32_t legacy_rate(const AccessPoint8260 &ap, uint8_t antennas)
{
    constexpr uint8_t codes[] = {IWM_RATE_1M_PLCP, IWM_RATE_2M_PLCP, IWM_RATE_5M_PLCP, IWM_RATE_11M_PLCP,
                                 IWM_RATE_6M_PLCP, IWM_RATE_9M_PLCP, IWM_RATE_12M_PLCP, IWM_RATE_18M_PLCP,
                                 IWM_RATE_24M_PLCP, IWM_RATE_36M_PLCP, IWM_RATE_48M_PLCP, IWM_RATE_54M_PLCP};
    const uint16_t allowed = ap.channel == 14 ? 0x00f : ap.channel > 14 ? 0xff0 : 0xfff;
    uint16_t rates = ap.basic_rates & allowed;
    if (!rates) rates = ap.rates & allowed;
    if (!rates || !antennas) return 0;
    unsigned index = __builtin_ctz(unsigned(rates));
    unsigned first_antenna = 1U << __builtin_ctz(unsigned(antennas));
    return codes[index] | (index < 4 ? IWM_RATE_MCS_CCK_MSK : 0) | (first_antenna << IWM_RATE_MCS_ANT_POS);
}

uint8_t *put_ie(uint8_t *out, uint8_t type, const uint8_t *data, uint8_t bytes)
{
    *out++ = type;
    *out++ = bytes;
    __builtin_memcpy(out, data, bytes);
    return out + bytes;
}
}

BootError Station8260::configure_mac(uint32_t action)
{
    struct __attribute__((packed))
    {
        uint32_t id, action, type, tsf_id;
        uint8_t node[6];
        uint16_t reserved_node;
        uint8_t bssid[6];
        uint16_t reserved_bssid;
        uint32_t cck_rates, ofdm_rates, protection, preamble, slot, filter, qos;
        struct
        {
            uint16_t cw_min, cw_max;
            uint8_t aifs, fifo_mask;
            uint16_t txop;
        } ac[5];
        uint32_t is_associated, dtim_time;
        uint64_t dtim_tsf;
        uint32_t beacon_interval, beacon_reciprocal, dtim_interval, dtim_reciprocal;
        uint32_t listen_interval, aid, beacon_arrival;
        uint32_t reserved_type;
    } mac = {};
    static_assert(sizeof(mac) == 148 && __builtin_offsetof(decltype(mac), is_associated) == 100);
    mac.id = CONTEXT;
    mac.action = action;
    mac.type = IWM_FW_MAC_TYPE_BSS_STA;
    mac.tsf_id = IWM_TSF_ID_A;
    __builtin_memcpy(mac.node, nvm_.mac, sizeof(mac.node));
    __builtin_memcpy(mac.bssid, ap_.bssid, sizeof(mac.bssid));
    mac.cck_rates = (ap_.basic_rates & 0x0f) | 1U;
    mac.ofdm_rates = (ap_.basic_rates >> 4) | 1U | (1U << 2) | (1U << 4);
    if (ap_.channel <= 14)
    {
        if (ap_.capabilities & SHORT_PREAMBLE) mac.preamble = IWM_MAC_FLG_SHORT_PREAMBLE;
        if (ap_.capabilities & SHORT_SLOT) mac.slot = IWM_MAC_FLG_SHORT_SLOT;
    }
    mac.filter = IWM_MAC_FILTER_ACCEPT_GRP | IWM_MAC_FILTER_IN_BEACON |
                 IWM_MAC_FILTER_DIS_DECRYPT | IWM_MAC_FILTER_DIS_GRP_DECRYPT;
    // Legacy DCF association. Only the best-effort queue is enabled.
    mac.ac[IWM_TX_FIFO_BE] = {uint16_t(ap_.rates & 0x0f ? 31 : 15), 1023, 2, 1U << IWM_TX_FIFO_BE, 0};
    if (aid_)
    {
        const uint32_t offset = uint32_t(ap_.dtim_count) * ap_.beacon_interval * 1024;
        mac.is_associated = 1;
        mac.dtim_time = ap_.device_timestamp + offset;
        mac.dtim_tsf = ap_.tsf + offset;
        mac.beacon_interval = ap_.beacon_interval;
        mac.beacon_reciprocal = 0xffffffffU / mac.beacon_interval;
        mac.dtim_interval = uint32_t(ap_.beacon_interval) * ap_.dtim_period;
        mac.dtim_reciprocal = 0xffffffffU / mac.dtim_interval;
        mac.listen_interval = LISTEN_INTERVAL;
        mac.aid = aid_;
        mac.beacon_arrival = ap_.device_timestamp;
    }
    return boot_.send_command(IWM_MAC_CONTEXT_CMD, &mac, sizeof(mac));
}

BootError Station8260::bind(const FirmwareView &fw)
{
    const bool cdb = has_bit(fw.capabilities, IWM_UCODE_TLV_CAPA_BINDING_CDB_SUPPORT);
    struct
    {
        uint32_t id, action, macs[3], phy, lmac;
    } binding = {CONTEXT, IWM_FW_CTXT_ACTION_ADD, {CONTEXT, IWM_FW_CTXT_INVALID, IWM_FW_CTXT_INVALID},
                 CONTEXT, IWM_LMAC_24G_INDEX};
    if (ap_.channel > 14 && has_bit(fw.capabilities, IWM_UCODE_TLV_CAPA_CDB_SUPPORT)) binding.lmac = IWM_LMAC_5G_INDEX;
    uint32_t status = 0;
    CommandReply reply = {&status, sizeof(status)};
    auto error = boot_.send_command(IWM_BINDING_CONTEXT_CMD, &binding, cdb ? sizeof(binding) : sizeof(binding) - 4,
                                    &reply);
    if (error != BootError::None) return error;
    return reply.bytes == sizeof(status) && !status ? BootError::None : BootError::CommandRejected;
}

BootError Station8260::protect_session()
{
    // Hold the PHY on channel through the authentication and association
    // exchanges; normal scheduler quotas take over once associated.
    struct
    {
        uint32_t id, action, type, apply_time, max_delay, dependency, interval, duration;
        uint8_t repeat, max_fragments;
        uint16_t policy;
    } event = {CONTEXT, IWM_FW_CTXT_ACTION_ADD, IWM_TE_BSS_STA_AGGRESSIVE_ASSOC, 0, ap_.beacon_interval / 2U,
               0, 1, 1000, 1, IWM_TE_V2_FRAG_NONE, IWM_T2_V2_START_IMMEDIATELY};
    static_assert(sizeof(event) == 36);
    uint32_t response[4] = {};
    CommandReply reply = {response, sizeof(response)};
    auto error = boot_.send_command(IWM_TIME_EVENT_CMD, &event, sizeof(event), &reply);
    if (error != BootError::None) return error;
    if (reply.bytes != sizeof(response) || response[0] || response[1] != event.type || response[3] != CONTEXT)
        return BootError::CommandRejected;
    transport_.delay_us(100);
    return BootError::None;
}

BootError Station8260::configure_run(const FirmwareView &fw)
{
    step_ = "associated MAC context";
    auto error = configure_mac(IWM_FW_CTXT_ACTION_MODIFY);
    if (error != BootError::None) return error;

    step_ = "multicast filter";
    uint8_t filter[12] = {1, 0, 0, 1};
    __builtin_memcpy(filter + 4, ap_.bssid, 6);
    error = boot_.send_command(IWM_MCAST_FILTER_CMD, filter, sizeof(filter));
    if (error != BootError::None || has_bit(fw.capabilities, IWM_UCODE_TLV_CAPA_DYNAMIC_QUOTA)) return error;

    step_ = "binding quota";
    uint32_t quotas[16] = {};
    unsigned stride = has_bit(fw.api, IWM_UCODE_TLV_API_QUOTA_LOW_LATENCY) ? 4 : 3;
    quotas[0] = CONTEXT;
    quotas[1] = IWM_MAX_QUOTA;
    for (unsigned i = 1; i < 4; ++i) quotas[i * stride] = IWM_FW_CTXT_INVALID;
    return boot_.send_command(IWM_TIME_QUOTA_CMD, quotas, 4 * stride * sizeof(quotas[0]));
}

BootError Station8260::exchange(const uint8_t *frame, size_t bytes, uint8_t expected)
{
    expected_ = expected;
    received_ = accepted_ = false;
    response_status_ = 0;
    for (unsigned attempt = 0; attempt < 2; ++attempt)
    {
        auto error = send(frame, bytes);
        if (error != BootError::None && error != BootError::TxRejected) return error;
        const uint64_t start = transport_.now_us();
        while (!received_ && transport_.now_us() - start < 160000)
        {
            error = poll();
            if (error != BootError::None) return error;
            if (!received_) transport_.delay_us(1000);
        }
        if (received_) return accepted_ ? BootError::None : BootError::AssociationRejected;
    }
    return BootError::AssociationTimeout;
}

BootError Station8260::associate(const FirmwareView &fw, const uint8_t *rsn_ie, size_t rsn_bytes,
                                 StationReceive receive_data, void *context)
{
    if (!ap_.dtim_period || !ap_.ssid_bytes || ap_.unsupported_basic_rate || !can_associate8260(nvm_, ap_.channel) ||
        rsn_bytes > 257 || (rsn_bytes && !rsn_ie))
        return BootError::InvalidArgument;
    tx_rate_ = legacy_rate(ap_, nvm_.tx_antennas);
    if (!tx_rate_) return BootError::InvalidArgument;
    receive_data_ = receive_data;
    receive_context_ = context;
    boot_.set_rx_handler(receive, this);

    step_ = "station PHY context";
    auto error = configure_phy8260(boot_, nvm_, CONTEXT, IWM_FW_CTXT_ACTION_MODIFY, ap_.channel);
    if (error != BootError::None) return error;
    step_ = "station MAC context";
    error = configure_mac(IWM_FW_CTXT_ACTION_ADD);
    if (error != BootError::None) return error;
    step_ = "PHY binding";
    error = bind(fw);
    if (error != BootError::None) return error;
    step_ = "station transmit queue";
    error = boot_.start_station_tx(AP_STATION);
    if (error != BootError::None) return error;
    step_ = "access point station context";
    error = add_station8260(boot_, has_bit(fw.api, IWM_UCODE_TLV_API_STA_TYPE), AP_STATION, IWM_STA_LINK, CONTEXT,
                            1U << IWM_DQA_MIN_MGMT_QUEUE, ap_.bssid);
    if (error != BootError::None) return error;
    step_ = "association time event";
    error = protect_session();
    if (error != BootError::None) return error;

    uint8_t frame[HEADER_80211 + 4 + 34 + 16 + 257] = {};
    __builtin_memcpy(frame + 4, ap_.bssid, 6);
    __builtin_memcpy(frame + 10, nvm_.mac, 6);
    __builtin_memcpy(frame + 16, ap_.bssid, 6);
    frame[0] = AUTHENTICATION;
    frame[HEADER_80211 + 2] = 1; // Open System authentication, request transaction.
    step_ = "Open System authentication";
    error = exchange(frame, HEADER_80211 + 6, AUTHENTICATION);
    if (error != BootError::None) return error;

    frame[0] = 0;
    const uint16_t capabilities = 1U | (ap_.capabilities & (SHORT_PREAMBLE | SHORT_SLOT)) | (rsn_bytes ? 0x10U : 0U);
    put_le16(frame + HEADER_80211, capabilities);
    put_le16(frame + HEADER_80211 + 2, LISTEN_INTERVAL);
    auto *tail = put_ie(frame + HEADER_80211 + 4, 0, ap_.ssid, ap_.ssid_bytes);
    uint8_t rates[sizeof(LEGACY_RATES_500_KBPS)];
    unsigned count = 0;
    const unsigned first_rate = ap_.channel > 14 ? 4 : 0;
    const unsigned last_rate = ap_.channel == 14 ? 4 : sizeof(rates);
    for (unsigned i = first_rate; i < last_rate; ++i)
    {
        if (!(ap_.rates & (1U << i))) continue;
        rates[count++] = LEGACY_RATES_500_KBPS[i] | (ap_.basic_rates & (1U << i) ? 0x80 : 0);
    }
    tail = put_ie(tail, 1, rates, count > 8 ? 8 : count);
    if (count > 8) tail = put_ie(tail, 50, rates + 8, count - 8);
    if (rsn_bytes)
    {
        __builtin_memcpy(tail, rsn_ie, rsn_bytes);
        tail += rsn_bytes;
    }
    step_ = "association request";
    error = exchange(frame, tail - frame, ASSOCIATION_RESPONSE);
    expected_ = 0;
    if (error != BootError::None) return error;
    last_beacon_ = transport_.now_us();
    error = configure_run(fw);
    if (error == BootError::None) step_ = "associated";
    return error;
}

BootError Station8260::poll()
{
    auto error = boot_.poll_rx();
    if (error != BootError::None) return error;
    if (!transport_.radio_enabled()) return BootError::RadioDisabled;
    uint64_t beacon_timeout = 16ULL * ap_.beacon_interval * 1024;
    if (beacon_timeout < 8000000) beacon_timeout = 8000000;
    if (beacon_timeout > 15000000) beacon_timeout = 15000000;
    if (departure_subtype_ || (last_beacon_ && transport_.now_us() - last_beacon_ >= beacon_timeout))
        return BootError::Disconnected;
    return BootError::None;
}

void Station8260::receive_frame(const RxMpdu8260 &mpdu)
{
    const auto *frame = mpdu.frame;
    if ((frame[0] & 0x0f) == 8)
    {
        if (aid_ && !departure_subtype_ && receive_data_)
        {
            ++rx_radio_.data;
            if (frame[1] & 8) ++rx_radio_.retries;
            receive_data_(receive_context_, mpdu);
        }
        return;
    }
    if ((frame[0] & 0x0f) || (frame[1] & 0xc7) || (get_le16(frame + 22) & 0x0f) ||
        !same_mac(frame + 10, ap_.bssid) || !same_mac(frame + 16, ap_.bssid)) return;

    if (frame[0] == 0x80)
    {
        AccessPoint8260 beacon;
        if (decode_beacon8260(mpdu, ap_.channel, device_timestamp_, beacon))
        {
            if (aid_) last_beacon_ = transport_.now_us();
            ++rx_radio_.beacons;
            rx_radio_.beacon_rssi = rx_radio_.phy_rssi;
            if (beacon.dtim_period)
            {
                ap_.device_timestamp = beacon.device_timestamp;
                ap_.tsf = beacon.tsf;
                ap_.dtim_period = beacon.dtim_period;
                ap_.dtim_count = beacon.dtim_count;
            }
        }
        return;
    }

    const auto *body = frame + HEADER_80211;
    if (aid_ && !departure_subtype_ && (frame[0] == 0xc0 || frame[0] == 0xa0) &&
        mpdu.bytes >= HEADER_80211 + 2 && ((frame[4] & 1) || same_mac(frame + 4, nvm_.mac)))
    {
        departure_subtype_ = frame[0];
        departure_reason_ = get_le16(body);
    }
    if (!expected_ || received_ || frame[0] != expected_ || !same_mac(frame + 4, nvm_.mac) ||
        mpdu.bytes < HEADER_80211 + 6) return;

    if (frame[0] == AUTHENTICATION)
    {
        if (get_le16(body) || get_le16(body + 2) != 2) return;
        response_status_ = get_le16(body + 4);
        accepted_ = !response_status_;
    }
    else
    {
        uint16_t aid = get_le16(body + 4) & 0x3fffU;
        response_status_ = get_le16(body + 2);
        accepted_ = !response_status_ && aid && aid <= 2007;
        if (accepted_) aid_ = aid;
    }
    received_ = true;
}

void Station8260::receive(void *context, const RxNotification &packet)
{
    auto &station = *static_cast<Station8260 *>(context);
    if (packet.id == IWM_REPLY_RX_PHY_CMD && packet.bytes >= 68)
    {
        station.device_timestamp_ = get_le32(packet.data + 4);
        ++station.rx_radio_.phy;
        const auto energy = get_le32(packet.data + 24 + sizeof(uint32_t) * IWM_RX_INFO_ENERGY_ANT_ABC_IDX);
        int rssi = -256;
        for (unsigned i = 0; i < 3; ++i)
        {
            const int dbm = -int((energy >> (8 * i)) & 0xff);
            if (dbm < 0 && dbm > rssi) rssi = dbm;
        }
        station.rx_radio_.phy_rssi = rssi == -256 ? 0 : rssi;
        return;
    }
    if (packet.id != IWM_REPLY_RX_MPDU_CMD) return;
    ++station.rx_radio_.mpdu;
    RxMpdu8260 mpdu;
    MpduReject8260 reject;
    if (decode_mpdu8260(packet, mpdu, &reject)) station.receive_frame(mpdu);
    else if (reject == MpduReject8260::Crc) ++station.rx_radio_.crc;
    else if (reject == MpduReject8260::Overrun) ++station.rx_radio_.overrun;
    else ++station.rx_radio_.format;
}
}
