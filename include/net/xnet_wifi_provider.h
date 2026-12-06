// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <xnet_wifi.h>

// wifi.sys and its registration live until shutdown. Callbacks only copy
// status or enqueue work; the XNet worker must never wait on the radio.
struct XNetWifiProvider
{
    uint32_t size, version;
    int (*status)(XNetWifiStatus *);
    int (*scan)();
    int (*connect)(const XNetWifiConnectDesc *);
    int (*disconnect)();
};

extern "C" int xnet_register_wifi_provider(const XNetWifiProvider *provider);
