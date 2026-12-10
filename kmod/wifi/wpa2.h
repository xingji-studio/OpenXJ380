// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "wire80211.h"

namespace wifi
{
// Fixed length for one advertised group suite, CCMP pairwise and the PSK AKM.
inline constexpr size_t WPA2_RSN_IE_BYTES = 22;
inline constexpr size_t WPA2_NONCE_BYTES = 32, WPA2_PMK_BYTES = 32;
// Three addresses, QoS, extended IV, SNAP, and up to a 12-byte TKIP trailer.
inline constexpr size_t MAX_WIFI_DATA = HEADER_80211 + 2 + 8 + 8 + ETHERNET_MTU + 12;

enum class Wpa2GroupCipher : uint8_t { Unsupported = 0, Tkip = 2, Ccmp = 4 };
enum class KeyReject : uint8_t { None, Format, State, Nonce, Replay, Mic, KeyData, Crypto };
enum class KeyStage : uint8_t { Unknown, Message1, Message3, Group1 };
enum class DataReject : uint8_t { None, Format, OtherAddress, Aggregate, Key, Replay, Integrity, Count };

bool supports_wpa2(const uint8_t *rsn, size_t bytes);
bool derive_pmk(const uint8_t *password, size_t bytes, const uint8_t *ssid, size_t ssid_bytes, uint8_t *pmk);
void erase_secret(void *data, size_t bytes);
const char *key_reject_string(KeyReject rejection);
const char *key_stage_string(KeyStage stage);

struct KeyResponse
{
    uint8_t data[99 + WPA2_RSN_IE_BYTES];
    size_t bytes;
    bool authorizes_port, protect;
    KeyReject rejection;
    KeyStage stage;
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

    const uint8_t *association_rsn() const
    {
        return group_cipher_ != Wpa2GroupCipher::Unsupported ? station_rsn_ : nullptr;
    }
    Wpa2GroupCipher group_cipher() const { return group_cipher_; }
    bool handle_key(const uint8_t *packet, size_t bytes, bool protected_frame, KeyResponse &reply);
    size_t transmit(const uint8_t *ethernet, size_t bytes, bool protect, uint8_t (&frame)[MAX_WIFI_DATA]);
    bool receive(const uint8_t *frame, size_t bytes, EthernetFrame &ethernet, DataReject *reject = nullptr);

private:
    enum class KeyMessage { None, Pairwise, Group };
    struct ReceiveKey
    {
        uint8_t data[32]; // TK, plus the Michael keys when receiving TKIP group traffic.
        uint64_t packet_number[17]; // QoS TIDs 0-15 and the non-QoS counter.
        bool installed;
    };

    KeyReject message1(const uint8_t *packet, uint64_t replay, KeyResponse &reply);
    KeyReject install_keys(const uint8_t *packet, size_t bytes, uint64_t replay, KeyMessage message,
                           bool protected_frame, KeyResponse &reply);
    bool derive_ptk(const uint8_t *anonce);

    uint8_t mac_[6], bssid_[6];
    uint8_t pmk_[WPA2_PMK_BYTES], snonce_[WPA2_NONCE_BYTES], anonce_[WPA2_NONCE_BYTES] = {};
    uint8_t ptk_[48] = {};
    uint8_t station_rsn_[WPA2_RSN_IE_BYTES];
    Wpa2GroupCipher group_cipher_;
    const uint8_t *ap_rsn_;
    size_t ap_rsn_bytes_;
    ReceiveKey pairwise_ = {}, group_[4] = {};
    uint64_t m1_replay_ = 0, key_replay_ = 0, tx_pn_ = 0;
    bool derived_ = false;
    KeyMessage last_key_ = KeyMessage::None;
};
}
