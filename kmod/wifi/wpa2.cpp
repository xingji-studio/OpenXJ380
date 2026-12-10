// SPDX-License-Identifier: Apache-2.0
#include "wpa2.h"
#include "tkip.h"

#include <mbedtls/ccm.h>
#include <mbedtls/md.h>
#include <mbedtls/nist_kw.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/platform_util.h>

extern "C"
{
#include <mbedtls/constant_time.h>
}

extern "C" void *wifi_crypto_memmove(void *destination, const void *source, size_t bytes)
{
    auto *out = static_cast<uint8_t *>(destination);
    auto *in = static_cast<const uint8_t *>(source);
    if (reinterpret_cast<uintptr_t>(out) > reinterpret_cast<uintptr_t>(in))
        while (bytes) { --bytes; out[bytes] = in[bytes]; }
    else
        for (size_t i = 0; i < bytes; ++i) out[i] = in[i];
    return destination;
}

namespace wifi
{
namespace
{
constexpr uint16_t DESCRIPTOR_VERSION = 2;
constexpr uint16_t PAIRWISE = 0x0008, INSTALL = 0x0040, ACK = 0x0080;
constexpr uint16_t MIC = 0x0100, SECURE = 0x0200, ENCRYPTED = 0x1000;
constexpr unsigned KEY_INFO_OFFSET = 5, KEY_LENGTH_OFFSET = 7, REPLAY_OFFSET = 9, NONCE_OFFSET = 17;
constexpr unsigned RSC_OFFSET = 65, MIC_OFFSET = 81, DATA_LENGTH_OFFSET = 97, KEY_HEADER_BYTES = 99;
constexpr unsigned MAX_KEY_DATA = 512, KEY_BYTES = 16, MIC_BYTES = 16, SHA1_BYTES = 20;
constexpr size_t CCMP_HEADER_BYTES = 8, CCMP_TAG_BYTES = 8, SNAP_BYTES = 8;
constexpr uint8_t SNAP_PREFIX[] = {0xaa, 0xaa, 0x03, 0, 0, 0};
constexpr uint8_t RSN_OUI[] = {0, 0x0f, 0xac};
constexpr uint8_t RSN_PSK = 2, RSN_CCMP = 4;
constexpr uint8_t CCMP_RSN_IE[WPA2_RSN_IE_BYTES] = {48, 20, 1, 0, 0, 0x0f, 0xac, RSN_CCMP,
                                                  1, 0, 0, 0x0f, 0xac, RSN_CCMP,
                                                  1, 0, 0, 0x0f, 0xac, RSN_PSK, 0, 0};

bool suite(const uint8_t *p, uint8_t type)
{
    return __builtin_memcmp(p, RSN_OUI, sizeof(RSN_OUI)) == 0 && p[3] == type;
}

bool contains_suite(const uint8_t *&cursor, size_t &remaining, uint8_t type)
{
    if (remaining < 2) return false;
    unsigned count = get_le16(cursor);
    cursor += 2;
    remaining -= 2;
    if (count > remaining / 4) return false;
    bool found = false;
    for (unsigned i = 0; i < count; ++i, cursor += 4) found |= suite(cursor, type);
    remaining -= count * 4;
    return found;
}

Wpa2GroupCipher select_group_cipher(const uint8_t *rsn, size_t bytes)
{
    constexpr auto unsupported = Wpa2GroupCipher::Unsupported;
    if (!rsn || bytes < 6 || get_le16(rsn) != 1) return unsupported;
    const auto group = static_cast<Wpa2GroupCipher>(rsn[5]);
    if ((group != Wpa2GroupCipher::Ccmp && group != Wpa2GroupCipher::Tkip) || !suite(rsn + 2, rsn[5]))
        return unsupported;
    rsn += 6;
    bytes -= 6;
    if (!contains_suite(rsn, bytes, RSN_CCMP) || !contains_suite(rsn, bytes, RSN_PSK)) return unsupported;
    if (!bytes) return group;
    // Optional PMF is compatible with a legacy WPA2 station. Required PMF is not.
    if (bytes < 2 || (get_le16(rsn) & 0x0040)) return unsupported;
    rsn += 2;
    bytes -= 2;
    if (!bytes) return group;
    if (bytes < 2 || get_le16(rsn) > (bytes - 2) / 16) return unsupported;
    bytes -= 2 + 16 * get_le16(rsn);
    return !bytes || bytes == 4 ? group : unsupported;
}

uint64_t replay_counter(const uint8_t *p)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value = value << 8 | p[i];
    return value;
}

uint64_t packet_number(const uint8_t *p, unsigned high_offset)
{
    uint64_t value = get_le16(p);
    for (unsigned i = 0; i < 4; ++i) value |= uint64_t(p[high_offset + i]) << (16 + 8 * i);
    return value;
}

bool hmac(const uint8_t *key, size_t key_bytes, const uint8_t *data, size_t bytes, uint8_t *digest)
{
    return mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), key, key_bytes, data, bytes, digest) == 0;
}

