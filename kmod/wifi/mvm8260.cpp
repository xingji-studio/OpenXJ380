// SPDX-License-Identifier: ISC AND BSD-3-Clause
/*
 * INIT and runtime sequencing adapted from OpenBSD iwm. See NOTICE.iwm for
 * the original notices and terms and upstream/SOURCE.json for the revision.
 * Copyright (c) 2014, 2016 genua gmbh <info@genua.de>
 * Copyright (c) 2014 Fixup Software Ltd.
 * Copyright (c) 2017 Stefan Sperling <stsp@openbsd.org>
 * Copyright (c) 2007-2010 Damien Bergamini <damien.bergamini@free.fr>
 * Copyright (c) 2005-2013 Intel Corporation
 * Copyright (c) 2013-2015 Intel Mobile Communications GmbH
 * Copyright (c) 2016 Intel Deutschland GmbH
 */
#include "mvm8260.h"
#include "upstream/iwm-registers.h"

namespace wifi
{
namespace
{
constexpr uint32_t CALIBRATION_TIMEOUT_US = 2000000;
constexpr uint16_t NVM_INVALID_ADDRESS = 1;
constexpr unsigned NVM_HEADER_BYTES = 8;
constexpr uint16_t NVM_READ_CHUNK_BYTES = 2 * 1024;
constexpr uint8_t CHANNEL_NUMBERS[] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 84, 88, 92, 96, 100, 104, 108, 112, 116, 120,
    124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165, 169, 173, 177, 181,
};
constexpr unsigned CHANNEL_COUNT = sizeof(CHANNEL_NUMBERS);
static_assert(CHANNEL_COUNT == sizeof(Nvm8260::channels) / sizeof(NvmChannel8260));

uint16_t read16(const uint8_t *data)
{
    return uint16_t(data[0] | uint16_t(data[1]) << 8);
}

uint32_t read32(const uint8_t *data)
{
    return uint32_t(read16(data)) | uint32_t(read16(data + 2)) << 16;
}

bool flag_set(const uint32_t *words, unsigned bit)
{
    return (words[bit / 32] & (1U << (bit % 32))) != 0;
}

bool valid_mac(const uint8_t *mac)
{
    constexpr uint8_t reserved[] = {0x02, 0xcc, 0xaa, 0xff, 0xee, 0x00};
    uint8_t bits = 0;
    for (unsigned i = 0; i < 6; ++i) bits |= mac[i];
    return bits && !(mac[0] & 1) && __builtin_memcmp(mac, reserved, sizeof(reserved)) != 0;
}
}

BootError Mvm8260::load(const FirmwareView &firmware, ImageType image)
{
    const bool init = image == ImageType::Init;
    step_ = init ? "INIT ALIVE" : "runtime ALIVE";
    auto error = boot_.boot(firmware, image);
    if (error != BootError::None) return error;
    if (!transport_.radio_enabled()) return BootError::RadioDisabled;
    step_ = init ? "INIT command queue" : "runtime command queue";
    error = boot_.start_commands(firmware);
    if (error != BootError::None) return error;
    step_ = init ? "INIT paging" : "runtime paging";
    return boot_.configure_paging(firmware, image);
}

