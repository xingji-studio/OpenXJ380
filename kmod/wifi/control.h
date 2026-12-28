// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <errno.h>
#include <xnet_wifi.h>

namespace wifi
{
enum class Action { None, Scan, Connect, Disconnect };

inline int hex_digit(uint8_t digit)
{
    if (digit >= '0' && digit <= '9') return digit - '0';
    digit |= 0x20;
    return digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 : -1;
}

inline bool valid_password(const XNetWifiConnectDesc &request)
{
    if (request.password_bytes < 8 || request.password_bytes > sizeof(request.password)) return false;
    for (unsigned i = 0; i < request.password_bytes; ++i)
    {
        uint8_t digit = request.password[i];
        if (request.password_bytes == sizeof(request.password) ? hex_digit(digit) < 0 : digit < 32 || digit > 126)
            return false;
    }
    return true;
}

// Called while holding the driver's publication lock. A generation only
// identifies the exact public list, never an index into a later scan.
inline int select_target(const XNetWifiStatus &status, const XNetWifiConnectDesc &request,
                         XNetWifiAccessPoint &target)
{
    if ((request.reserved & ~XNET_WIFI_CONNECT_PROFILE_MASK) || !valid_password(request)) return -EINVAL;
    if (!request.scan_generation || request.scan_generation != status.scan_generation) return -ESTALE;
    for (unsigned i = 0; i < status.count; ++i)
    {
        const auto &point = status.points[i];
        if (__builtin_memcmp(point.bssid, request.bssid, sizeof(point.bssid))) continue;
        if (!point.connectable) return -EOPNOTSUPP;
        if (status.state == XNET_WIFI_CONNECTED &&
            !__builtin_memcmp(status.target.bssid, point.bssid, sizeof(point.bssid)))
            return -EISCONN;
        target = point;
        return 0;
    }
    return -ENOENT;
}
}
