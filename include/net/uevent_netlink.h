#pragma once

#include <net/socket.h>

#define NETLINK_KOBJECT_UEVENT 15
#define NETLINK_ROUTE          0
#define NETLINK_ADD_MEMBERSHIP 1
#define NETLINK_DROP_MEMBERSHIP 2
#define SOL_NETLINK            270
#define SO_PASSCRED            16
#define SO_ATTACH_FILTER       26
#define SO_RCVBUFFORCE         33
#define SO_SNDBUFFORCE         32
#define SO_PROTOCOL            38
#define SO_DOMAIN              39

extern const socket_provider_t uevent_netlink_provider;

int    uevent_netlink_open(int type, int protocol);
int    uevent_netlink_setsockopt(void *socket, int level, int optname, const void *value, socklen_t length);
size_t uevent_netlink_broadcast(const char *message, size_t length, uint32_t groups);