BootError Mvm8260::read_nvm_chunk(uint16_t section, uint16_t offset, uint8_t *data, uint16_t capacity,
                                  uint16_t &used)
{
    // Firmware NVM_ACCESS fills a maximum-sized read without overrunning the
    // section. Keep only the prefix this caller consumes. x86-64 uses the
    // firmware's little endian word order, with a fixed response header.
    struct
    {
        uint8_t opcode, target;
        uint16_t section, offset, length;
    } request = {0, IWM_NVM_ACCESS_TARGET_CACHE, section, offset, NVM_READ_CHUNK_BYTES};
    static_assert(sizeof(request) == NVM_HEADER_BYTES);
    uint8_t response[NVM_HEADER_BYTES + NVM_READ_CHUNK_BYTES];
    if (capacity > NVM_READ_CHUNK_BYTES) return BootError::InvalidArgument;
    nvm_access_trace_ = {};
    nvm_access_trace_.attempted = true;
    nvm_access_trace_.section = section;
    nvm_access_trace_.offset = offset;
    nvm_access_trace_.requested = NVM_READ_CHUNK_BYTES;
    used = 0;
    CommandReply reply = {response, sizeof(response)};
    auto error = boot_.send_command(IWM_NVM_ACCESS_CMD, &request, sizeof(request), &reply);
    nvm_access_trace_.reply_bytes = uint32_t(reply.bytes);
    if (error != BootError::None) return error;
    if (reply.bytes >= NVM_HEADER_BYTES)
    {
        nvm_access_trace_.has_header = true;
        nvm_access_trace_.response_offset = read16(response);
        nvm_access_trace_.response_length = read16(response + 2);
        nvm_access_trace_.response_section = read16(response + 4);
        nvm_access_trace_.response_status = read16(response + 6);
    }
    if (reply.bytes < NVM_HEADER_BYTES || nvm_access_trace_.response_offset != offset)
        return BootError::InvalidNvm;
    uint16_t length = nvm_access_trace_.response_length, status = nvm_access_trace_.response_status;
    if (status == NVM_INVALID_ADDRESS && reply.bytes == NVM_HEADER_BYTES) return BootError::None;
    if (status || length > NVM_READ_CHUNK_BYTES || NVM_HEADER_BYTES + length > reply.bytes)
        return BootError::InvalidNvm;
    used = length < capacity ? length : capacity;
    if (used) __builtin_memcpy(data, response + NVM_HEADER_BYTES, used);
    nvm_access_trace_.used = used;
    return BootError::None;
}

BootError Mvm8260::read_mac(uint8_t (&mac)[6])
{
    constexpr unsigned offset = IWM_MAC_ADDRESS_OVERRIDE_8000 * sizeof(uint16_t);
    uint16_t used;
    uint8_t override[offset + sizeof(mac)];
    step_ = "INIT NVM MAC override";
    auto error = read_nvm_chunk(IWM_NVM_SECTION_TYPE_MAC_OVERRIDE, 0, override, sizeof(override), used);
    if (error == BootError::None && used == sizeof(override) && valid_mac(override + offset))
    {
        __builtin_memcpy(mac, override + offset, sizeof(mac));
        return BootError::None;
    }
    // The override section is optional on family 8000 adapters. Some 8260
    // firmware reports an absent section as an 8-byte NVM response with a
    // nonzero status that differs from READ_NVM_CHUNK_NOT_VALID_ADDRESS.
    const bool absent_override = error == BootError::InvalidNvm && nvm_access_trace_.has_header &&
                                 nvm_access_trace_.reply_bytes == NVM_HEADER_BYTES &&
                                 nvm_access_trace_.response_offset == 0 && nvm_access_trace_.response_status != 0;
    if (error != BootError::None && !absent_override) return error;

    uint8_t hardware[4];
    step_ = "INIT NVM hardware address";
    error = read_nvm_chunk(IWM_NVM_SECTION_TYPE_HW_8000, 0, hardware, sizeof(hardware), used);
    if (error != BootError::None) return error;
    if (!used) return BootError::InvalidNvm;

    uint32_t high, low;
    hardware_error_ = transport_.acquire_nic();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    hardware_error_ = transport_.read_peripheral(IWM_WFMP_MAC_ADDR_0, &high);
    if (hardware_error_ == HardwareError::None)
        hardware_error_ = transport_.read_peripheral(IWM_WFMP_MAC_ADDR_1, &low);
    transport_.release_nic();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    for (unsigned i = 0; i < 4; ++i) mac[i] = uint8_t(high >> (24 - i * 8));
    mac[4] = uint8_t(low >> 8);
    mac[5] = uint8_t(low);
    if (!valid_mac(mac))
    {
        step_ = "INIT NVM hardware address validation";
        return BootError::InvalidNvm;
    }
    return BootError::None;
}