bool append_mic(uint8_t *packet, size_t bytes, const uint8_t *kck)
{
    uint8_t digest[SHA1_BYTES];
    bool ok = hmac(kck, KEY_BYTES, packet, bytes, digest);
    if (ok) __builtin_memcpy(packet + MIC_OFFSET, digest, MIC_BYTES);
    erase_secret(digest, sizeof(digest));
    return ok;
}

bool check_mic(const uint8_t *packet, size_t bytes, const uint8_t *kck)
{
    uint8_t copy[KEY_HEADER_BYTES + MAX_KEY_DATA];
    __builtin_memcpy(copy, packet, bytes);
    __builtin_memset(copy + MIC_OFFSET, 0, MIC_BYTES);
    return append_mic(copy, bytes, kck) && mbedtls_ct_memcmp(copy + MIC_OFFSET, packet + MIC_OFFSET, MIC_BYTES) == 0;
}

bool make_reply(const uint8_t *request, uint16_t flags, const uint8_t *nonce, const uint8_t *rsn_ie,
                const uint8_t *kck, KeyResponse &reply)
{
    reply.bytes = KEY_HEADER_BYTES + (rsn_ie ? WPA2_RSN_IE_BYTES : 0);
    __builtin_memset(reply.data, 0, reply.bytes);
    reply.data[0] = request[0];
    reply.data[1] = 3; // EAPOL-Key.
    put_be16(reply.data + 2, uint16_t(reply.bytes - 4));
    reply.data[4] = 2; // RSN descriptor.
    put_be16(reply.data + KEY_INFO_OFFSET, DESCRIPTOR_VERSION | flags | MIC);
    __builtin_memcpy(reply.data + REPLAY_OFFSET, request + REPLAY_OFFSET, 8);
    if (rsn_ie)
    {
        __builtin_memcpy(reply.data + NONCE_OFFSET, nonce, WPA2_NONCE_BYTES);
        put_be16(reply.data + DATA_LENGTH_OFFSET, WPA2_RSN_IE_BYTES);
        __builtin_memcpy(reply.data + KEY_HEADER_BYTES, rsn_ie, WPA2_RSN_IE_BYTES);
    }
    return append_mic(reply.data, reply.bytes, kck);
}

struct KeyData
{
    uint8_t gtk[TKIP_GTK_BYTES];
    unsigned index;
};

bool extract_key_data(const uint8_t *data, size_t bytes, const uint8_t *ap_rsn, size_t rsn_bytes,
                      size_t gtk_bytes, KeyData &key)
{
    bool found_rsn = !ap_rsn, found_gtk = false;
    while (bytes)
    {
        if (data[0] == 0xdd && (bytes == 1 || data[1] == 0))
        {
            // RFC 3394 wraps full 64-bit blocks; IEEE 802.11 pads with dd 00...
            for (size_t i = 1; i < bytes; ++i) if (data[i]) return false;
            break;
        }
        if (bytes < 2 || data[1] > bytes - 2) return false;
        unsigned length = data[1];
        const auto *value = data + 2;
        if (data[0] == 48)
        {
            if (found_rsn || length != rsn_bytes || __builtin_memcmp(value, ap_rsn, length)) return false;
            found_rsn = true;
        }
        if (data[0] == 0xdd && length >= 4 && suite(value, 1))
        {
            if (found_gtk || length != 6 + gtk_bytes || (value[4] & 0xf8) || value[5]) return false;
            key.index = value[4] & 3;
            __builtin_memcpy(key.gtk, value + 6, gtk_bytes);
            found_gtk = true;
        }
        data += 2 + length;
        bytes -= 2 + length;
    }
    return found_rsn && found_gtk;
}

