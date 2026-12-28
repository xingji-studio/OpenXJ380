// SPDX-License-Identifier: Apache-2.0
// First-party Linux x86-64 ancillary-data adapter. No Linux implementation is
// imported. User buffers and duplicated handles stay outside endpoint locks.
#include <syscall/unix_message.h>
#include <syscall/fd_lifetime.h>
#include <syscall/signal.h>
#include <net/unixsock.h>
#include <mm/uaccess.h>
#include <task/termination.h>
#include <task/pcb.h>
#include <errno.h>

namespace {
constexpr size_t kMessageBytes = 65536, kIovMaximum = 1024;
constexpr uint64_t kPeek = 0x2, kDontWait = 0x40, kNoSignal = 0x4000, kWaitAll = 0x100;
constexpr uint64_t kControlCloexec = 0x40000000;
constexpr uint64_t kTruncated = 0x20;
constexpr int kControlTruncated = 0x8, kRights = 1, kCredentials = 2;
struct ControlHeader
{
    uint64_t length;
    int32_t level, type;
};
static_assert(sizeof(ControlHeader) == 16, "Linux x86-64 cmsghdr");

// Admission keeps the syscall's local allocations alive until they unwind on
// cancellation; the outer kernel boundary publishes death after all cleanup.
struct MessageOperation
{
    tcb_t owner = kernel_operation_enter();
    ~MessageOperation() { kernel_operation_leave(owner); }
};

struct PreparedMessage
{
    iovec *vectors = NULL;
    uint8_t *bytes = NULL;
    UnixRights *rights = NULL;
    size_t capacity = 0;
    size_t total_bytes = 0;

    ~PreparedMessage()
    {
        unix_rights_release(rights);
        free(bytes);
        free(vectors);
    }

    int prepare(const msghdr &message)
    {
        if (message.msg_iovlen > kIovMaximum || (message.msg_iovlen && !message.msg_iov)) return -EINVAL;
        page_directory_t *directory = get_current_task()->parent_group->pagedir;
        if (message.msg_iovlen)
        {
            vectors = static_cast<iovec *>(malloc(message.msg_iovlen * sizeof(iovec)));
            if (!vectors) return -ENOMEM;
            if (!copy_from_user_pagedir(directory, vectors, message.msg_iov, message.msg_iovlen * sizeof(iovec)))
                return -EFAULT;
        }
        size_t total = 0;
        for (size_t index = 0; index < message.msg_iovlen; ++index)
        {
            if (vectors[index].iov_len > (size_t(-1) >> 1) - total) return -EINVAL;
            total += vectors[index].iov_len;
        }
        capacity = total < kMessageBytes ? total : kMessageBytes;
        total_bytes = total;
        if (capacity)
        {
            bytes = static_cast<uint8_t *>(malloc(capacity));
            if (!bytes) return -ENOMEM;
        }
        return 0;
    }