BootError Mvm8260::read_nvm(uint32_t phy_config)
{
    Nvm8260 nvm = {};
    uint16_t used;
    uint8_t data[NVM_READ_CHUNK_BYTES];
    step_ = "INIT NVM software section";
    auto error = read_nvm_chunk(IWM_NVM_SECTION_TYPE_SW, 0, data, 4, used);
    if (error != BootError::None) return error;
    if (used < 2)
    {
        step_ = "INIT NVM software section length";
        return BootError::InvalidNvm;
    }
    nvm.version = read16(data);

    constexpr unsigned radio = IWM_RADIO_CFG_8000 * sizeof(uint16_t);
    constexpr unsigned sku_offset = IWM_SKU_8000 * sizeof(uint16_t);
    constexpr unsigned phy_bytes = sku_offset + sizeof(uint32_t);
    step_ = "INIT NVM PHY SKU section";
    error = read_nvm_chunk(IWM_NVM_SECTION_TYPE_PHY_SKU, 0, data, phy_bytes, used);
    if (error != BootError::None) return error;
    if (used < phy_bytes)
    {
        step_ = "INIT NVM PHY SKU section length";
        return BootError::InvalidNvm;
    }
    uint32_t radio_config = read32(data + radio), sku = read32(data + sku_offset);
    nvm.tx_antennas = (phy_config & IWM_FW_PHY_CFG_TX_CHAIN) >> IWM_FW_PHY_CFG_TX_CHAIN_POS;
    nvm.rx_antennas = (phy_config & IWM_FW_PHY_CFG_RX_CHAIN) >> IWM_FW_PHY_CFG_RX_CHAIN_POS;
    uint8_t tx_mask = IWM_NVM_RF_CFG_TX_ANT_MSK_8000(radio_config);
    uint8_t rx_mask = IWM_NVM_RF_CFG_RX_ANT_MSK_8000(radio_config);
    if (tx_mask) nvm.tx_antennas &= tx_mask;
    if (rx_mask) nvm.rx_antennas &= rx_mask;
    if (!nvm.tx_antennas || !nvm.rx_antennas)
    {
        step_ = "INIT NVM antenna configuration";
        return BootError::InvalidNvm;
    }

    step_ = "INIT NVM regulatory section";
    error = read_nvm_chunk(IWM_NVM_SECTION_TYPE_REGULATORY, 0, data, sizeof(data), used);
    if (error != BootError::None) return error;
    if (used != NVM_READ_CHUNK_BYTES)
    {
        step_ = "INIT NVM regulatory section length";
        return BootError::InvalidNvm;
    }
    for (unsigned i = 0; i < CHANNEL_COUNT; ++i)
    {
        auto &channel = nvm.channels[i];
        channel.number = CHANNEL_NUMBERS[i];
        uint32_t band = channel.number <= 14 ? IWM_NVM_SKU_CAP_BAND_24GHZ : IWM_NVM_SKU_CAP_BAND_52GHZ;
        if (sku & band) channel.factory_flags = read16(data + i * sizeof(uint16_t));
    }

    unsigned lar_word = nvm.version < 0xe39 ? IWM_NVM_LAR_OFFSET_8000_OLD : IWM_NVM_LAR_OFFSET_8000;
    unsigned lar_offset = lar_word * sizeof(uint16_t);
    unsigned lar_chunk_offset = lar_offset / NVM_READ_CHUNK_BYTES * NVM_READ_CHUNK_BYTES;
    step_ = "INIT NVM regulatory LAR field";
    // NVM_ACCESS reads fixed 2 KiB windows. Read the aligned window that
    // contains LAR, then select the field within that window.
    error = read_nvm_chunk(IWM_NVM_SECTION_TYPE_REGULATORY, lar_chunk_offset, data, sizeof(data), used);
    if (error != BootError::None) return error;
    unsigned lar_window_offset = lar_offset - lar_chunk_offset;
    if (used < lar_window_offset + sizeof(uint16_t))
    {
        step_ = "INIT NVM regulatory LAR length";
        return BootError::InvalidNvm;
    }
    nvm.lar = (read16(data + lar_window_offset) & IWM_NVM_LAR_ENABLED_8000) != 0;
    error = read_mac(nvm.mac);
    if (error == BootError::None) nvm_ = nvm;
    return error;
}

BootError Mvm8260::configure_antennas()
{
    uint32_t mask = nvm_.tx_antennas;
    return boot_.send_command(IWM_TX_ANT_CONFIGURATION_CMD, &mask, sizeof(mask));
}

BootError Mvm8260::configure_phy(const FirmwareView &firmware, ImageType image)
{
    const auto &calibration = firmware.calibration[unsigned(image)];
    uint32_t command[] = {firmware.phy_config, calibration.flow_trigger, calibration.event_trigger};
    return boot_.send_command(IWM_PHY_CONFIGURATION_CMD, command, sizeof(command));
}