bool unwrap_key_data(const uint8_t *data, size_t bytes, const uint8_t *kek,
                     const uint8_t *ap_rsn, size_t rsn_bytes, size_t gtk_bytes, KeyData &key)
{
    uint8_t plain[MAX_KEY_DATA];
    size_t plain_bytes = 0;
    mbedtls_nist_kw_context context;
    mbedtls_nist_kw_init(&context);
    bool ok = mbedtls_nist_kw_setkey(&context, MBEDTLS_CIPHER_ID_AES, kek, KEY_BYTES * 8, 0) == 0 &&
              mbedtls_nist_kw_unwrap(&context, MBEDTLS_KW_MODE_KW, data, bytes, plain, &plain_bytes, sizeof(plain)) == 0;
    mbedtls_nist_kw_free(&context);
    ok = ok && extract_key_data(plain, plain_bytes, ap_rsn, rsn_bytes, gtk_bytes, key);
    erase_secret(plain, sizeof(plain));
    return ok;
}

void copy_ordered(uint8_t *out, const uint8_t *first, const uint8_t *second, size_t bytes)
{
    // The WPA2 PRF orders octet strings. The kernel's memcmp uses signed char.
    size_t i = 0;
    while (i < bytes && first[i] == second[i]) ++i;
    if (i < bytes && first[i] > second[i])
    {
        const auto *saved = first;
        first = second;
        second = saved;
    }
    __builtin_memcpy(out, first, bytes);
    __builtin_memcpy(out + bytes, second, bytes);
}

bool ccmp(bool encrypt, const uint8_t *key, const uint8_t *frame, size_t header, uint64_t pn,
          const uint8_t *input, size_t bytes, uint8_t *output, const uint8_t *input_tag)
{
    const bool qos = header > HEADER_80211;
    const uint8_t tid = qos ? frame[HEADER_80211] & 0x0fU : 0;
    uint8_t nonce[13] = {tid};
    __builtin_memcpy(nonce + 1, frame + 10, 6);
    for (unsigned i = 0; i < 6; ++i) nonce[12 - i] = uint8_t(pn >> (8 * i));

    // Mask fields changed by the firmware or in-flight retries before CCM.
    uint8_t aad[24] = {uint8_t(frame[0] & 0x8fU), uint8_t(frame[1] & 0xc7U)};
    __builtin_memcpy(aad + 2, frame + 4, 18);
    aad[20] = frame[22] & 0x0f;
    aad[22] = tid;
    size_t aad_bytes = qos ? 24 : 22;

    mbedtls_ccm_context context;
    mbedtls_ccm_init(&context);
    int error = mbedtls_ccm_setkey(&context, MBEDTLS_CIPHER_ID_AES, key, KEY_BYTES * 8);
    if (!error && encrypt)
        error = mbedtls_ccm_encrypt_and_tag(&context, bytes, nonce, sizeof(nonce), aad, aad_bytes,
                                           input, output, output + bytes, CCMP_TAG_BYTES);
    else if (!error)
        error = mbedtls_ccm_auth_decrypt(&context, bytes, nonce, sizeof(nonce), aad, aad_bytes,
                                        input, output, input_tag, CCMP_TAG_BYTES);
    mbedtls_ccm_free(&context);
    return error == 0;
}
}

bool supports_wpa2(const uint8_t *rsn, size_t bytes)
{
    return select_group_cipher(rsn, bytes) != Wpa2GroupCipher::Unsupported;
}