    bool copy_vectors(size_t count, size_t length, bool to_user)
    {
        page_directory_t *directory = get_current_task()->parent_group->pagedir;
        size_t done = 0;
        for (size_t index = 0; index < count && done < length; ++index)
        {
            size_t amount = vectors[index].iov_len < length - done ? vectors[index].iov_len : length - done;
            if (!amount) continue;
            bool copied = to_user ? copy_to_user_pagedir(directory, vectors[index].iov_base, bytes + done, amount) :
                                   copy_from_user_pagedir(directory, bytes + done, vectors[index].iov_base, amount);
            if (!copied) return false;
            done += amount;
        }
        return true;
    }
};

int prepare_rights(PreparedMessage &prepared, const msghdr &message)
{
    if (!message.msg_controllen) return 0;
    if (!message.msg_control) return -EFAULT;
    if (message.msg_controllen > kMessageBytes) return -ENOBUFS;
    page_directory_t *directory = get_current_task()->parent_group->pagedir;
    size_t offset = 0;
    while (message.msg_controllen - offset >= sizeof(ControlHeader))
    {
        ControlHeader header;
        auto *source = static_cast<const uint8_t *>(message.msg_control) + offset;
        if (!copy_from_user_pagedir(directory, &header, source, sizeof(header))) return -EFAULT;
        if (header.length < sizeof(header) || header.length > message.msg_controllen - offset) return -EINVAL;
        if (header.level != SOL_SOCKET || (header.type != kRights && header.type != kCredentials)) return -EINVAL;
        if (header.type == kCredentials)
        {
            if (header.length != sizeof(header) + sizeof(socket_peercred)) return -EINVAL;
            socket_peercred requested;
            if (!copy_from_user_pagedir(directory, &requested, source + sizeof(header), sizeof(requested)))
                return -EFAULT;
            const auto actual = unix_message_sender_credentials();
            // Do not grant identity-forging privileges. Authentic explicit
            // credentials and automatic PASSCRED use the same send snapshot.
            if (requested.pid != actual.pid || requested.uid != actual.uid || requested.gid != actual.gid)
                return -EPERM;
            size_t step = (header.length + 7) & ~size_t(7);
            if (step > message.msg_controllen - offset) break;
            offset += step;
            continue;
        }
        size_t count = (header.length - sizeof(header)) / sizeof(int);
        if ((header.length - sizeof(header)) % sizeof(int)) return -EINVAL;
        if (count > UNIX_RIGHTS_MAX || (prepared.rights && count > UNIX_RIGHTS_MAX - prepared.rights->count))
            return -EINVAL;
        if (count && !prepared.rights)
        {
            prepared.rights = static_cast<UnixRights *>(calloc(1, sizeof(UnixRights)));
            if (!prepared.rights) return -ENOMEM;
            prepared.rights->references = 1;
        }
        for (size_t index = 0; index < count; ++index)
        {
            int number;
            if (!copy_from_user_pagedir(directory, &number, source + sizeof(header) + index * sizeof(int), sizeof(int)))
                return -EFAULT;
            FdOperation descriptor;
            int error = descriptor.acquire(number);
            if (error) return error;
            fd_file_handle *copy = fd_dup(descriptor.get());
            if (!copy) return -ENOMEM;
            copy->flags &= ~uint64_t(O_CLOEXEC);
            prepared.rights->files[prepared.rights->count++] = copy;
        }
        size_t step = (header.length + 7) & ~size_t(7);
        if (step > message.msg_controllen - offset) break;
        offset += step;
    }
    return 0;
}

struct ReceivedDescriptors
{
    FdOperationRecord *pins[UNIX_RIGHTS_MAX] = {};
    int numbers[UNIX_RIGHTS_MAX];
    size_t count = 0;
    bool committed = false;
    ~ReceivedDescriptors()
    {
        pcb_t process = get_current_task()->parent_group;
        for (size_t index = 0; index < count; ++index)
        {
            if (!committed)
            {
                fd_file_handle *removed = fd_detach_descriptor_if(process, numbers[index], fd_operation_handle(pins[index]));
                if (removed) fd_retire_handle(removed);
            }
            fd_operation_release(pins[index]);
        }
    }
};
}

int64_t unix_stream_send_buffer_user(fd_file_handle *file, const void *buffer, size_t bytes, uint64_t flags)
{
    MessageOperation operation;
    if (!operation.owner) return -EINTR;
    if (flags & ~(kDontWait | kNoSignal)) return -EOPNOTSUPP;
    PreparedMessage prepared;
    prepared.capacity = bytes < kMessageBytes ? bytes : kMessageBytes;
    if (prepared.capacity)
    {
        prepared.bytes = static_cast<uint8_t *>(malloc(prepared.capacity));
        if (!prepared.bytes) return -ENOMEM;
    }
    // Linux message flags are not native provider flags. In particular, a
    // per-call MSG_DONTWAIT must not set O_NONBLOCK on this file or its dup.
    uint64_t status = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK;
    if (flags & kDontWait) status |= O_NONBLOCK;
    size_t total = 0;
    do
    {
        size_t chunk = bytes - total < prepared.capacity ? bytes - total : prepared.capacity;
        if (chunk && !copy_from_user_pagedir(get_current_task()->parent_group->pagedir, prepared.bytes,
                                            static_cast<const uint8_t *>(buffer) + total, chunk))
            return total ? int64_t(total) : -EFAULT;
        int64_t sent = socket_unix_send_rights(file, prepared.bytes, chunk, status, NULL);
        if (sent < 0)
        {
            if (sent == -EPIPE && !(flags & kNoSignal))
                signal_send_thread(operation.owner->parent_group, int(operation.owner->tid), SIGPIPE);
            return total ? int64_t(total) : sent;
        }
        total += size_t(sent);
        if (size_t(sent) < chunk) break;
    } while (total < bytes);
    return int64_t(total);
}

