// SPDX-License-Identifier: Apache-2.0
#include <cpu/lock.h>
#include <errno.h>
#include <krlibc.h>
#include <net/uevent_netlink.h>
#include <task/poll.h>

namespace {
constexpr size_t EVENT_BYTES = 4096;
constexpr size_t EVENT_COUNT = 16;
constexpr uint64_t LINUX_PEEK = 2;
constexpr uint64_t LINUX_DONTWAIT = 0x40;

struct Event
{
    size_t   length;
    uint32_t groups;
    char     bytes[EVENT_BYTES];
};

struct UeventSocket
{
    int      type;
    uint32_t port;
    uint32_t groups;
    uint32_t recv_buffer;
    uint32_t send_buffer;
    bool     bound;
    bool     nonblocking;
    bool     passcred;
    size_t   head;
    size_t   count;
    Event    events[EVENT_COUNT];
};

static spin_t        endpoint_lock = SPIN_INIT;
static UeventSocket *sockets[64]  = {};
static uint32_t      next_port    = 0x80000000U;

int create(int domain, int type, int protocol, void **result)
{
    if (!result) return -EINVAL;
    *result = NULL;
    if (domain != AF_NETLINK) return -EAFNOSUPPORT;
    if (protocol != NETLINK_KOBJECT_UEVENT) return -EPROTONOSUPPORT;
    if (type != SOCK_RAW && type != SOCK_DGRAM) return -ESOCKTNOSUPPORT;

    auto *socket = static_cast<UeventSocket *>(calloc(1, sizeof(UeventSocket)));
    if (!socket) return -ENOMEM;
    socket->type = type;
    socket->recv_buffer = 65536;
    socket->send_buffer = 65536;
    socket->port = __atomic_add_fetch(&next_port, uint32_t(1), __ATOMIC_RELAXED);
    if (!socket->port) socket->port = __atomic_add_fetch(&next_port, uint32_t(1), __ATOMIC_RELAXED);

    spin_lock(&endpoint_lock);
    bool inserted = false;
    for (size_t index = 0; index < sizeof(sockets) / sizeof(sockets[0]); ++index)
    {
        if (!sockets[index])
        {
            sockets[index] = socket;
            inserted = true;
            break;
        }
    }
    spin_unlock(&endpoint_lock);
    if (!inserted)
    {
        free(socket);
        return -ENFILE;
    }
    *result = socket;
    return 0;
}

int close(void *implementation)
{
    auto *socket = static_cast<UeventSocket *>(implementation);
    if (!socket) return -EINVAL;
    spin_lock(&endpoint_lock);
    for (size_t index = 0; index < sizeof(sockets) / sizeof(sockets[0]); ++index)
        if (sockets[index] == socket) sockets[index] = NULL;
    spin_unlock(&endpoint_lock);
    free(socket);
    return 0;
}

int bind(void *implementation, const sockaddr *address, socklen_t length)
{
    if (!address || length < sizeof(sockaddr_nl)) return -EINVAL;
    auto *value = reinterpret_cast<const sockaddr_nl *>(address);
    if (value->nl_family != AF_NETLINK) return -EAFNOSUPPORT;
    auto *socket = static_cast<UeventSocket *>(implementation);
    spin_lock(&endpoint_lock);
    int error = socket->bound ? -EINVAL : 0;
    if (!error)
    {
        uint32_t port = value->nl_pid ? value->nl_pid : socket->port;
        // Bind publishes ownership of the port under the same lock used by
        // close. An unbound endpoint's generated candidate owns no namespace.
        for (;;)
        {
            bool occupied = false;
            for (size_t index = 0; index < sizeof(sockets) / sizeof(sockets[0]); ++index)
            {
                UeventSocket *other = sockets[index];
                if (other && other != socket && other->bound && other->port == port)
                {
                    occupied = true;
                    break;
                }
            }
            if (!occupied) break;
            if (value->nl_pid)
            {
                error = -EADDRINUSE;
                break;
            }
            port = __atomic_add_fetch(&next_port, uint32_t(1), __ATOMIC_RELAXED);
            if (!port) port = __atomic_add_fetch(&next_port, uint32_t(1), __ATOMIC_RELAXED);
        }
        if (!error)
        {
            socket->port = port;
            socket->groups = value->nl_groups;
            socket->bound = true;
        }
    }
    spin_unlock(&endpoint_lock);
    return error;
}

int getsockname(void *implementation, sockaddr *address, socklen_t *length)
{
    if (!address || !length) return -EINVAL;
    auto *socket = static_cast<UeventSocket *>(implementation);
    spin_lock(&endpoint_lock);
    sockaddr_nl value = {AF_NETLINK, 0, socket->bound ? socket->port : 0, socket->groups};
    spin_unlock(&endpoint_lock);
    memcpy(address, &value, MIN(size_t(*length), sizeof(value)));
    *length = sizeof(value);
    return 0;
}

ssize_t recvfrom(void *implementation, void *buffer, size_t size, uint64_t flags, sockaddr *source,
                 socklen_t *source_length)
{
    if (!buffer || (source && !source_length)) return -EINVAL;
    auto *socket = static_cast<UeventSocket *>(implementation);
    for (;;)
    {
        spin_lock(&endpoint_lock);
        if (socket->count)
        {
            Event &event = socket->events[socket->head];
            if (size < event.length)
            {
                spin_unlock(&endpoint_lock);
                return -EMSGSIZE;
            }
            memcpy(buffer, event.bytes, event.length);
            size_t length = event.length;
            uint32_t groups = event.groups;
            if (!(flags & LINUX_PEEK))
            {
                socket->head = (socket->head + 1) % EVENT_COUNT;
                --socket->count;
            }
            spin_unlock(&endpoint_lock);
            if (source)
            {
                sockaddr_nl sender = {AF_NETLINK, 0, 0, groups};
                memcpy(source, &sender, MIN(size_t(*source_length), sizeof(sender)));
                *source_length = sizeof(sender);
            }
            return ssize_t(length);
        }
        bool nonblocking = socket->nonblocking || (flags & (O_NONBLOCK | LINUX_DONTWAIT));
        spin_unlock(&endpoint_lock);
        if (nonblocking) return -EAGAIN;
        scheduler_yield();
    }
}

ssize_t read(void *socket, void *buffer, size_t size, uint64_t flags)
{
    return recvfrom(socket, buffer, size, flags, NULL, NULL);
}

ssize_t sendto(void *, const void *, size_t, uint64_t, const sockaddr *, socklen_t)
{
    // uevent sockets are a kernel-to-userspace event channel, not a command API.
    return -EOPNOTSUPP;
}

ssize_t write(void *socket, const void *buffer, size_t size, uint64_t flags)
{
    return sendto(socket, buffer, size, flags, NULL, 0);
}

int connect(void *, const sockaddr *, socklen_t) { return -EOPNOTSUPP; }
int getpeername(void *, sockaddr *, socklen_t *) { return -ENOTCONN; }
int listen(void *, int) { return -EOPNOTSUPP; }
int accept(void *, void **, sockaddr *, socklen_t *) { return -EOPNOTSUPP; }
int shutdown(void *, int) { return -EOPNOTSUPP; }

int getsockopt(void *implementation, int level, int name, void *value, socklen_t *length)
{
    if (!value || !length) return -EINVAL;
    auto *socket = static_cast<UeventSocket *>(implementation);
    if (level != SOL_SOCKET) return -ENOPROTOOPT;
    int result;
    spin_lock(&endpoint_lock);
    switch (name)
    {
    case SO_TYPE: result = socket->type; break;
    case SO_DOMAIN: result = AF_NETLINK; break;
    case SO_PROTOCOL: result = NETLINK_KOBJECT_UEVENT; break;
    case SO_ERROR: result = 0; break;
    case SO_PASSCRED: result = socket->passcred ? 1 : 0; break;
    case SO_RCVBUF: result = int(socket->recv_buffer); break;
    case SO_SNDBUF: result = int(socket->send_buffer); break;
    default:
        spin_unlock(&endpoint_lock);
        return -ENOPROTOOPT;
    }
    spin_unlock(&endpoint_lock);
    socklen_t copied = MIN(*length, socklen_t(sizeof(result)));
    memcpy(value, &result, copied);
    *length = sizeof(result);
    return 0;
}

int set_flags(void *implementation, uint64_t flags)
{
    auto *socket = static_cast<UeventSocket *>(implementation);
    spin_lock(&endpoint_lock);
    socket->nonblocking = (flags & O_NONBLOCK) != 0;
    spin_unlock(&endpoint_lock);
    return 0;
}

int poll(void *implementation, size_t events)
{
    auto *socket = static_cast<UeventSocket *>(implementation);
    spin_lock(&endpoint_lock);
    int ready = (socket->count ? POLLIN : 0) | POLLOUT;
    spin_unlock(&endpoint_lock);
    return int(events) & ready;
}

int option(void *implementation, int level, int name, const void *value, socklen_t length)
{
    auto *socket = static_cast<UeventSocket *>(implementation);
    if (level == SOL_NETLINK)
    {
        if (name != NETLINK_ADD_MEMBERSHIP && name != NETLINK_DROP_MEMBERSHIP) return -ENOPROTOOPT;
        if (!value || length < sizeof(uint32_t)) return -EINVAL;
        uint32_t group;
        memcpy(&group, value, sizeof(group));
        if (!group || group > 32) return -EINVAL;
        uint32_t bit = uint32_t(1) << (group - 1);
        spin_lock(&endpoint_lock);
        if (name == NETLINK_ADD_MEMBERSHIP) socket->groups |= bit;
        else socket->groups &= ~bit;
        spin_unlock(&endpoint_lock);
        return 0;
    }
    if (level != SOL_SOCKET) return -ENOPROTOOPT;
    if (name == SO_ATTACH_FILTER) return length >= 8 ? 0 : -EINVAL;
    if (!value || length < sizeof(int)) return -EINVAL;
    int setting;
    memcpy(&setting, value, sizeof(setting));
    spin_lock(&endpoint_lock);
    switch (name)
    {
    case SO_PASSCRED: socket->passcred = setting != 0; break;
    case SO_RCVBUF:
    case SO_RCVBUFFORCE: socket->recv_buffer = uint32_t(setting > 0 ? setting : 65536); break;
    case SO_SNDBUF:
    case SO_SNDBUFFORCE: socket->send_buffer = uint32_t(setting > 0 ? setting : 65536); break;
    case SO_REUSEADDR: break;
    default:
        spin_unlock(&endpoint_lock);
        return -ENOPROTOOPT;
    }
    spin_unlock(&endpoint_lock);
    return 0;
}
} // namespace