bool derive_pmk(const uint8_t *password, size_t bytes, const uint8_t *ssid, size_t ssid_bytes, uint8_t *pmk)
{
    if (!password || bytes < 8 || bytes > 63 || !ssid || !ssid_bytes || ssid_bytes > 32 || !pmk) return false;
    return mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA1, password, bytes, ssid, ssid_bytes,
                                         4096, WPA2_PMK_BYTES, pmk) == 0;
}

void erase_secret(void *data, size_t bytes)
{
    mbedtls_platform_zeroize(data, bytes);
}

const char *key_reject_string(KeyReject rejection)
{
    switch (rejection)
    {
    case KeyReject::Format: return "format";
    case KeyReject::State: return "state";
    case KeyReject::Nonce: return "nonce did not match";
    case KeyReject::Replay: return "replay counter";
    case KeyReject::Mic: return "MIC did not verify";
    case KeyReject::KeyData: return "key data did not verify";
    case KeyReject::Crypto: return "local crypto";
    default: return "unknown";
    }
}

const char *key_stage_string(KeyStage stage)
{
    switch (stage)
    {
    case KeyStage::Message1: return "message 1";
    case KeyStage::Message3: return "message 3";
    case KeyStage::Group1: return "group key update";
    default: return "key frame";
    }
}

Wpa2::Wpa2(const uint8_t *mac, const uint8_t *bssid, const uint8_t *pmk, const uint8_t *nonce,
           const uint8_t *ap_rsn, size_t ap_rsn_bytes)
    : group_cipher_(select_group_cipher(ap_rsn, ap_rsn_bytes)), ap_rsn_(ap_rsn), ap_rsn_bytes_(ap_rsn_bytes)
{
    __builtin_memcpy(mac_, mac, sizeof(mac_));
    __builtin_memcpy(bssid_, bssid, sizeof(bssid_));
    __builtin_memcpy(pmk_, pmk, sizeof(pmk_));
    __builtin_memcpy(snonce_, nonce, sizeof(snonce_));
    __builtin_memcpy(station_rsn_, CCMP_RSN_IE, sizeof(station_rsn_));
    station_rsn_[7] = static_cast<uint8_t>(group_cipher_);
}

Wpa2::~Wpa2()
{
    erase_secret(pmk_, sizeof(pmk_));
    erase_secret(ptk_, sizeof(ptk_));
    erase_secret(snonce_, sizeof(snonce_));
    erase_secret(&pairwise_, sizeof(pairwise_));
    erase_secret(group_, sizeof(group_));
}

bool Wpa2::derive_ptk(const uint8_t *anonce)
{
    constexpr char label[] = "Pairwise key expansion";
    uint8_t input[sizeof(label) + 12 + 2 * WPA2_NONCE_BYTES + 1];
    __builtin_memcpy(input, label, sizeof(label)); // The label includes the separator NUL.
    copy_ordered(input + sizeof(label), mac_, bssid_, 6);
    copy_ordered(input + sizeof(label) + 12, snonce_, anonce, WPA2_NONCE_BYTES);
    uint8_t expanded[3 * SHA1_BYTES];
    bool ok = true;
    for (uint8_t i = 0; i < 3 && ok; ++i)
    {
        input[sizeof(input) - 1] = i;
        ok = hmac(pmk_, sizeof(pmk_), input, sizeof(input), expanded + i * SHA1_BYTES);
    }
    if (ok) __builtin_memcpy(ptk_, expanded, sizeof(ptk_));
    erase_secret(expanded, sizeof(expanded));
    erase_secret(input, sizeof(input));
    return ok;
}