int64_t unix_stream_receive_buffer_user(fd_file_handle *file, void *buffer, size_t bytes, uint64_t flags)
{
    MessageOperation operation;
    if (!operation.owner) return -EINTR;
    // MSG_TRUNC is ignored for an ordinary Unix byte stream, unlike records.
    if (flags & ~(kDontWait | kPeek | kTruncated | kWaitAll)) return -EOPNOTSUPP;
    if (!bytes) return 0;
    PreparedMessage prepared;
    prepared.capacity = bytes < kMessageBytes ? bytes : kMessageBytes;
    prepared.bytes = static_cast<uint8_t *>(malloc(prepared.capacity));
    if (!prepared.bytes) return -ENOMEM;
    uint64_t status = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK;
    if (flags & kDontWait) status |= O_NONBLOCK;
    size_t total = 0;
    do
    {
        size_t chunk = bytes - total < prepared.capacity ? bytes - total : prepared.capacity;
        UnixMessageCredentials credentials = {};
        int64_t received = socket_unix_receive_rights(file, prepared.bytes, chunk, status,
                                                     flags & kPeek, &prepared.rights, &credentials);
        if (received < 0) return total ? int64_t(total) : received;
        if (received && !copy_to_user_pagedir(get_current_task()->parent_group->pagedir,
                                             static_cast<uint8_t *>(buffer) + total, prepared.bytes, size_t(received)))
            return total ? int64_t(total) : -EFAULT;
        total += size_t(received);
        // A buffer-only receive discards ancillary descriptors after taking
        // them out of the endpoint lock. A peek releases only its extra ref.
        bool ancillary = prepared.rights != NULL || credentials.present;
        unix_rights_release(prepared.rights);
        prepared.rights = NULL;
        if (!received || ancillary || !(flags & kWaitAll) || (flags & kPeek) || (status & O_NONBLOCK)) break;
    } while (total < bytes);
    return int64_t(total);
}

int64_t unix_packet_send_buffer_user(fd_file_handle *file, const void *buffer, size_t bytes, uint64_t flags)
{
    MessageOperation operation;
    if (!operation.owner) return -EINTR;
    if (flags & ~(kDontWait | kNoSignal)) return -EOPNOTSUPP;
    if (bytes > UNIX_PACKET_BYTES_MAX) return -EMSGSIZE;
    PreparedMessage prepared;
    if (bytes)
    {
        prepared.bytes = static_cast<uint8_t *>(malloc(bytes));
        if (!prepared.bytes) return -ENOMEM;
        if (!copy_from_user_pagedir(get_current_task()->parent_group->pagedir, prepared.bytes, buffer, bytes))
            return -EFAULT;
    }
    uint64_t status = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK;
    if (flags & kDontWait) status |= O_NONBLOCK;
    return socket_unix_send_rights(file, prepared.bytes, bytes, status, NULL);
}

int64_t unix_packet_receive_buffer_user(fd_file_handle *file, void *buffer, size_t bytes, uint64_t flags)
{
    MessageOperation operation;
    if (!operation.owner) return -EINTR;
    if (flags & ~(kDontWait | kPeek | kTruncated | kWaitAll)) return -EOPNOTSUPP;
    if (!bytes) return 0;
    PreparedMessage prepared;
    prepared.capacity = bytes < UNIX_PACKET_BYTES_MAX ? bytes : UNIX_PACKET_BYTES_MAX;
    prepared.bytes = static_cast<uint8_t *>(malloc(prepared.capacity));
    if (!prepared.bytes) return -ENOMEM;
    uint64_t status = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK;
    if (flags & kDontWait) status |= O_NONBLOCK;
    int64_t received = socket_unix_receive_rights(file, prepared.bytes, prepared.capacity,
        status | UNIX_RECEIVE_RECORD_LENGTH, flags & kPeek, &prepared.rights);
    if (received < 0) return received;
    size_t copied = size_t(received) < prepared.capacity ? size_t(received) : prepared.capacity;
    if (copied && !copy_to_user_pagedir(get_current_task()->parent_group->pagedir, buffer, prepared.bytes, copied))
        return -EFAULT;
    return flags & kTruncated ? received : int64_t(copied);
}

int64_t unix_message_send_user(fd_file_handle *file, const msghdr &message, uint64_t flags)
{
    MessageOperation operation;
    if (!operation.owner) return -EINTR;
    if (flags & ~(kDontWait | kNoSignal)) return -EOPNOTSUPP;
    if (message.msg_name && message.msg_namelen) return -EISCONN;
    PreparedMessage prepared;
    int error = prepared.prepare(message);
    if (error) return error;
    if (socket_unix_seqpacket(file) && prepared.total_bytes > UNIX_PACKET_BYTES_MAX) return -EMSGSIZE;
    error = prepare_rights(prepared, message);
    if (error) return error;
    if (!prepared.copy_vectors(message.msg_iovlen, prepared.capacity, false)) return -EFAULT;
    uint64_t status = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK;
    if (flags & kDontWait) status |= O_NONBLOCK;
    return socket_unix_send_rights(file, prepared.bytes, prepared.capacity, status, &prepared.rights);
}

