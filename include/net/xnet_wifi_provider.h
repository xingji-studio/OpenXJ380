// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <xnet_wifi.h>

// wifi.sys and its registration live until shutdown. Callbacks are bounded and
// safe from syscall context: copy status or enqueue work; never wait on radio I/O.
struct XNetWifiProvider
{
    uint32_t size, version;
    int (*status)(XNetWifiStatus *);
    int (*scan)();
    int (*connect)(const XNetWifiConnectDesc *);
    int (*disconnect)();
};

extern "C" int xnet_register_wifi_provider(const XNetWifiProvider *provider);
// Kernel-owned private Wi-Fi profile storage. The PMK is encoded as a 64-digit
// hexadecimal PSK in /config/network/wifi.conf and is never exposed to apps.
extern "C" int xnet_wifi_profile_save(const uint8_t *ssid, uint8_t ssid_bytes, const uint8_t *pmk);
extern "C" int xnet_wifi_profile_forget(void);