KeyReject Wpa2::message1(const uint8_t *packet, uint64_t replay, KeyResponse &reply)
{
    if (last_key_ != KeyMessage::None) return KeyReject::State;
    if (get_be16(packet + KEY_LENGTH_OFFSET) != KEY_BYTES) return KeyReject::Format;
    const auto *nonce = packet + NONCE_OFFSET;
    const uint8_t zero[WPA2_NONCE_BYTES] = {};
    if (__builtin_memcmp(nonce, zero, sizeof(zero)) == 0) return KeyReject::Nonce;
    if (derived_ && replay < m1_replay_) return KeyReject::Replay;
    const bool same_nonce = __builtin_memcmp(anonce_, nonce, sizeof(anonce_)) == 0;
    if (!same_nonce)
    {
        if (derived_ && replay == m1_replay_) return KeyReject::Replay;
        if (!derive_ptk(nonce)) return KeyReject::Crypto;
        __builtin_memcpy(anonce_, nonce, sizeof(anonce_));
    }
    derived_ = true;
    m1_replay_ = replay;
    return make_reply(packet, PAIRWISE, snonce_, station_rsn_, ptk_, reply) ? KeyReject::None : KeyReject::Crypto;
}

KeyReject Wpa2::install_keys(const uint8_t *packet, size_t bytes, uint64_t replay, KeyMessage message,
                            bool protected_frame, KeyResponse &reply)
{
    const bool pairwise = message == KeyMessage::Pairwise;
    const bool installed = last_key_ != KeyMessage::None;
    const uint16_t key_length = get_be16(packet + KEY_LENGTH_OFFSET);
    const size_t gtk_bytes = group_cipher_ == Wpa2GroupCipher::Tkip ? TKIP_GTK_BYTES : KEY_BYTES;
    if (!derived_) return KeyReject::State;
    if (pairwise ? key_length != KEY_BYTES : key_length && key_length != gtk_bytes) return KeyReject::Format;
    if (pairwise)
    {
        if (last_key_ == KeyMessage::Group) return KeyReject::State;
        if (replay <= m1_replay_) return KeyReject::Replay;
        if (__builtin_memcmp(anonce_, packet + NONCE_OFFSET, sizeof(anonce_))) return KeyReject::Nonce;
    }
    else if (!installed) return KeyReject::State;
    if (installed && (replay < key_replay_ || (replay == key_replay_ && message != last_key_))) return KeyReject::Replay;
    if (!check_mic(packet, bytes, ptk_)) return KeyReject::Mic;

    KeyData key = {};
    bool ok = unwrap_key_data(packet + KEY_HEADER_BYTES, bytes - KEY_HEADER_BYTES, ptk_ + KEY_BYTES,
                             pairwise ? ap_rsn_ : nullptr, ap_rsn_bytes_, gtk_bytes, key);
    auto &group = group_[key.index];
    // TKIP's temporal key (the first 16 bytes) determines the keystream. A
    // changed Michael key must not allow reinstalling the same temporal key.
    const bool same_tk = group.installed && mbedtls_ct_memcmp(group.data, key.gtk, KEY_BYTES) == 0;
    const bool same_key = same_tk && mbedtls_ct_memcmp(group.data, key.gtk, gtk_bytes) == 0;
    // An authenticated M3 retransmission must not reinstall the PTK or GTK.
    // Group retransmissions with equal replay counters must carry the same GTK.
    if ((same_tk && !same_key) || (installed && (pairwise || replay == key_replay_) && !same_key)) ok = false;
    for (unsigned i = 0; ok && i < 4; ++i)
        if (key.index != i && group_[i].installed && mbedtls_ct_memcmp(group_[i].data, key.gtk, KEY_BYTES) == 0)
            ok = false;
    KeyReject result = ok ? KeyReject::None : KeyReject::KeyData;
    if (ok && !make_reply(packet, SECURE | (pairwise ? PAIRWISE : 0), nullptr, nullptr, ptk_, reply))
    {
        ok = false;
        result = KeyReject::Crypto;
    }
    if (ok)
    {
        if (!same_key)
        {
            __builtin_memcpy(group.data, key.gtk, gtk_bytes);
            uint64_t initial_pn = packet_number(packet + RSC_OFFSET, 2);
            for (auto &pn : group.packet_number) pn = initial_pn;
            group.installed = true;
        }
        if (!installed)
        {
            __builtin_memcpy(pairwise_.data, ptk_ + 2 * KEY_BYTES, KEY_BYTES);
            pairwise_.installed = true;
            erase_secret(pmk_, sizeof(pmk_));
        }
        last_key_ = message;
        key_replay_ = replay;
        reply.authorizes_port = pairwise;
        reply.protect = protected_frame || !pairwise;
    }
    erase_secret(&key, sizeof(key));
    return result;
}

