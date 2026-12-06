// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "wire80211.h"

namespace wifi
{
// Association RSN element for one CCMP pairwise suite and the PSK AKM.
inline constexpr uint8_t WPA2_RSN_IE[] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
                                         1, 0, 0, 0x0f, 0xac, 2, 0, 0};
inline constexpr size_t WPA2_NONCE_BYTES = 32, WPA2_PMK_BYTES = 32;
inline constexpr size_t MAX_WIFI_DATA = HEADER_80211 + 2 + 8 + 8 + ETHERNET_MTU + 8;

bool supports_wpa2(const uint8_t *rsn, size_t bytes);
bool derive_pmk(const uint8_t *password, size_t bytes, const uint8_t *ssid, size_t ssid_bytes, uint8_t *pmk);
void erase_secret(void *data, size_t bytes);

struct KeyResponse
{
    uint8_t data[99 + sizeof(WPA2_RSN_IE)];
    size_t bytes;
    bool authorizes_port, protect;
};

struct EthernetFrame
{
    uint8_t data[ETHERNET_MAX];
    size_t bytes;
    bool protected_frame;
};

// One instance per association. Used only by the station's worker.
class Wpa2
{
public:
    Wpa2(const uint8_t *mac, const uint8_t *bssid, const uint8_t *pmk, const uint8_t *nonce,
         const uint8_t *ap_rsn, size_t ap_rsn_bytes);
    ~Wpa2();
    Wpa2(const Wpa2 &) = delete;
    Wpa2 &operator=(const Wpa2 &) = delete;

    bool handle_key(const uint8_t *packet, size_t bytes, bool protected_frame, KeyResponse &reply);
    size_t transmit(const uint8_t *ethernet, size_t bytes, bool protect, uint8_t (&frame)[MAX_WIFI_DATA]);
    bool receive(const uint8_t *frame, size_t bytes, EthernetFrame &ethernet);

private:
    enum class KeyMessage { None, Pairwise, Group };
    struct ReceiveKey
    {
        uint8_t data[16];
        uint64_t packet_number[17]; // QoS TIDs 0-15 and the non-QoS counter.
        bool installed;
    };

    bool message1(const uint8_t *packet, uint64_t replay, KeyResponse &reply);
    bool install_keys(const uint8_t *packet, size_t bytes, uint64_t replay, KeyMessage message,
                      bool protected_frame, KeyResponse &reply);
    bool derive_ptk(const uint8_t *anonce);

    uint8_t mac_[6], bssid_[6];
    uint8_t pmk_[WPA2_PMK_BYTES], snonce_[WPA2_NONCE_BYTES], anonce_[WPA2_NONCE_BYTES] = {};
    uint8_t ptk_[48] = {};
    const uint8_t *ap_rsn_;
    size_t ap_rsn_bytes_;
    ReceiveKey pairwise_ = {}, group_[4] = {};
    uint64_t m1_replay_ = 0, key_replay_ = 0, tx_pn_ = 0;
    bool derived_ = false;
    KeyMessage last_key_ = KeyMessage::None;
};
}
