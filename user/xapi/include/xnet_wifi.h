// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "xnet.h"

#define XNET_WIFI_MAX_APS      64U
#define XNET_WIFI_MAX_SSID     32U
#define XNET_WIFI_MAX_PASSWORD 64U

#define XNET_WIFI_NO_ADAPTER    0U
#define XNET_WIFI_UNSUPPORTED   1U
#define XNET_WIFI_IDLE          2U
#define XNET_WIFI_SCANNING      3U
#define XNET_WIFI_CONNECTING    4U
#define XNET_WIFI_CONNECTED     5U
#define XNET_WIFI_DISCONNECTING 6U
#define XNET_WIFI_FAILED        7U

#define XNET_WIFI_ERROR_FIRMWARE    1U
#define XNET_WIFI_ERROR_RADIO       2U
#define XNET_WIFI_ERROR_SCAN        3U
#define XNET_WIFI_ERROR_NOT_FOUND   4U
#define XNET_WIFI_ERROR_ASSOCIATION 5U
#define XNET_WIFI_ERROR_WPA         6U
#define XNET_WIFI_ERROR_LINK_LOST   7U
#define XNET_WIFI_ERROR_DRIVER      8U

#define XNET_WIFI_PROFILE_ERROR_NONE    0U
#define XNET_WIFI_PROFILE_ERROR_STORAGE 1U
#define XNET_WIFI_PROFILE_ERROR_UNSUPPORTED_FS 2U

#define XNET_WIFI_CONNECT_SAVE_PROFILE   1U
#define XNET_WIFI_CONNECT_FORGET_PROFILE 2U
#define XNET_WIFI_CONNECT_PROFILE_MASK   3U

#define XNET_WIFI_OPEN          0U
#define XNET_WIFI_WPA2_PERSONAL 1U
#define XNET_WIFI_PROTECTED     2U

typedef struct XNetWifiAccessPoint
{
    uint8_t  bssid[6], ssid_bytes, channel;
    int16_t  rssi_dbm; // -256 when unavailable.
    uint8_t  security, connectable;
    uint8_t  ssid[XNET_WIFI_MAX_SSID]; // Raw bytes, not NUL-terminated.
} XNetWifiAccessPoint;

typedef struct XNetWifiStatus
{
    uint32_t size, version, state, error;
    uint64_t scan_generation; // 0 before the first completed scan.
    uint32_t count, reserved;
    char adapter[32], interface_name[16];
    XNetWifiAccessPoint target, points[XNET_WIFI_MAX_APS];
    uint32_t profile_error, autoconnect_ssid_bytes;
    uint8_t autoconnect_ssid[XNET_WIFI_MAX_SSID]; // Empty when automatic connection is disabled.
} XNetWifiStatus;

typedef struct XNetWifiConnectDesc
{
    uint32_t size, version;
    uint64_t scan_generation;
    uint8_t  bssid[6], password_bytes, reserved;
    uint8_t  password[XNET_WIFI_MAX_PASSWORD];
} XNetWifiConnectDesc;

#ifdef __cplusplus
static_assert(sizeof(XNetWifiAccessPoint) == 44 && sizeof(XNetWifiStatus) == 2984 &&
              sizeof(XNetWifiConnectDesc) == 88, "XNet Wi-Fi ABI");
extern "C" {
#endif
// With wifi.sys loaded, a missing or unsupported adapter is reported in state.
XNetResult xapi_NetWifiGetStatus(XNetWifiStatus *status);
// Mutations require ChangeSettings. Success queues work; poll GetStatus for
// completion. Scan requires a disconnected adapter. Connect can switch APs.
// Connect flags are stored in reserved: save the selected profile for startup,
// or forget it when the selected SSID matches the saved profile.
XNetResult xapi_NetWifiScan(void);
XNetResult xapi_NetWifiConnect(const XNetWifiConnectDesc *request);
XNetResult xapi_NetWifiDisconnect(void);
#ifdef __cplusplus
}
#endif
