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
constexpr int kControlTruncated = 0x8, kRights = 1;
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
        if (header.level != SOL_SOCKET || header.type != kRights) return -EINVAL;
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
            // Unix sockets can form cycles through their own receive
            // queues. This stream transport has no in-flight socket collector.
            if (socket_unix_endpoint(descriptor.get())) return -EOPNOTSUPP;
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

int64_t unix_message_send_user(unix_sock *socket, fd_file_handle *file, const msghdr &message, uint64_t flags)
{
    MessageOperation operation;
    if (!operation.owner) return -EINTR;
    if (flags & ~(kDontWait | kNoSignal)) return -EOPNOTSUPP;
    if (message.msg_name && message.msg_namelen) return -EISCONN;
    PreparedMessage prepared;
    int error = prepared.prepare(message);
    if (error) return error;
    error = prepare_rights(prepared, message);
    if (error) return error;
    if (!prepared.copy_vectors(message.msg_iovlen, prepared.capacity, false)) return -EFAULT;
    uint64_t status = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK;
    if (flags & kDontWait) status |= O_NONBLOCK;
    int64_t sent = unix_send_rights(socket, prepared.bytes, prepared.capacity, status, &prepared.rights);
    if (sent == -EPIPE && !(flags & kNoSignal))
        signal_send_thread(operation.owner->parent_group, int(operation.owner->tid), SIGPIPE);
    return sent;
}

int64_t unix_message_receive_user(unix_sock *socket, fd_file_handle *file, msghdr &message,
                                  msghdr *user_message, uint64_t flags)
{
    MessageOperation operation;
    if (!operation.owner) return -EINTR;
    if (flags & ~(kPeek | kDontWait | kWaitAll | kControlCloexec)) return -EOPNOTSUPP;
    PreparedMessage prepared;
    int error = prepared.prepare(message);
    if (error) return error;
    uint64_t status = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK;
    if (flags & kDontWait) status |= O_NONBLOCK;
    int64_t received = 0;
    do
    {
        UnixRights *rights = NULL;
        int64_t result = unix_receive_rights(socket, prepared.bytes ? prepared.bytes + received : NULL,
            prepared.capacity - size_t(received), status, flags & kPeek, &rights);
        if (result < 0) { if (!received) return result; break; }
        received += result;
        prepared.rights = rights;
        // Ancillary data is a short-read boundary even with MSG_WAITALL.
        if (!result || rights || !(flags & kWaitAll) ||
            (flags & kPeek) || (status & O_NONBLOCK)) break;
    } while (size_t(received) < prepared.capacity);
    if (!prepared.copy_vectors(message.msg_iovlen, size_t(received), true)) return -EFAULT;

    ReceivedDescriptors descriptors;
    size_t capacity = message.msg_control ? message.msg_controllen : 0;
    message.msg_controllen = 0;
    // Linux reports this receive option in msg_flags as well as applying it
    // to each installed descriptor. MSG_PEEK and MSG_WAITALL are input only.
    message.msg_flags = int(flags & kControlCloexec);
    message.msg_namelen = 0;
    alignas(8) uint8_t control[sizeof(ControlHeader) + ((UNIX_RIGHTS_MAX * sizeof(int) + 7) & ~size_t(7))] = {};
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
    return received;
}