void Mvm8260::receive_calibration(void *context, const RxNotification &notification)
{
    auto &mvm = *static_cast<Mvm8260 *>(context);
    if (!(notification.sequence & 0x8000)) return;
    if (notification.id == IWM_INIT_COMPLETE_NOTIF)
    {
        mvm.init_complete_ = true;
        return;
    }
    if (notification.id != IWM_CALIB_RES_NOTIF_PHY_DB) return;
    auto *data = notification.data;
    unsigned bytes = notification.bytes;
    if (bytes < 4 || bytes > sizeof(Calibration::packet) || read16(data + 2) != bytes - 4)
    {
        mvm.invalid_calibration_ = true;
        return;
    }

    uint16_t type = read16(data);
    unsigned slot;
    switch (type)
    {
    case IWM_PHY_DB_CFG:
    case IWM_PHY_DB_CALIB_NCH:
        if (bytes == 4)
        {
            mvm.invalid_calibration_ = true;
            return;
        }
        slot = type == IWM_PHY_DB_CFG ? 0 : 1;
        break;
    case IWM_PHY_DB_CALIB_CHG_PAPD:
    case IWM_PHY_DB_CALIB_CHG_TXP:
    {
        unsigned required = type == IWM_PHY_DB_CALIB_CHG_PAPD ? 6 : 10;
        if (bytes < required || read16(data + 4) >= CHANNEL_GROUPS)
        {
            mvm.invalid_calibration_ = true;
            return;
        }
        slot = 2 + read16(data + 4);
        if (type == IWM_PHY_DB_CALIB_CHG_TXP) slot += CHANNEL_GROUPS;
        break;
    }
    default:
        return;
    }
    auto &entry = mvm.calibration_[slot];
    __builtin_memcpy(entry.packet, data, bytes);
    entry.bytes = uint16_t(bytes);
}

BootError Mvm8260::wait_for_calibration()
{
    uint64_t start = transport_.now_us();
    for (unsigned attempt = 0; attempt < CALIBRATION_TIMEOUT_US / 1000; ++attempt)
    {
        if (!transport_.radio_enabled()) return BootError::RadioDisabled;
        if (invalid_calibration_) return BootError::InvalidCalibration;
        if (init_complete_ && calibration_[0].bytes && calibration_[1].bytes) return BootError::None;
        if (transport_.now_us() - start >= CALIBRATION_TIMEOUT_US) break;
        transport_.delay_us(1000);
        auto error = boot_.poll_rx();
        if (error != BootError::None) return error;
    }
    return BootError::CalibrationTimeout;
}

BootError Mvm8260::collect_calibration(const FirmwareView &firmware)
{
    step_ = "INIT Smart FIFO";
    struct
    {
        uint32_t state, watermark[2];
        uint32_t long_delay[IWM_SF_NUM_SCENARIO][IWM_SF_NUM_TIMEOUT_TYPES];
        uint32_t full_on[IWM_SF_NUM_SCENARIO][IWM_SF_NUM_TIMEOUT_TYPES];
    } fifo = {IWM_SF_INIT_OFF, {IWM_SF_W_MARK_SCAN, IWM_SF_W_MARK_MIMO2}, {}, {}};
    static_assert(sizeof(fifo) == 92);
    for (auto &timers : fifo.long_delay)
        for (auto &timer : timers) timer = IWM_SF_LONG_DELAY_AGING_TIMER;
    for (auto &timers : fifo.full_on)
    {
        timers[0] = IWM_SF_SINGLE_UNICAST_AGING_TIMER_DEF;
        timers[1] = IWM_SF_SINGLE_UNICAST_IDLE_TIMER_DEF;
    }
    auto error = boot_.send_command(IWM_REPLY_SF_CFG_CMD, &fifo, sizeof(fifo));
    if (error != BootError::None) return error;
    step_ = "INIT antenna configuration";
    error = configure_antennas();
    if (error != BootError::None) return error;

    step_ = "INIT PHY calibration";
    for (auto &entry : calibration_) entry.bytes = 0;
    init_complete_ = invalid_calibration_ = false;
    calibration_started_ = true;
    boot_.set_rx_handler(receive_calibration, this);
    error = configure_phy(firmware, ImageType::Init);
    if (error == BootError::None) error = wait_for_calibration();
    boot_.set_rx_handler(nullptr, nullptr);
    return error;
}

