// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <mm/uaccess.h>
#include <syscall/netlink_message.h>
#include <task/pcb.h>

namespace {
constexpr size_t   kNetlinkPacketBytes = 65536, kNetlinkIovMaximum = 1024;
constexpr uint64_t kNetlinkTrunc        = 0x20;
constexpr int      kNetlinkControlTrunc = 0x8;

struct NetlinkReceiveBuffer
{
    iovec   *vectors  = NULL;
    uint8_t *bytes    = NULL;
    size_t   capacity = 0;

    ~NetlinkReceiveBuffer()
    {
        free(bytes);
        free(vectors);
    }

    int prepare(page_directory_t *directory, const msghdr &message)
    {
        if (message.msg_iovlen > kNetlinkIovMaximum || (message.msg_iovlen && !message.msg_iov)) return -EINVAL;
        size_t vector_bytes = message.msg_iovlen * sizeof(iovec);
        if (vector_bytes)
        {
            vectors = static_cast<iovec *>(malloc(vector_bytes));
            if (!vectors) return -ENOMEM;
            if (!copy_from_user_pagedir(directory, vectors, message.msg_iov, vector_bytes)) return -EFAULT;
        }
        for (size_t index = 0; index < message.msg_iovlen; ++index)
        {
            if (vectors[index].iov_len > (size_t(-1) >> 1) - capacity) return -EINVAL;
            if (vectors[index].iov_len && !vectors[index].iov_base) return -EFAULT;
            capacity += vectors[index].iov_len;
        }
        // Both local providers produce bounded packets smaller than this.
        // Receive once into private storage, then scatter or truncate it. A
        // short iovec must never turn the next datagram into this one's tail.
        bytes = static_cast<uint8_t *>(malloc(kNetlinkPacketBytes));
        return bytes ? 0 : -ENOMEM;
    }
};

struct NetlinkCredentials
{
    uint64_t length;
    int32_t  level, type;
    int32_t  pid;
    uint32_t uid, gid, padding;
};
static_assert(sizeof(NetlinkCredentials) == 32, "Linux x86-64 CMSG_SPACE(sizeof(ucred))");
} // namespace

int64_t netlink_message_receive_user(fd_file_handle *file, msghdr &message, msghdr *user_message, uint64_t flags)
{
    page_directory_t    *directory = get_current_task()->parent_group->pagedir;
    NetlinkReceiveBuffer packet;
    int                  error = packet.prepare(directory, message);
    if (error) return error;

    sockaddr_nl source      = {};
    bool        credentials = false;
    ssize_t received = socket_netlink_receive(file, packet.bytes, kNetlinkPacketBytes, flags, &source, &credentials);
    if (received < 0) return received;
    if (size_t(received) > kNetlinkPacketBytes) return -EIO;

    size_t copied = MIN(size_t(received), packet.capacity);
    size_t offset = 0;
    for (size_t index = 0; index < message.msg_iovlen && offset < copied; ++index)
    {
        size_t amount = MIN(packet.vectors[index].iov_len, copied - offset);
        if (amount && !copy_to_user_pagedir(directory, packet.vectors[index].iov_base, packet.bytes + offset, amount))
            return -EFAULT;
        offset += amount;
    }
    message.msg_flags = copied < size_t(received) ? int(kNetlinkTrunc) : 0;
    if (message.msg_name)
    {
        size_t amount = MIN(size_t(message.msg_namelen), sizeof(source));
        if (amount && !copy_to_user_pagedir(directory, message.msg_name, &source, amount)) return -EFAULT;
        message.msg_namelen = sizeof(source);
    }
    else
        message.msg_namelen = 0;

    size_t control_capacity = message.msg_control ? message.msg_controllen : 0;
    message.msg_controllen  = 0;
    if (credentials)
    {
        // Only kernel-origin packets are published by these local providers.
        // libudev verifies this SCM_CREDENTIALS record before parsing an event.
        constexpr size_t header_bytes = 16, credential_bytes = 28;
        if (control_capacity < credential_bytes) message.msg_flags |= kNetlinkControlTrunc;
        if (control_capacity >= header_bytes)
        {
            NetlinkCredentials control = {MIN(control_capacity, credential_bytes), SOL_SOCKET, 2, 0, 0, 0, 0};
            size_t             amount  = MIN(control_capacity, sizeof(control));
            if (!copy_to_user_pagedir(directory, message.msg_control, &control, amount)) return -EFAULT;
            message.msg_controllen = amount;
        }
    }
    if (!copy_to_user_pagedir(directory, user_message, &message, sizeof(message))) return -EFAULT;
    return flags & kNetlinkTrunc ? received : int64_t(copied);
}