bool Wpa2::handle_key(const uint8_t *packet, size_t bytes, bool protected_frame, KeyResponse &reply)
{
    reply = {};
    reply.rejection = KeyReject::Format;
    if (!association_rsn() || !packet || bytes < KEY_HEADER_BYTES || !packet[0] || packet[0] > 3 ||
        packet[1] != 3 || packet[4] != 2)
        return false;
    unsigned data_bytes = get_be16(packet + DATA_LENGTH_OFFSET);
    size_t length = KEY_HEADER_BYTES + data_bytes;
    if (get_be16(packet + 2) + 4U != length || length > bytes || data_bytes > MAX_KEY_DATA) return false;
    const uint64_t replay = replay_counter(packet + REPLAY_OFFSET);
    switch (get_be16(packet + KEY_INFO_OFFSET))
    {
    case DESCRIPTOR_VERSION | PAIRWISE | ACK:
        reply.stage = KeyStage::Message1;
        if (!protected_frame) reply.rejection = message1(packet, replay, reply);
        break;
    case DESCRIPTOR_VERSION | PAIRWISE | INSTALL | ACK | MIC | SECURE | ENCRYPTED:
        reply.stage = KeyStage::Message3;
        reply.rejection = install_keys(packet, length, replay, KeyMessage::Pairwise, protected_frame, reply);
        break;
    case DESCRIPTOR_VERSION | ACK | MIC | SECURE | ENCRYPTED:
        reply.stage = KeyStage::Group1;
        reply.rejection = install_keys(packet, length, replay, KeyMessage::Group, protected_frame, reply);
        break;
    default:
        return false;
    }
    return reply.rejection == KeyReject::None;
}

size_t Wpa2::transmit(const uint8_t *ethernet, size_t bytes, bool protect, uint8_t (&frame)[MAX_WIFI_DATA])
{
    if (!ethernet || bytes < ETHERNET_HEADER || bytes > ETHERNET_MAX || !same_mac(ethernet + 6, mac_)) return 0;
    uint16_t type = get_be16(ethernet + 12);
    if (type < 0x0600 || (!protect && type != EAPOL_ETHERTYPE) || (protect && !pairwise_.installed)) return 0;
    __builtin_memset(frame, 0, HEADER_80211);
    frame[0] = 0x08; // Data, three addresses, no QoS.
    frame[1] = protect ? 0x41 : 0x01; // To DS.
    __builtin_memcpy(frame + 4, bssid_, 6);
    __builtin_memcpy(frame + 10, mac_, 6);
    __builtin_memcpy(frame + 16, ethernet, 6);

    uint8_t llc[SNAP_BYTES + ETHERNET_MTU];
    size_t payload_bytes = SNAP_BYTES + bytes - ETHERNET_HEADER;
    __builtin_memcpy(llc, SNAP_PREFIX, sizeof(SNAP_PREFIX));
    __builtin_memcpy(llc + sizeof(SNAP_PREFIX), ethernet + 12, bytes - 12);
    auto *out = frame + HEADER_80211;
    if (!protect)
    {
        __builtin_memcpy(out, llc, payload_bytes);
        return HEADER_80211 + payload_bytes;
    }
    if (tx_pn_ >= (1ULL << 48) - 1) return 0;
    const uint64_t pn = ++tx_pn_;
    put_le16(out, uint16_t(pn));
    out[2] = 0;
    out[3] = 0x20; // Extended IV, pairwise key index zero.
    for (unsigned i = 0; i < 4; ++i) out[4 + i] = uint8_t(pn >> (16 + 8 * i));
    if (!ccmp(true, pairwise_.data, frame, HEADER_80211, pn, llc, payload_bytes, out + CCMP_HEADER_BYTES, nullptr))
        return 0;
    return HEADER_80211 + CCMP_HEADER_BYTES + payload_bytes + CCMP_TAG_BYTES;
}

