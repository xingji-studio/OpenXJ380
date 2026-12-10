// SPDX-License-Identifier: Apache-2.0
#include "../kmod/wifi/station_rx.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

// Match the kernel export used by wifi.sys: its plain char comparison is
// signed on x86_64, unlike the host C library's memcmp.
extern "C" int __wrap_memcmp(const void *lhs, const void *rhs, size_t bytes)
{
    auto *a = static_cast<const signed char *>(lhs);
    auto *b = static_cast<const signed char *>(rhs);
    for (size_t i = 0; i < bytes; ++i)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::ifstream input(argv[1]);
    assert(input);
    std::map<std::string, std::vector<uint8_t>> vectors;
    for (std::string name, hex; input >> name;)
    {
        if (name[0] == '#') { std::getline(input, hex); continue; }
        assert(input >> hex && hex.size() % 2 == 0);
        auto &value = vectors[name];
        for (size_t i = 0; i < hex.size(); i += 2) value.push_back(uint8_t(std::stoul(hex.substr(i, 2), nullptr, 16)));
    }
    const auto get = [&](const char *name) -> const auto & { return vectors.at(name); };
    const auto equal = [&](const void *bytes, size_t length, const char *name)
    {
        const auto &expected = get(name);
        if (length != expected.size() || std::memcmp(bytes, expected.data(), length))
        {
            std::fprintf(stderr, "Vector %s did not match (%zu bytes)\n", name, length);
            assert(false);
        }
    };

    uint8_t pmk[wifi::WPA2_PMK_BYTES];
    assert(!wifi::derive_pmk(reinterpret_cast<const uint8_t *>("1234567"), 7,
                             reinterpret_cast<const uint8_t *>("IEEE"), 4, pmk));
    assert(wifi::derive_pmk(reinterpret_cast<const uint8_t *>("password"), 8,
                            reinterpret_cast<const uint8_t *>("IEEE"), 4, pmk));
    equal(pmk, sizeof(pmk), "pmk");
    auto rsn = get("ap_rsn");
    assert(wifi::supports_wpa2(rsn.data(), rsn.size()));
    rsn[18] |= 0x40; // Mandatory PMF needs a different association path.
    assert(!wifi::supports_wpa2(rsn.data(), rsn.size()));
    rsn[18] &= ~0x40;
    assert(!wifi::supports_wpa2(rsn.data(), rsn.size() - 1));

    wifi::Wpa2 station(get("station").data(), get("ap").data(), pmk, get("nonce").data(), rsn.data(), rsn.size());
    auto ap_mixed = get("mixed_ap_rsn");
    assert(wifi::supports_wpa2(ap_mixed.data(), ap_mixed.size()));
    ap_mixed[22] |= 0x40;
    assert(!wifi::supports_wpa2(ap_mixed.data(), ap_mixed.size()));
    ap_mixed[22] &= ~0x40;
    ap_mixed[11] = 2; // Only TKIP pairwise suites, which we do not offer.
    assert(!wifi::supports_wpa2(ap_mixed.data(), ap_mixed.size()));
    ap_mixed[11] = 4;
    assert(ap_mixed == get("mixed_ap_rsn"));
    wifi::Wpa2 mixed(get("station").data(), get("ap").data(), pmk, get("nonce").data(), ap_mixed.data(), ap_mixed.size());
    assert(mixed.group_cipher() == wifi::Wpa2GroupCipher::Tkip && mixed.association_rsn());
    equal(mixed.association_rsn(), wifi::WPA2_RSN_IE_BYTES, "mixed_rsn");
    wifi::erase_secret(pmk, sizeof(pmk));
    wifi::EthernetFrame output = {};
    wifi::KeyResponse reply;
    uint8_t tx[wifi::MAX_WIFI_DATA];
    const auto &ethernet = get("station_ethernet");
    const auto rx = [&](wifi::Wpa2 &receiver, const char *name)
    {
        const auto &v = get(name);
        return receiver.receive(v.data(), v.size(), output);
    };
    const auto key = [&](wifi::Wpa2 &receiver, const char *name, bool encrypted = false)
    {
        const auto &v = get(name);
        return receiver.handle_key(v.data(), v.size(), encrypted, reply);
    };
    const auto receive = [&](const char *name) { return rx(station, name); };
    const auto handle = [&](const char *name, bool encrypted = false) { return key(station, name, encrypted); };

    assert(!station.transmit(ethernet.data(), ethernet.size(), false, tx));
    assert(!station.transmit(ethernet.data(), ethernet.size(), true, tx));
    assert(!receive("peer_plain") && !receive("peer_ccmp"));
    assert(!receive("ap_eapol1_wrong_source") && receive("ap_eapol1") && !output.protected_frame);
    equal(output.data + 14, output.bytes - 14, "m1");
    assert(!handle("m3"));
    for (unsigned repeat = 0; repeat < 2; ++repeat)
    {
        assert(handle("m1") && !reply.authorizes_port && !reply.protect);
        equal(reply.data, reply.bytes, "m2");
    }
    assert(!handle("m1", true) && !handle("m3_wrong_rsn"));
    auto corrupt = get("m3");
    corrupt[81] ^= 0x80;
    assert(!station.handle_key(corrupt.data(), corrupt.size(), false, reply));
    assert(reply.stage == wifi::KeyStage::Message3 && reply.rejection == wifi::KeyReject::Mic);
    assert(!station.transmit(ethernet.data(), ethernet.size(), true, tx));
    assert(handle("m3") && reply.authorizes_port && !reply.protect);
    equal(reply.data, reply.bytes, "m4");

    equal(tx, station.transmit(ethernet.data(), ethernet.size(), true, tx), "station_first");
    assert(!receive("peer_plain"));
    corrupt = get("peer_ccmp");
    corrupt.back() ^= 1;
    assert(!station.receive(corrupt.data(), corrupt.size(), output));
    assert(receive("peer_ccmp") && output.protected_frame);
    equal(output.data, output.bytes, "peer_ethernet");
    assert(!receive("peer_ccmp") && receive("peer_other_tid"));
    assert(!receive("broadcast_old") && receive("broadcast_ccmp") && output.protected_frame);
    equal(output.data, output.bytes, "broadcast_ethernet");

    assert(handle("m3") && handle("m3_retry") && reply.authorizes_port);
    equal(reply.data, reply.bytes, "m4_retry");
    assert(!handle("m3") && !handle("m1"));
    equal(tx, station.transmit(ethernet.data(), ethernet.size(), true, tx), "station_second");
    assert(!receive("peer_ccmp") && !receive("broadcast_ccmp"));
    assert(receive("peer_ccmp_next"));

    // Emulate an RX burst during data TX. The first frame after the GTK
    // update needs the new key and must not be decrypted ahead of the update.
    assert(!receive("broadcast_rekey"));
    wifi::StationRxQueue queue;
    const auto queue_frame = [&](const char *name) {
        const auto &frame = get(name);
        assert(queue.mpdus.push(frame.data(), frame.size()));
    };
    const auto decode = [&](const uint8_t *frame, size_t bytes, wifi::EthernetFrame &out) {
        return station.receive(frame, bytes, out);
    };
    unsigned forwarded = 0;
    const auto forward = [&](const wifi::EthernetFrame &) { ++forwarded; return true; };
    queue_frame("ap_group1");
    for (unsigned i = 1; i < wifi::StationRxQueue::SERVICE_BATCH; ++i) queue_frame("broadcast_rekey");
    assert(queue.needs_service() && !queue.service_data(decode, forward) && !forwarded);
    assert(!queue.needs_service() && queue.mpdus.count == wifi::StationRxQueue::SERVICE_BATCH - 1);
    assert(queue.next(decode, output) == wifi::RxFrame::Ready && output.protected_frame);
    equal(output.data + 14, output.bytes - 14, "group1");
    assert(station.handle_key(output.data + 14, output.bytes - 14, true, reply));
    assert(reply.protect && !reply.authorizes_port);
    equal(reply.data, reply.bytes, "group2");
    assert(queue.next(decode, output) == wifi::RxFrame::Ready && output.protected_frame);
    equal(output.data, output.bytes, "broadcast_ethernet");
    assert(handle("group1", true) && handle("group_retry", true) && reply.protect && !reply.authorizes_port);
    equal(reply.data, reply.bytes, "group2_retry");
    assert(!handle("group1", true) && !receive("broadcast_rekey") && !receive("ap_group1"));
    assert(receive("broadcast_rekey_next"));

    assert(!rx(mixed, "tkip_broadcast") && key(mixed, "m1") && reply.stage == wifi::KeyStage::Message1);
    equal(reply.data, reply.bytes, "mixed_m2");
    assert(!key(mixed, "mixed_m3_short_gtk") && reply.rejection == wifi::KeyReject::KeyData);
    assert(key(mixed, "mixed_m3") && reply.authorizes_port && !reply.protect);
    equal(reply.data, reply.bytes, "m4");
    equal(tx, mixed.transmit(ethernet.data(), ethernet.size(), true, tx), "station_first");
    assert(rx(mixed, "peer_ccmp") && output.protected_frame);
    equal(output.data, output.bytes, "peer_ethernet");

    assert(!rx(mixed, "tkip_old") && !rx(mixed, "tkip_mic_fail") && !output.bytes);
    for (size_t offset : {size_t(25), get("tkip_broadcast").size() - 1})
    {
        corrupt = get("tkip_broadcast");
        corrupt[offset] ^= 1;
        assert(!mixed.receive(corrupt.data(), corrupt.size(), output) && !output.bytes);
    }
    assert(rx(mixed, "tkip_broadcast") && output.protected_frame);
    equal(output.data, output.bytes, "broadcast_ethernet");
    assert(rx(mixed, "tkip_qos") && !rx(mixed, "tkip_qos") && !rx(mixed, "tkip_broadcast"));
    assert(get("tkip_qos_max_mtu").size() == wifi::MAX_WIFI_DATA && rx(mixed, "tkip_qos_max_mtu"));
    equal(output.data, output.bytes, "broadcast_max_mtu");
    assert(key(mixed, "mixed_m3_retry") && !rx(mixed, "tkip_broadcast") && !rx(mixed, "peer_ccmp"));
    assert(!rx(mixed, "tkip_rekey") && key(mixed, "mixed_group1", true) && reply.protect);
    equal(reply.data, reply.bytes, "group2");
    assert(rx(mixed, "tkip_rekey"));
    assert(key(mixed, "mixed_group_retry", true) && !rx(mixed, "tkip_rekey"));
    assert(!key(mixed, "mixed_michael_replacement", true) && rx(mixed, "tkip_rekey_next"));
    equal(output.data, output.bytes, "broadcast_ethernet");

    // A single firmware poll can report more than one software queue of
    // frames. Service bounded batches and verify forwarding remains FIFO.
    wifi::StationRxQueue burst;
    unsigned next = 0;
    auto decode_data = [](const uint8_t *frame, size_t bytes, wifi::EthernetFrame &out) {
        assert(bytes == 1);
        out.data[0] = frame[0];
        out.data[12] = 0x08;
        out.data[13] = 0;
        return true;
    };
    auto forward_data = [&](const wifi::EthernetFrame &frame) {
        assert(frame.data[0] == next++);
        return true;
    };
    for (unsigned i = 0; i < 2 * wifi::TX_RX_SLOTS; ++i)
    {
        uint8_t input = uint8_t(i);
        assert(burst.mpdus.push(&input, sizeof(input)));
        burst.service_data(decode_data, forward_data);
    }
    assert(next == 2 * wifi::TX_RX_SLOTS && !burst.mpdus.dropped &&
           burst.mpdus.peak_count == wifi::StationRxQueue::SERVICE_BATCH);

    // Model TCP acknowledgements from two receive bursts while the station
    // drains in between. One burst matches the native stack's receive window.
    wifi::StationEthernetTxQueue tx_burst;
    auto enqueue_ack = [&](unsigned id) {
        uint8_t frame[60] = {uint8_t(id), uint8_t(id >> 8)};
        assert(tx_burst.push(frame, sizeof(frame)));
    };
    auto dequeue_ack = [&](unsigned id) {
        uint8_t frame[60];
        assert(tx_burst.pop(frame, sizeof(frame)) == sizeof(frame));
        assert((unsigned(frame[0]) | unsigned(frame[1]) << 8) == id);
    };
    for (unsigned i = 0; i < 176; ++i) enqueue_ack(i);
    for (unsigned i = 0; i < 128; ++i) dequeue_ack(i);
    for (unsigned i = 176; i < 352; ++i) enqueue_ack(i);
    for (unsigned i = 128; i < 352; ++i) dequeue_ack(i);
    assert(!tx_burst.count && !tx_burst.dropped);
    std::puts("WPA2 PBKDF2, four-way and group handshakes, CCMP and TKIP RX, integrity and replay protection: ok");
}