const socket_provider_t uevent_netlink_provider = {
    .create = create,
    .close = close,
    .read = read,
    .write = write,
    .recvfrom = recvfrom,
    .sendto = sendto,
    .bind = bind,
    .connect = connect,
    .getsockname = getsockname,
    .getpeername = getpeername,
    .getsockopt = getsockopt,
    .listen = listen,
    .accept = accept,
    .shutdown = shutdown,
    .poll = poll,
    .set_flags = set_flags,
};

int uevent_netlink_open(int type, int protocol)
{
    void *implementation = NULL;
    int error = create(AF_NETLINK, type, protocol, &implementation);
    if (error) return error;
    return socketfs_alloc_fd_with_provider(implementation, 0, &uevent_netlink_provider);
}

int uevent_netlink_setsockopt(void *implementation, int level, int name, const void *value, socklen_t length)
{
    return option(implementation, level, name, value, length);
}

size_t uevent_netlink_broadcast(const char *message, size_t length, uint32_t groups)
{
    if (!message || !length || length > EVENT_BYTES || !groups) return 0;
    size_t delivered = 0;
    spin_lock(&endpoint_lock);
    for (size_t index = 0; index < sizeof(sockets) / sizeof(sockets[0]); ++index)
    {
        UeventSocket *socket = sockets[index];
        if (!socket || !socket->bound || !(socket->groups & groups)) continue;
        if (socket->count == EVENT_COUNT)
        {
            socket->head = (socket->head + 1) % EVENT_COUNT;
            --socket->count;
        }
        size_t tail = (socket->head + socket->count) % EVENT_COUNT;
        Event *event = &socket->events[tail];
        memcpy(event->bytes, message, length);
        event->length = length;
        event->groups = groups;
        ++socket->count;
        ++delivered;
    }
    spin_unlock(&endpoint_lock);
    if (delivered) poll_notify_readiness();
    return delivered;
}