bool Wpa2::receive(const uint8_t *frame, size_t bytes, EthernetFrame &ethernet, DataReject *reject)
{
    ethernet.bytes = 0;
    if (reject) *reject = DataReject::Format;
    if (!frame || bytes < HEADER_80211 + SNAP_BYTES || bytes > MAX_WIFI_DATA ||
        (frame[0] != 0x08 && frame[0] != 0x88) || (frame[1] & 0x87) != 0x02 || (frame[16] & 1) ||
        (frame[22] & 0x0f)) return false;
    const bool multicast = frame[4] & 1;
    if (!same_mac(frame + 10, bssid_) || (!multicast && !same_mac(frame + 4, mac_)))
    {
        if (reject) *reject = DataReject::OtherAddress;
        return false;
    }
    const bool qos = frame[0] == 0x88;
    if (qos && (frame[HEADER_80211] & 0x80))
    {
        if (reject) *reject = DataReject::Aggregate; // No A-MSDU in the legacy association.
        return false;
    }
    size_t header = HEADER_80211 + (qos ? 2 : 0);
    size_t payload_bytes = bytes - header;
    const auto *llc = frame + header;
    uint8_t plain[SNAP_BYTES + ETHERNET_MTU];
    const bool protected_frame = frame[1] & 0x40;
    if (protected_frame)
    {
        const bool tkip = multicast && group_cipher_ == Wpa2GroupCipher::Tkip;
        const size_t iv_bytes = tkip ? TKIP_IV_BYTES : CCMP_HEADER_BYTES;
        const size_t trailer_bytes = tkip ? TKIP_TRAILER_BYTES : CCMP_TAG_BYTES;
        if (payload_bytes < iv_bytes + SNAP_BYTES + trailer_bytes || (llc[3] & 0x3f) != 0x20)
            return false;
        unsigned index = llc[3] >> 6;
        if (!multicast && index) return false;
        auto &key = multicast ? group_[index] : pairwise_;
        // TKIP's non-QoS and QoS priority zero have the same Michael header.
        auto &last_pn = key.packet_number[qos ? frame[HEADER_80211] & 0x0f : tkip ? 0 : 16];
        uint64_t pn;
        if (tkip)
        {
            if (!tkip_sequence(llc, pn)) return false;
        }
        else
        {
            if (llc[2]) return false;
            pn = packet_number(llc, 4);
        }
        payload_bytes -= iv_bytes + trailer_bytes;
        if (payload_bytes > sizeof(plain)) return false;
        if (!key.installed || pn <= last_pn)
        {
            if (reject) *reject = key.installed ? DataReject::Replay : DataReject::Key;
            return false;
        }
        const auto *data = llc + iv_bytes;
        if (tkip ? !tkip_decrypt_group(key.data, frame, header, pn, payload_bytes, plain) :
                   !ccmp(false, key.data, frame, header, pn, data, payload_bytes, plain, data + payload_bytes))
        {
            if (reject) *reject = DataReject::Integrity;
            return false;
        }
        last_pn = pn;
        llc = plain;
    }
    if (payload_bytes < SNAP_BYTES || payload_bytes > sizeof(plain) ||
        __builtin_memcmp(llc, SNAP_PREFIX, sizeof(SNAP_PREFIX))) return false;
    const uint16_t type = get_be16(llc + sizeof(SNAP_PREFIX));
    if (type < 0x0600 || (!protected_frame && type != EAPOL_ETHERTYPE)) return false;
    if (type == EAPOL_ETHERTYPE && (multicast || !same_mac(frame + 16, bssid_))) return false;
    __builtin_memcpy(ethernet.data, frame + 4, 6);
    __builtin_memcpy(ethernet.data + 6, frame + 16, 6);
    __builtin_memcpy(ethernet.data + 12, llc + sizeof(SNAP_PREFIX), payload_bytes - sizeof(SNAP_PREFIX));
    ethernet.bytes = ETHERNET_HEADER + payload_bytes - SNAP_BYTES;
    ethernet.protected_frame = protected_frame;
    if (reject) *reject = DataReject::None;
    return true;
}
}
