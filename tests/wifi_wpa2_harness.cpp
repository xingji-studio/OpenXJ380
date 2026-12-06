// SPDX-License-Identifier: Apache-2.0
#include "../kmod/wifi/wpa2.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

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
    wifi::erase_secret(pmk, sizeof(pmk));
    wifi::EthernetFrame output;
    wifi::KeyResponse reply;
    uint8_t tx[wifi::MAX_WIFI_DATA];
    const auto &ethernet = get("station_ethernet");
    const auto receive = [&](const char *name)
    {
        const auto &v = get(name);
        return station.receive(v.data(), v.size(), output);
    };
    const auto handle = [&](const char *name, bool encrypted = false)
    {
        const auto &v = get(name);
        return station.handle_key(v.data(), v.size(), encrypted, reply);
    };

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

    assert(!receive("broadcast_rekey") && receive("ap_group1") && output.protected_frame);
    equal(output.data + 14, output.bytes - 14, "group1");
    assert(station.handle_key(output.data + 14, output.bytes - 14, true, reply));
    assert(reply.protect && !reply.authorizes_port);
    equal(reply.data, reply.bytes, "group2");
    assert(receive("broadcast_rekey") && output.protected_frame);
    equal(output.data, output.bytes, "broadcast_ethernet");
    assert(handle("group1", true) && handle("group_retry", true) && reply.protect && !reply.authorizes_port);
    equal(reply.data, reply.bytes, "group2_retry");
    assert(!handle("group1", true) && !receive("broadcast_rekey") && !receive("ap_group1"));
    assert(receive("broadcast_rekey_next"));
    std::puts("WPA2 PBKDF2, four-way and group handshakes, CCMP vectors, invalid tags and replay protection: ok");
}