CalibrationProgress8260 Mvm8260::calibration_progress() const
{
    CalibrationProgress8260 result = {0, calibration_started_, init_complete_, invalid_calibration_};
    for (const auto &entry : calibration_)
        if (entry.bytes) ++result.records;
    return result;
}

BootError Mvm8260::replay_calibration()
{
    // The table is ordered CFG, NCH, PAPD groups, then TX power groups.
    for (const auto &entry : calibration_)
    {
        if (!entry.bytes) continue;
        auto error = boot_.send_command(IWM_PHY_DB_CMD, entry.packet, entry.bytes);
        if (error != BootError::None) return error;
        transport_.delay_us(1000);
    }
    return BootError::None;
}

BootError Mvm8260::configure_regulatory(const FirmwareView &firmware)
{
    if (!nvm_.lar)
    {
        for (auto &channel : nvm_.channels) channel.regulatory_flags = channel.factory_flags;
        return BootError::None;
    }
    if (!flag_set(firmware.capabilities, IWM_UCODE_TLV_CAPA_LAR_SUPPORT))
        return BootError::InvalidRegulatoryProfile;

    struct
    {
        uint16_t mcc;
        uint8_t source, reserved;
        uint32_t key, reserved2[5];
    } request = {};
    static_assert(sizeof(request) == 28);
    // Ask the firmware to restore the NVM's default profile. The driver must
    // honor both the factory restrictions and the returned per-channel map.
    request.mcc = ('Z' << 8) | 'Z';
    if (flag_set(firmware.api, IWM_UCODE_TLV_API_WIFI_MCC_UPDATE) ||
        flag_set(firmware.capabilities, IWM_UCODE_TLV_CAPA_LAR_MULTI_MCC))
        request.source = IWM_MCC_SOURCE_GET_CURRENT;
    bool v3 = flag_set(firmware.capabilities, IWM_UCODE_TLV_CAPA_LAR_SUPPORT_V3);
    const unsigned header_bytes = v3 ? 16 : 12;
    uint8_t response[16 + CHANNEL_COUNT * sizeof(uint32_t)];
    CommandReply reply = {response, sizeof(response)};
    auto error = boot_.send_command(IWM_MCC_UPDATE_CMD, &request, v3 ? sizeof(request) : 4, &reply);
    if (error != BootError::None) return error;
    if (reply.bytes < header_bytes) return BootError::InvalidRegulatoryProfile;
    uint32_t status = read32(response), count = read32(response + header_bytes - 4);
    if ((status != IWM_MCC_RESP_NEW_CHAN_PROFILE && status != IWM_MCC_RESP_SAME_CHAN_PROFILE) ||
        !count || count > CHANNEL_COUNT || reply.bytes != header_bytes + count * sizeof(uint32_t))
        return BootError::InvalidRegulatoryProfile;
    nvm_.mcc = read16(response + 4);
    for (unsigned i = 0; i < count; ++i)
        nvm_.channels[i].regulatory_flags = read16(response + header_bytes + i * sizeof(uint32_t));
    return BootError::None;
}

BootError Mvm8260::initialize(const FirmwareView &firmware)
{
    nvm_ = {};
    nvm_access_trace_ = {};
    hardware_error_ = HardwareError::None;
    calibration_started_ = init_complete_ = invalid_calibration_ = false;
    auto error = load(firmware, ImageType::Init);
    if (error != BootError::None) return error;
    step_ = "INIT NVM";
    error = read_nvm(firmware.phy_config);
    if (error != BootError::None) return error;
    error = collect_calibration(firmware);
    if (error != BootError::None) return error;

    step_ = "INIT shutdown";
    hardware_error_ = boot_.shutdown();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    error = load(firmware, ImageType::Runtime);
    if (error != BootError::None) return error;
    step_ = "runtime antenna configuration";
    error = configure_antennas();
    if (error != BootError::None) return error;
    step_ = "runtime calibration replay";
    error = replay_calibration();
    if (error != BootError::None) return error;
    step_ = "runtime PHY configuration";
    error = configure_phy(firmware, ImageType::Runtime);
    if (error != BootError::None) return error;
    step_ = "runtime Bluetooth coexistence";
    const uint32_t coex[] = {IWM_BT_COEX_WIFI, IWM_BT_COEX_HIGH_BAND_RET};
    error = boot_.send_command(IWM_BT_CONFIG, coex, sizeof(coex));
    if (error != BootError::None) return error;
    if (flag_set(firmware.capabilities, IWM_UCODE_TLV_CAPA_DQA_SUPPORT))
    {
        step_ = "runtime dynamic queues";
        const uint32_t queue = IWM_DQA_CMD_QUEUE;
        error = boot_.send_command(IWM_WIDE_ID(IWM_DATA_PATH_GROUP, IWM_DQA_ENABLE_CMD), &queue, sizeof(queue));
        if (error != BootError::None) return error;
    }
    step_ = "runtime regulatory profile";
    error = configure_regulatory(firmware);
    if (error != BootError::None) return error;
    if (!transport_.radio_enabled()) return BootError::RadioDisabled;
    step_ = "runtime PHY ready";
    return BootError::None;
}

