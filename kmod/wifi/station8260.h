// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "scan8260.h"

namespace wifi
{
using StationReceive = void (*)(void *context, const RxMpdu8260 &mpdu);

struct RxRadio8260
{
    unsigned phy, mpdu, crc, overrun, format, data, retries, beacons;
    int phy_rssi, beacon_rssi;
};

class Station8260
{
public:
    Station8260(Boot8260 &boot, PcieTransport &transport, const Nvm8260 &nvm, const AccessPoint8260 &ap)
        : boot_(boot), transport_(transport), nvm_(nvm), ap_(ap) {}
    ~Station8260() { boot_.set_rx_handler(nullptr, nullptr); }
    BootError associate(const FirmwareView &fw, const uint8_t *rsn_ie, size_t rsn_bytes,
                        StationReceive receive_data, void *context);
    BootError poll();
    BootError send(const uint8_t *frame, size_t bytes) { return boot_.send_frame(frame, bytes, tx_rate_); }
    const char *step() const { return step_; }
    uint16_t response_status() const { return response_status_; }
    // Frame subtype distinguishes an explicit AP departure from a beacon timeout.
    uint8_t departure_subtype() const { return departure_subtype_; }
    uint16_t departure_reason() const { return departure_reason_; }
    const RxRadio8260 &rx_radio() const { return rx_radio_; }
    const TxRadio8260 &tx_radio() const { return boot_.tx_radio(); }
    uint64_t last_beacon_us() const { return last_beacon_; }
    uint32_t tx_rate() const { return tx_rate_; }

private:
    BootError configure_mac(uint32_t action);
    BootError bind(const FirmwareView &fw);
    BootError protect_session();
    BootError configure_run(const FirmwareView &fw);
    BootError exchange(const uint8_t *frame, size_t bytes, uint8_t expected);
    static void receive(void *context, const RxNotification &packet);
    void receive_frame(const RxMpdu8260 &mpdu);

    Boot8260 &boot_;
    PcieTransport &transport_;
    const Nvm8260 &nvm_;
    AccessPoint8260 ap_;
    StationReceive receive_data_ = nullptr;
    void *receive_context_ = nullptr;
    const char *step_ = "station setup";
    uint64_t last_beacon_ = 0;
    RxRadio8260 rx_radio_ = {};
    uint32_t tx_rate_ = 0, device_timestamp_ = 0;
    uint16_t aid_ = 0, response_status_ = 0, departure_reason_ = 0;
    uint8_t expected_ = 0, departure_subtype_ = 0;
    bool received_ = false, accepted_ = false;
};
}