int64_t unix_message_receive_user(fd_file_handle *file, msghdr &message, msghdr *user_message, uint64_t flags)
{
    MessageOperation operation;
    if (!operation.owner) return -EINTR;
    bool packet = socket_unix_seqpacket(file);
    if (flags & ~(kPeek | kDontWait | kWaitAll | kControlCloexec | (packet ? kTruncated : 0))) return -EOPNOTSUPP;
    PreparedMessage prepared;
    int error = prepared.prepare(message);
    if (error) return error;
    uint64_t status = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK;
    if (flags & kDontWait) status |= O_NONBLOCK;
    int64_t received = 0;
    UnixMessageCredentials credentials = {};
    do
    {
        UnixRights *rights = NULL;
        int64_t result = socket_unix_receive_rights(file, prepared.bytes ? prepared.bytes + received : NULL,
            prepared.capacity - size_t(received), status | (packet ? UNIX_RECEIVE_RECORD_LENGTH : 0),
            flags & kPeek, &rights, &credentials);
        if (result < 0) { if (!received) return result; break; }
        received += result;
        prepared.rights = rights;
        // Ancillary data is a short-read boundary even with MSG_WAITALL.
        if (packet || !result || rights || credentials.present || !(flags & kWaitAll) ||
            (flags & kPeek) || (status & O_NONBLOCK)) break;
    } while (size_t(received) < prepared.capacity);
    size_t copied = size_t(received) < prepared.capacity ? size_t(received) : prepared.capacity;
    if (!prepared.copy_vectors(message.msg_iovlen, copied, true)) return -EFAULT;

    ReceivedDescriptors descriptors;
    size_t capacity = message.msg_control ? message.msg_controllen : 0;
    message.msg_controllen = 0;
    // Linux reports this receive option in msg_flags as well as applying it
    // to each installed descriptor. MSG_PEEK and MSG_WAITALL are input only.
    message.msg_flags = int(flags & kControlCloexec);
    if (size_t(received) > prepared.capacity) message.msg_flags |= int(kTruncated);
    message.msg_namelen = 0;
    alignas(8) uint8_t control[32 + sizeof(ControlHeader) +
                              ((UNIX_RIGHTS_MAX * sizeof(int) + 7) & ~size_t(7))] = {};
    if (credentials.present)
    {
        size_t amount = capacity >= sizeof(ControlHeader) ? capacity - sizeof(ControlHeader) : 0;
        if (amount > sizeof(credentials.value)) amount = sizeof(credentials.value);
        if (capacity >= sizeof(ControlHeader))
        {
            ControlHeader header{sizeof(ControlHeader) + amount, SOL_SOCKET, kCredentials};
            memcpy(control, &header, sizeof(header));
            memcpy(control + sizeof(header), &credentials.value, amount);
            message.msg_controllen = (header.length + 7) & ~size_t(7);
            if (message.msg_controllen > capacity) message.msg_controllen = capacity;
        }
        if (amount < sizeof(credentials.value)) message.msg_flags |= kControlTruncated;
    }
    if (prepared.rights)
    {
        size_t remaining = capacity - message.msg_controllen;
        size_t count = remaining >= sizeof(ControlHeader) ? (remaining - sizeof(ControlHeader)) / sizeof(int) : 0;
        if (count > UNIX_RIGHTS_MAX) count = UNIX_RIGHTS_MAX;
        if (count > prepared.rights->count) count = prepared.rights->count;
        for (size_t index = 0; index < count; ++index)
        {
            fd_file_handle *copy = fd_dup(prepared.rights->files[index]);
            if (!copy) { message.msg_flags |= kControlTruncated; break; }
            if (flags & kControlCloexec) copy->flags |= O_CLOEXEC;
            else copy->flags &= ~uint64_t(O_CLOEXEC);
            FdOperationRecord *pin = NULL;
            int number = fd_install_handle(get_current_task()->parent_group, copy, 0, false, &pin);
            if (number < 0)
            {
                fd_retire_handle(copy);
                message.msg_flags |= kControlTruncated;
                break;
            }
            size_t slot = descriptors.count++;
            descriptors.pins[slot] = pin;
            descriptors.numbers[slot] = number;
        }
        if (descriptors.count < prepared.rights->count) message.msg_flags |= kControlTruncated;
        if (descriptors.count)
        {
            ControlHeader header{sizeof(ControlHeader) + descriptors.count * sizeof(int), SOL_SOCKET, kRights};
            memcpy(control + message.msg_controllen, &header, sizeof(header));
            memcpy(control + message.msg_controllen + sizeof(header), descriptors.numbers, descriptors.count * sizeof(int));
            message.msg_controllen += (header.length + 7) & ~size_t(7);
            if (message.msg_controllen > capacity) message.msg_controllen = capacity;
        }
    }
    if (message.msg_controllen &&
        !copy_to_user_pagedir(get_current_task()->parent_group->pagedir, message.msg_control, control,
                              message.msg_controllen)) return -EFAULT;
    if (user_message &&
        !copy_to_user_pagedir(get_current_task()->parent_group->pagedir, user_message, &message, sizeof(message)))
        return -EFAULT;
    descriptors.committed = true;
    return packet && !(flags & kTruncated) ? int64_t(copied) : received;
}