BootError configure_phy8260(Boot8260 &boot, const Nvm8260 &nvm, uint32_t id, uint32_t action, uint8_t channel)
{
    struct
    {
        uint32_t id, action, apply_time, tx_parameter_color;
        uint8_t band, channel, width, control_position;
        uint32_t tx_chains, rx_chains, acquisition_data, dsp_flags;
    } phy = {};
    static_assert(sizeof(phy) == 36);
    phy.id = id;
    phy.action = action;
    phy.band = channel <= 14 ? IWM_PHY_BAND_24 : IWM_PHY_BAND_5;
    phy.channel = channel;
    phy.width = IWM_PHY_VHT_CHANNEL_MODE20;
    phy.control_position = IWM_PHY_VHT_CTRL_POS_1_BELOW;
    phy.tx_chains = nvm.tx_antennas;
    phy.rx_chains = (uint32_t(nvm.rx_antennas) << IWM_PHY_RX_CHAIN_VALID_POS) |
                    (1U << IWM_PHY_RX_CHAIN_CNT_POS) | (1U << IWM_PHY_RX_CHAIN_MIMO_CNT_POS);
    return boot.send_command(IWM_PHY_CONTEXT_CMD, &phy, sizeof(phy));
}

BootError add_station8260(Boot8260 &boot, bool typed, uint8_t id, uint8_t type, uint32_t mac_context,
                          uint32_t queues, const uint8_t *address)
{
    struct
    {
        uint8_t add_modify, awake_acs;
        uint16_t tid_disable;
        uint32_t mac_context;
        uint8_t address[6];
        uint16_t reserved;
        uint8_t station, modify_mask;
        uint16_t reserved2;
        uint32_t flags, flag_mask;
        uint8_t add_ba_tid, remove_ba_tid;
        uint16_t add_ba_ssn, sleep_tx_count;
        uint8_t sleep_flags, station_type;
        uint16_t assoc_id, beamform_flags;
        uint32_t queue_mask;
        uint16_t rx_ba_window;
        uint8_t service_period_length, uapsd_acs;
    } station = {};
    static_assert(sizeof(station) == 48 && __builtin_offsetof(decltype(station), queue_mask) == 40);
    station.tid_disable = 0xffff;
    station.mac_context = mac_context;
    station.station = id;
    station.queue_mask = queues;
    if (address)
    {
        __builtin_memcpy(station.address, address, sizeof(station.address));
        station.flag_mask = IWM_STA_FLG_FAT_EN_MSK | IWM_STA_FLG_MIMO_EN_MSK;
    }
    if (typed) station.station_type = type;

    uint32_t status = 0;
    CommandReply reply = {&status, sizeof(status)};
    auto error = boot.send_command(IWM_ADD_STA, &station,
                                  typed ? sizeof(station) : __builtin_offsetof(decltype(station), rx_ba_window),
                                  &reply);
    if (error != BootError::None) return error;
    return reply.bytes == sizeof(status) && (status & IWM_ADD_STA_STATUS_MASK) == IWM_ADD_STA_SUCCESS ?
               BootError::None : BootError::CommandRejected;
}

bool can_associate8260(const Nvm8260 &nvm, uint8_t number)
{
    for (const auto &channel : nvm.channels)
    {
        if (channel.number != number) continue;
        constexpr uint16_t required = IWM_NVM_CHANNEL_VALID | IWM_NVM_CHANNEL_ACTIVE;
        return (channel.factory_flags & channel.regulatory_flags & required) == required &&
               !((channel.factory_flags | channel.regulatory_flags) & IWM_NVM_CHANNEL_RADAR);
    }
    return false;
}
}
