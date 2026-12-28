#define ALL_IMPLEMENTATION
#include <net/unixsock.h>
#include <net/socket.h>
#include <errno.h>
#include <fs/vfs/tmpfs.h>
#include <input_method.h>
#include <krlibc.h>
#include <mm/heap.h>
#include <mutex.h>
#include <task/fs_context.h>
#include <task/linux_task_identity.h>
#include <task/pcb.h>
#include <task/poll.h>
#include <syscall/fd_lifetime.h>
#include <user/user.h>
#include <user/linux_credentials.h>
#include <syscall/signal.h>
#include <task/scheduler.h>

socket_provider_t g_unix_provider = {
    .create = unix_create, .close = unix_close, .read = unix_read, .write = unix_write,
    .recvfrom = unix_recvfrom, .sendto = unix_sendto, .bind = unix_bind, .connect = unix_connect,
    .getsockname = unix_getsockname, .getpeername = unix_getpeername, .getsockopt = unix_getsockopt,
    .listen = unix_listen, .accept = unix_accept, .shutdown = unix_shutdown, .poll = unix_poll,
    .set_flags = unix_set_flags, .resolve_ipv4 = NULL, .resolve_ipv6 = NULL,
    .set_dns_server = NULL, .get_dns_server = NULL, .set_ipv4_config = NULL, .get_netinfo = NULL
};

void init_unix_provider(void)
{
    // The complete table is statically initialized before concurrent callers.
}

static unix_sock *g_unix_namespace = NULL;
static spin_t      g_unix_ns_lock   = SPIN_INIT;

static UnixKernelCredentials unix_current_credentials(bool connection)
{
    const tcb_t task = get_current_task();
    const pcb_t process = task ? task->parent_group : nullptr;
    LinuxLegacyIds ids;
    if (process && process->linux_abi)
    {
        LinuxKernelIds saved;
        if (linux_credential_read(task->linux_credential, saved))
            ids = connection ? LinuxLegacyIds{saved.uid.effective, saved.gid.effective} :
                               LinuxLegacyIds{saved.uid.real, saved.gid.real};
        else ids = permissions_linux_legacy_ids(*process);
    }
    else
    {
        const UserInfo *user = task_effective_user();
        ids = {{user_uid(user)}, {user_gid(user)}};
    }
    return {{linux_process_pid(process, nullptr), ids.uid.value, ids.gid.value},
            process ? process->linux_pid_identity : nullptr};
}

static socket_peercred unix_project_credentials(const UnixKernelCredentials &stored, tcb_t reader)
{
    const pcb_t process = reader ? reader->parent_group : nullptr;
    // Published ID maps, process identities and the calling thread's
    // credential are stable here. Projection may run under the endpoint lock.
    const auto *scope = linux_process_scope(process);
    const auto pid = linux_pid_identity_project(stored.identity, scope, stored.initial.pid);
    if (!process || !process->linux_abi) return {pid, stored.initial.uid, stored.initial.gid};
    const auto ids = linux_credential_project_abi_ids(
        reader->linux_credential, linux_legacy_kernel_ids({{stored.initial.uid}, {stored.initial.gid}}));
    return {pid, ids.uid.real, ids.gid.real};
}

socket_peercred unix_message_sender_credentials()
{
    return unix_project_credentials(unix_current_credentials(false), get_current_task());
}

static bool unix_same_sender(const UnixKernelCredentials &left, const UnixKernelCredentials &right)
{
    return left.identity == right.identity && left.initial.pid == right.initial.pid &&
           left.initial.uid == right.initial.uid && left.initial.gid == right.initial.gid;
}

// Own a draft reference until it is transferred to a socket under its
// publication locks. Final releases happen only after those locks are dropped.
class UnixCredentialPin
{
    UnixKernelCredentials value = {};
public:
    UnixCredentialPin() = default;
    ~UnixCredentialPin() { linux_pid_identity_release(value.identity); }
    UnixCredentialPin(const UnixCredentialPin &) = delete;
    UnixCredentialPin &operator=(const UnixCredentialPin &) = delete;

    bool acquire(const UnixKernelCredentials &credentials)
    {
        if (!linux_pid_identity_retain(credentials.identity)) return false;
        value = credentials;
        return true;
    }

    UnixKernelCredentials take()
    {
        auto result = value;
        value = {};
        return result;
    }
};

static void unix_free_credential_batch(UnixCredentialBatch *batch)
{
    if (!batch) return;
    linux_pid_identity_release(batch->value.identity);
    free(batch);
}

static void unix_free_packet(UnixPacket *packet)
{
    linux_pid_identity_release(packet->credentials.identity);
    free(packet);
}

static void unix_sock_init(struct unix_sock *sk, int type, int protocol)
{
    sk->state    = UNIX_FREE;
    sk->type     = type;
    sk->protocol = protocol;
    sk->net_scope = linux_net_scope_current();
    sk->path_inode = 0;
    sk->peer     = NULL;
    sk->namespace_next = sk->pending_head = sk->pending_tail = sk->pending_next = NULL;
    sk->pending_count = sk->backlog = 0;
    sk->local_length = sk->peer_length = sizeof(sa_family_t);
    sk->open_flags = O_RDWR;
    sk->in_cap = UNIX_RING_SIZE;
    sk->in_buf = (uint8_t *)malloc(UNIX_RING_SIZE);
    sk->in_head = sk->in_tail = 0;
    sk->dg_queue = NULL;
    sk->lock     = SPIN_INIT;
    sk->refcount = 1;
    sk->closed   = false;
    memset(&sk->local_addr, 0, sizeof(sk->local_addr));
    memset(&sk->peer_addr, 0, sizeof(sk->peer_addr));
    sk->local_addr.sun_family = sk->peer_addr.sun_family = AF_UNIX;
    sk->credentials = {};
    sk->peer_credentials = {};
    sk->peer_credentials_valid = false;
    sk->read_sequence = sk->write_sequence = 0;
    sk->rights_head = sk->rights_tail = NULL;
    sk->rights_batches = 0;
    sk->credential_head = sk->credential_tail = NULL;
    sk->credential_batches = 0;
    sk->pass_credentials = false;
    sk->packet_head = sk->packet_tail = NULL;
    sk->packet_count = sk->packet_bytes = 0;
    sk->read_shutdown = sk->write_shutdown = sk->peer_write_shutdown = false;
}

void unix_rights_retain(UnixRights *rights)
{
    if (rights) __atomic_add_fetch(&rights->references, size_t(1), __ATOMIC_RELAXED);
}

void unix_rights_release(UnixRights *rights)
{
    if (!rights || __atomic_sub_fetch(&rights->references, size_t(1), __ATOMIC_ACQ_REL)) return;
    for (size_t index = 0; index < rights->count; ++index)
        if (rights->files[index]) fd_retire_handle(rights->files[index]);
    free(rights);
}

static void unix_sock_retain(struct unix_sock *sk)
{
    __atomic_add_fetch(&sk->refcount, size_t(1), __ATOMIC_RELAXED);
}

static void unix_sock_free(struct unix_sock *sk)
{
    while (sk->credential_head)
    {
        UnixCredentialBatch *batch = sk->credential_head;
        sk->credential_head = batch->next;
        unix_free_credential_batch(batch);
    }
    while (sk->packet_head)
    {
        UnixPacket *packet = sk->packet_head;
        sk->packet_head = packet->next;
        unix_rights_release(packet->rights);
        unix_free_packet(packet);
    }
    while (sk->rights_head)
    {
        UnixRights *rights = sk->rights_head;
        sk->rights_head = rights->next;
        unix_rights_release(rights);
    }
    if (sk->in_buf) free(sk->in_buf);
    // unix_close already detached and retired unaccepted stream endpoints.
    if (sk->dg_queue)
    {
        while (void *datagram = queue_dequeue(sk->dg_queue)) free(datagram);
        queue_destroy(sk->dg_queue);
    }
    linux_pid_identity_release(sk->credentials.identity);
    linux_pid_identity_release(sk->peer_credentials.identity);
    free(sk);
}

static void unix_sock_release(struct unix_sock *sk)
{
    if (__atomic_sub_fetch(&sk->refcount, size_t(1), __ATOMIC_ACQ_REL) == 0) unix_sock_free(sk);
}

bool unix_socket_accessible(void *impl)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk) return false;
    if (sk->net_scope == linux_net_scope_current()) return true;
    // Only a connected stream or seqpacket is a usable cross-scope descriptor.
    // Its existing peer link survives scope changes without making any name
    // in the socket's original scope reachable.
    if (sk->type != SOCK_STREAM && sk->type != SOCK_SEQPACKET) return false;
    spin_lock(&sk->lock);
    bool connected = sk->state == UNIX_CONNECTED;
    spin_unlock(&sk->lock);
    return connected;
}

// The link owns a reference. Pin it while its endpoint lock still protects the
// pointer, then inspect the peer separately. Never nest the two endpoint locks:
// simultaneous epoll waits on opposite socketpair ends previously deadlocked.
static struct unix_sock *unix_peer_acquire(struct unix_sock *sk)
{
    spin_lock(&sk->lock);
    struct unix_sock *peer = sk->peer;
    if (peer) unix_sock_retain(peer);
    spin_unlock(&sk->lock);
    return peer;
}

// Namespace publication uses namespace -> at most one endpoint lock. A stream
// connect allocates its unpublished server endpoint first, then publishes its
// peer links and intrusive pending link in short metadata-only scopes. Close
// follows the same order. Opposite endpoint locks are never held together.
static bool unix_address(const sockaddr *source, socklen_t length, sockaddr_un *address, socklen_t *normalized)
{
    if (!source || length <= sizeof(sa_family_t) || length > sizeof(sockaddr_un) || source->sa_family != AF_UNIX)
        return false;
    memset(address, 0, sizeof(*address));
    memcpy(address, source, length);
    size_t bytes = length - sizeof(sa_family_t);
    if (address->sun_path[0])
    {
        size_t used = strnlen(address->sun_path, bytes);
        length = sizeof(sa_family_t) + used + (used < bytes ? 1 : 0);
    }
    *normalized = length;
    return true;
}

static bool unix_address_equal(const sockaddr_un &left, socklen_t left_length,
                               const sockaddr_un &right, socklen_t right_length)
{
    if (!left.sun_path[0] || !right.sun_path[0])
        return left_length == right_length && !memcmp(&left, &right, left_length);
    size_t a = strnlen(left.sun_path, left_length - sizeof(sa_family_t));
    size_t b = strnlen(right.sun_path, right_length - sizeof(sa_family_t));
    return a == b && !memcmp(left.sun_path, right.sun_path, a);
}

static unix_sock *unix_ns_find_locked(LinuxNetScope scope, const sockaddr_un &address, socklen_t length,
                                      uint64_t inode = 0)
{
    for (unix_sock *entry = g_unix_namespace; entry; entry = entry->namespace_next)
        if (entry->net_scope == scope && entry->path_inode == inode &&
            (inode || unix_address_equal(entry->local_addr, entry->local_length, address, length)))
            return entry;
    return NULL;
}

// File access policy checks the caller's XJ380 grants. Also honor the Unix
// permission bits on the parent used for bind and on the socket for connect.
static bool unix_mode_allows(vfs_node_t node, const socket_peercred &caller, unsigned requested)
{
    if (caller.uid == 0) return true;
    unsigned shift = caller.uid == node->owner ? 6 : caller.gid == node->group ? 3 : 0;
    return ((node->mode >> shift) & requested) == requested;
}

// Runtime tmpfs allocates monotonically increasing inode numbers across both
// mounts. A socket keeps the number, never the vnode or its pathname. Unlink
// can therefore retire the name while this listener and its peers remain live.
// The original sockaddr is still returned verbatim by getsockname.
enum class UnixPathOperation { Create, CheckLegacyBind, Connect };

static int unix_path_inode(const sockaddr_un &address, UnixPathOperation operation, uint64_t &inode)
{
    char path[UNIX_PATH_MAX + 1] = {};
    memcpy(path, address.sun_path, UNIX_PATH_MAX);
    tcb_t task = get_current_task();
    FsPathSnapshot paths;
    int error = paths.acquire(task);
    if (error) return error;
    if (operation == UnixPathOperation::Create)
    {
        // As for open(O_CREAT), scoped-root creation needs a separate
        // transaction to guard against renames outside the caller's root.
        if (paths.restricted()) return -EOPNOTSUPP;
        char *slash = strrchr(path, '/');
        const char *name = slash ? slash + 1 : path;
        if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) return -EADDRINUSE;
        if (slash) *slash = 0;
        const char *directory = !slash ? "." : slash == path ? "/" : path;
        vfs_node_t parent = vfs_open_scoped(paths.root(), paths.cwd(), directory, true);
        if (!parent) return -vfs_last_error();
        if (!(parent->type & file_dir)) error = -ENOTDIR;
        else if (tmpfs_is_runtime_node(parent))
        {
            const auto owner = unix_current_credentials(true).initial;
            if (!unix_mode_allows(parent, owner, 3)) error = -EACCES;
            else
                error = vfs_create_tmpfs_socket(parent, name, 0777 & ~task_fs_umask(task), owner.uid, owner.gid, inode);
            if (error == -EEXIST) error = -EADDRINUSE;
        }
        // Keep the original in-memory transport on non-tmpfs filesystems.
        vfs_close(parent);
    }
    else
    {
        vfs_node_t node = vfs_open_scoped(paths.root(), paths.cwd(), path, true);
        if (!node)
        {
            error = -vfs_last_error();
            return operation == UnixPathOperation::CheckLegacyBind && error == -ENOENT ? 0 : error;
        }
        const bool socket = tmpfs_is_runtime_node(node) && (node->type & file_socket);
        if (operation == UnixPathOperation::CheckLegacyBind) error = socket ? -EADDRINUSE : 0;
        else if (!socket) error = -ECONNREFUSED;
        else if (!vfs_check_access(node, NULL, IME_FILE_WRITE)) error = -vfs_last_error();
        else if (!unix_mode_allows(node, unix_current_credentials(true).initial, 2)) error = -EACCES;
        else inode = node->inode;
        vfs_close(node);
    }
    return error;
}

static void unix_ns_remove_locked(unix_sock *sk)
{
    unix_sock **slot = &g_unix_namespace;
    while (*slot && *slot != sk) slot = &(*slot)->namespace_next;
    if (*slot) *slot = sk->namespace_next;
    sk->namespace_next = NULL;
}

static unix_sock *unix_ns_lookup(LinuxNetScope scope, const sockaddr_un &address, socklen_t length)
{
    spin_lock(&g_unix_ns_lock);
    unix_sock *found = unix_ns_find_locked(scope, address, length);
    if (found) unix_sock_retain(found);
    spin_unlock(&g_unix_ns_lock);
    return found;
}

static size_t ring_readable(struct unix_sock *sk)
{
    if (sk->in_head >= sk->in_tail) return sk->in_head - sk->in_tail;
    return sk->in_cap - sk->in_tail + sk->in_head;
}

static size_t ring_writable(struct unix_sock *sk)
{
    size_t used = ring_readable(sk);
    size_t free_space = sk->in_cap - used;
    return free_space > 1 ? free_space - 1 : 0;
}

static size_t ring_write(struct unix_sock *sk, const uint8_t *data, size_t len)
{
    const size_t avail = ring_writable(sk);
    if (avail == 0 || len == 0) return 0;
    // A transfer under the endpoint lock spans at most two contiguous
    // regions. Keep the sentinel slot and publish the new index only once.
    const size_t n     = len < avail ? len : avail;
    const size_t span  = sk->in_cap - sk->in_head;
    const size_t first = n < span ? n : span;
    memcpy(sk->in_buf + sk->in_head, data, first);
    if (n > first) memcpy(sk->in_buf, data + first, n - first);
    sk->in_head = n < span ? sk->in_head + n : n - span;
    sk->write_sequence += n;
    return n;
}

static void ring_read(struct unix_sock *sk, uint8_t *data, size_t count, bool peek)
{
    // The caller has already bounded count by the available bytes and
    // any credential or descriptor barrier. Peek observes the same range.
    const size_t span  = sk->in_cap - sk->in_tail;
    const size_t first = count < span ? count : span;
    memcpy(data, sk->in_buf + sk->in_tail, first);
    if (count > first) memcpy(data + first, sk->in_buf, count - first);
    if (peek) return;
    sk->in_tail = count < span ? sk->in_tail + count : count - span;
    sk->read_sequence += count;
}

static bool unix_send_disabled(unix_sock *sk)
{
    spin_lock(&sk->lock);
    bool disabled = sk->closed || sk->write_shutdown;
    spin_unlock(&sk->lock);
    return disabled;
}

static ssize_t unix_send_packet(unix_sock *sk, const void *buffer, size_t bytes, uint64_t flags,
                                UnixRights **rights)
{
    if (bytes > UNIX_PACKET_BYTES_MAX) return -EMSGSIZE;
    if (unix_send_disabled(sk)) return -EPIPE;
    unix_sock *peer = unix_peer_acquire(sk);
    if (!peer) return -ENOTCONN;
    auto *packet = static_cast<UnixPacket *>(malloc(sizeof(UnixPacket) + bytes));
    if (!packet) { unix_sock_release(peer); return -ENOMEM; }
    packet->next = NULL;
    packet->rights = NULL;
    packet->length = bytes;
    packet->credentials = unix_current_credentials(false);
    if (!linux_pid_identity_retain(packet->credentials.identity))
    {
        free(packet);
        unix_sock_release(peer);
        return -EOVERFLOW;
    }
    if (bytes) memcpy(packet->bytes, buffer, bytes);
    ssize_t result;
    for (;;)
    {
        uint32_t observed = poll_readiness_snapshot();
        if (unix_send_disabled(sk)) { result = -EPIPE; break; }
        spin_lock(&peer->lock);
        if (peer->closed || peer->read_shutdown)
        {
            spin_unlock(&peer->lock);
            result = -EPIPE;
            break;
        }
        if (peer->packet_count < UNIX_PACKET_COUNT_MAX && bytes <= UNIX_PACKET_BYTES_MAX - peer->packet_bytes)
        {
            if (rights) { packet->rights = *rights; *rights = NULL; }
            if (peer->packet_tail) peer->packet_tail->next = packet;
            else peer->packet_head = packet;
            peer->packet_tail = packet;
            ++peer->packet_count;
            peer->packet_bytes += bytes;
            spin_unlock(&peer->lock);
            poll_notify_readiness();
            unix_sock_release(peer);
            return ssize_t(bytes);
        }
        spin_unlock(&peer->lock);
        if (flags & O_NONBLOCK) { result = -EAGAIN; break; }
        if (signals_pending_quick(get_current_task())) { result = -EINTR; break; }
        poll_wait_readiness(observed, ~0ULL, true);
    }
    unix_free_packet(packet);
    unix_sock_release(peer);
    return result;
}

static ssize_t unix_receive_packet(unix_sock *sk, void *buffer, size_t bytes, uint64_t flags, bool peek,
                                   UnixRights **rights, UnixMessageCredentials *credentials)
{
    if (!bytes) return 0;
    const tcb_t reader = get_current_task();
    for (;;)
    {
        uint32_t observed = poll_readiness_snapshot();
        spin_lock(&sk->lock);
        UnixPacket *packet = sk->packet_head;
        if (packet)
        {
            size_t length = packet->length, copied = bytes < length ? bytes : length;
            if (copied) memcpy(buffer, packet->bytes, copied);
            UnixRights *batch = packet->rights;
            if (credentials && sk->pass_credentials)
                *credentials = {unix_project_credentials(packet->credentials, reader), true};
            if (peek) unix_rights_retain(batch);
            else
            {
                sk->packet_head = packet->next;
                if (!sk->packet_head) sk->packet_tail = NULL;
                --sk->packet_count;
                sk->packet_bytes -= length;
            }
            spin_unlock(&sk->lock);
            if (!peek) poll_notify_readiness();
            if (rights) *rights = batch;
            else unix_rights_release(batch);
            if (!peek) unix_free_packet(packet);
            return ssize_t(flags & UNIX_RECEIVE_RECORD_LENGTH ? length : copied);
        }
        bool eof = sk->closed || sk->read_shutdown || sk->peer_write_shutdown || !sk->peer;
        spin_unlock(&sk->lock);
        if (eof) return 0;
        if (flags & O_NONBLOCK) return -EAGAIN;
        if (signals_pending_quick(get_current_task())) return -EINTR;
        poll_wait_readiness(observed, ~0ULL, true);
    }
}

ssize_t unix_send_rights(void *impl, const void *buffer, size_t bytes, uint64_t flags, UnixRights **rights)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk || (!buffer && bytes)) return -EINVAL;
    if (sk->type == SOCK_SEQPACKET) return unix_send_packet(sk, buffer, bytes, flags, rights);
    if (sk->type != SOCK_STREAM) return -EINVAL;
    if (unix_send_disabled(sk)) return -EPIPE;
    if (!bytes) return 0;
    unix_sock *peer = unix_peer_acquire(sk);
    if (!peer) return -EPIPE;
    // Allocate and sample identity before publication. A fork can share the
    // endpoint, so its connection credentials cannot identify the sender.
    auto *credential = static_cast<UnixCredentialBatch *>(malloc(sizeof(UnixCredentialBatch)));
    if (!credential) { unix_sock_release(peer); return -ENOMEM; }
    *credential = {NULL, 0, 0, unix_current_credentials(false)};
    if (!linux_pid_identity_retain(credential->value.identity))
    {
        free(credential);
        unix_sock_release(peer);
        return -EOVERFLOW;
    }
    for (;;)
    {
        uint32_t observed = poll_readiness_snapshot();
        if (unix_send_disabled(sk)) { unix_free_credential_batch(credential); unix_sock_release(peer); return -EPIPE; }
        spin_lock(&peer->lock);
        if (peer->closed || peer->read_shutdown)
        {
            spin_unlock(&peer->lock);
            unix_free_credential_batch(credential);
            unix_sock_release(peer);
            return -EPIPE;
        }
        // Readers wait only on an empty stream. Appending to a readable
        // stream cannot unblock a writer either: at the credential limit
        // only the existing tail sender can extend its batch.
        const bool was_empty = peer->in_head == peer->in_tail;
        uint64_t start = peer->write_sequence;
        bool controls_full = rights && *rights && peer->rights_batches >= UNIX_RIGHTS_BATCHES_MAX;
        UnixCredentialBatch *tail = peer->credential_tail;
        bool merge = tail && tail->end == start && unix_same_sender(tail->value, credential->value);
        bool credentials_full = !merge && peer->credential_batches >= UNIX_CREDENTIAL_BATCHES_MAX;
        size_t written = controls_full || credentials_full ? 0 :
                         ring_write(peer, static_cast<const uint8_t *>(buffer), bytes);
        if (written)
        {
            if (merge) tail->end = peer->write_sequence;
            else
            {
                credential->start = start;
                credential->end = peer->write_sequence;
                if (tail) tail->next = credential;
                else peer->credential_head = credential;
                peer->credential_tail = credential;
                ++peer->credential_batches;
                credential = NULL;
            }
            if (rights && *rights)
            {
                UnixRights *batch = *rights;
                batch->start = start;
                batch->end = peer->write_sequence;
                batch->next = NULL;
                if (peer->rights_tail) peer->rights_tail->next = batch;
                else peer->rights_head = batch;
                peer->rights_tail = batch;
                ++peer->rights_batches;
                *rights = NULL;
            }
            spin_unlock(&peer->lock);
            if (was_empty) poll_notify_readiness();
            unix_free_credential_batch(credential);
            unix_sock_release(peer);
            return ssize_t(written);
        }
        spin_unlock(&peer->lock);
        if ((flags & O_NONBLOCK) || signals_pending_quick(get_current_task()))
        {
            unix_free_credential_batch(credential);
            unix_sock_release(peer);
            return flags & O_NONBLOCK ? -EAGAIN : -EINTR;
        }
        poll_wait_readiness(observed, ~0ULL, true);
    }
}

ssize_t unix_receive_rights(void *impl, void *buffer, size_t bytes, uint64_t flags, bool peek, UnixRights **rights,
                            UnixMessageCredentials *credentials)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (rights) *rights = NULL;
    if (credentials) *credentials = {};
    if (!sk || (!buffer && bytes)) return -EINVAL;
    if (sk->type == SOCK_SEQPACKET) return unix_receive_packet(sk, buffer, bytes, flags, peek, rights, credentials);
    if (sk->type != SOCK_STREAM) return -EINVAL;
    if (!bytes) return 0;
    const tcb_t reader = get_current_task();
    for (;;)
    {
        uint32_t observed = poll_readiness_snapshot();
        spin_lock(&sk->lock);
        size_t available = ring_readable(sk);
        if (available)
        {
            size_t count = bytes < available ? bytes : available;
            UnixCredentialBatch *sender = sk->credential_head, *retired = NULL;
            // A read with PASSCRED must never merge two senders. Partial reads
            // retain the range so subsequent reads still report its identity.
            if (sender && sk->pass_credentials)
            {
                if (sender->end - sk->read_sequence < count) count = size_t(sender->end - sk->read_sequence);
                if (credentials) *credentials = {unix_project_credentials(sender->value, reader), true};
            }
            UnixRights *batch = sk->rights_head;
            // A control-bearing send is a stream barrier. Its descriptors
            // accompany the bytes which cross its first byte, including any
            // ordinary prefix, and never consume a later control message.
            bool controls = batch && batch->start - sk->read_sequence < count;
            if (controls && batch->end - sk->read_sequence < count)
                count = size_t(batch->end - sk->read_sequence);
            // A stream writer can wait for any of three resources. A
            // partial read need not release a descriptor or sender batch.
            const bool ring_full = available == sk->in_cap - 1;
            const bool rights_full = sk->rights_batches >= UNIX_RIGHTS_BATCHES_MAX;
            const bool credentials_full = sk->credential_batches >= UNIX_CREDENTIAL_BATCHES_MAX;
            ring_read(sk, static_cast<uint8_t *>(buffer), count, peek);
            if (peek)
            {
                if (controls) unix_rights_retain(batch);
            }
            else
            {
                while (sk->credential_head && sk->credential_head->end <= sk->read_sequence)
                {
                    UnixCredentialBatch *consumed = sk->credential_head;
                    sk->credential_head = consumed->next;
                    consumed->next = retired;
                    retired = consumed;
                    --sk->credential_batches;
                }
                if (!sk->credential_head) sk->credential_tail = NULL;
                if (controls)
                {
                    sk->rights_head = batch->next;
                    if (!sk->rights_head) sk->rights_tail = NULL;
                    --sk->rights_batches;
                    batch->next = NULL;
                }
            }
            spin_unlock(&sk->lock);
            if (!peek && (ring_full || (rights_full && controls) || (credentials_full && retired)))
                poll_notify_readiness();
            while (retired)
            {
                UnixCredentialBatch *next = retired->next;
                unix_free_credential_batch(retired);
                retired = next;
            }
            if (controls)
            {
                if (rights) *rights = batch;
                else unix_rights_release(batch);
            }
            return ssize_t(count);
        }
        bool closed = sk->closed || sk->read_shutdown || sk->peer_write_shutdown || !sk->peer;
        spin_unlock(&sk->lock);
        if (closed) return 0;
        if (flags & O_NONBLOCK) return -EAGAIN;
        if (signals_pending_quick(get_current_task())) return -EINTR;
        poll_wait_readiness(observed, ~0ULL, true);
    }
}

int unix_create(int domain, int type, int protocol, void **out_impl)
{
    (void)domain;
    if (out_impl == NULL) return -EINVAL;
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET) return -EPROTONOSUPPORT;
    if (protocol) return -EPROTONOSUPPORT;

    struct unix_sock *sk = (struct unix_sock *)malloc(sizeof(struct unix_sock));
    if (sk == NULL) return -ENOMEM;
    unix_sock_init(sk, type, protocol);
    if (!sk->in_buf) { free(sk); return -ENOMEM; }
    *out_impl = sk;
    return 0;
}

static int unix_bind_name(unix_sock *sk, const sockaddr_un &address, socklen_t length)
{
    int result = 0;
    uint64_t inode = 0;
    const auto *task = get_current_task();
    // Native listeners (including X11/Wayland) own names until last close.
    // Linux stream listeners on tmpfs have persistent directory entries.
    const bool pathname = address.sun_path[0] && sk->type != SOCK_DGRAM &&
                          task && task->parent_group && task->parent_group->linux_abi;
    if (pathname)
    {
        spin_lock(&g_unix_ns_lock);
        spin_lock(&sk->lock);
        if (sk->state != UNIX_FREE || sk->closed) result = -EINVAL;
        else if (unix_ns_find_locked(sk->net_scope, address, length)) result = -EADDRINUSE;
        else sk->state = UNIX_BINDING;
        spin_unlock(&sk->lock);
        spin_unlock(&g_unix_ns_lock);
        if (result) return result;
        result = unix_path_inode(address, UnixPathOperation::Create, inode);
    }
    else if (address.sun_path[0])
    {
        // Old listeners can outlive unlink. Only the visible directory
        // entry owns the pathname, never an endpoint's saved sockaddr.
        result = unix_path_inode(address, UnixPathOperation::CheckLegacyBind, inode);
    }
    spin_lock(&g_unix_ns_lock);
    spin_lock(&sk->lock);
    if (sk->state != (pathname ? UNIX_BINDING : UNIX_FREE) || sk->closed) result = -EINVAL;
    else if (!result && unix_ns_find_locked(sk->net_scope, address, length, inode)) result = -EADDRINUSE;
    if (result)
    {
        if (pathname && sk->state == UNIX_BINDING) sk->state = UNIX_FREE;
    }
    else
    {
        sk->path_inode = inode;
        sk->local_addr = address;
        sk->local_length = length;
        sk->state = UNIX_BOUND;
        sk->namespace_next = g_unix_namespace;
        g_unix_namespace = sk;
    }
    spin_unlock(&sk->lock);
    spin_unlock(&g_unix_ns_lock);
    return result;
}

int unix_bind(void *impl, const struct sockaddr *addr, socklen_t addrlen)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk || !addr || addrlen < sizeof(sa_family_t)) return -EINVAL;
    if (sk->net_scope != linux_net_scope_current()) return -EACCES;
    if (addr->sa_family != AF_UNIX) return -EAFNOSUPPORT;
    sockaddr_un address;
    socklen_t length;
    if (!unix_address(addr, addrlen, &address, &length)) return -EINVAL;
    if (!address.sun_path[0]) return unix_bind_name(sk, address, length);

    // Serialize the VFS check/create and namespace publication for competing
    // pathname binds. Hash the basename so relative and absolute spellings
    // share a gate. Collisions only serialize, never decide name equality.
    static mutex_t gates[32] = {};
    unsigned hash = 0;
    for (unsigned char c : address.sun_path)
    {
        if (!c) break;
        hash = c == '/' ? 0 : hash * 33 + c;
    }
    mutex_t *gate = &gates[hash % 32];
    int error = mutex_lock(gate);
    if (error) return error;
    int result = unix_bind_name(sk, address, length);
    mutex_unlock(gate);
    return result;
}

int unix_connect(void *impl, const struct sockaddr *addr, socklen_t addrlen)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk || !addr || addrlen < sizeof(sa_family_t)) return -EINVAL;
    if (sk->net_scope != linux_net_scope_current()) return -EACCES;
    if (addr->sa_family != AF_UNIX) return -EAFNOSUPPORT;
    sockaddr_un address;
    socklen_t length;
    if (!unix_address(addr, addrlen, &address, &length)) return -EINVAL;
    if (sk->type == SOCK_DGRAM)
    {
        spin_lock(&sk->lock);
        int result = sk->closed ? -EINVAL : 0;
        if (!result) { sk->peer_addr = address; sk->peer_length = length; sk->state = UNIX_CONNECTED; }
        spin_unlock(&sk->lock);
        return result;
    }

    uint64_t inode = 0;
    int path_error = 0;
    if (address.sun_path[0])
    {
        path_error = unix_path_inode(address, UnixPathOperation::Connect, inode);
        // Native endpoints have no VFS entry. Only an absent name permits
        // a legacy lookup; never bypass a filesystem permission failure.
        if (path_error && (path_error != -ENOENT || task_fs_is_restricted(get_current_task())))
            return path_error;
    }

    // Prepare all storage and credentials before taking any publication lock.
    void *prepared = NULL;
    int result = unix_create(AF_UNIX, sk->type, 0, &prepared);
    if (result) return result;
    auto *server = static_cast<unix_sock *>(prepared);
    UnixCredentialPin connecting;
    if (!connecting.acquire(unix_current_credentials(true)))
    {
        unix_close(server);
        return -EOVERFLOW;
    }
    for (;;)
    {
        uint32_t observed = poll_readiness_snapshot();
        result = 0;
        spin_lock(&g_unix_ns_lock);
        unix_sock *listener = unix_ns_find_locked(sk->net_scope, address, length, inode);
        sockaddr_un local = {};
        socklen_t local_length = sizeof(sa_family_t);
        UnixCredentialPin listening;
        bool pass_credentials = false;
        if (!listener) result = path_error ? path_error : -ECONNREFUSED;
        else
        {
            spin_lock(&listener->lock);
            if (listener->state != UNIX_LISTENING || listener->closed) result = -ECONNREFUSED;
            else if (listener->type != sk->type) result = -EPROTOTYPE;
            else if (listener->pending_count >= listener->backlog) result = -EAGAIN;
            else if (!listening.acquire(listener->credentials)) result = -EOVERFLOW;
            else
            {
                local = listener->local_addr;
                local_length = listener->local_length;
                pass_credentials = listener->pass_credentials;
            }
            spin_unlock(&listener->lock);
        }
        bool nonblocking;
        spin_lock(&sk->lock);
        nonblocking = (sk->open_flags & O_NONBLOCK) != 0;
        if (sk->closed || (sk->state != UNIX_FREE && sk->state != UNIX_BOUND)) result = -EINVAL;
        if (!result)
        {
            server->state = UNIX_CONNECTED;
            server->local_addr = local;
            server->local_length = local_length;
            server->peer_addr = sk->local_addr;
            server->peer_length = sk->local_length;
            server->pass_credentials = pass_credentials;
            server->peer_credentials = connecting.take();
            server->peer_credentials_valid = true;
            server->peer = sk;
            sk->state = UNIX_CONNECTED;
            sk->peer_addr = address;
            sk->peer_length = length;
            sk->peer_credentials = listening.take();
            sk->peer_credentials_valid = true;
            sk->peer = server;
            unix_sock_retain(sk);
            unix_sock_retain(server);
        }
        spin_unlock(&sk->lock);
        if (!result)
        {
            // Close cannot withdraw this listener while namespace is held.
            // Accept may remove older entries, but never observes a partial peer.
            spin_lock(&listener->lock);
            if (listener->pending_tail) listener->pending_tail->pending_next = server;
            else listener->pending_head = server;
            listener->pending_tail = server;
            ++listener->pending_count;
            spin_unlock(&listener->lock);
        }
        spin_unlock(&g_unix_ns_lock);
        if (!result)
        {
            poll_notify_readiness();
            return 0; // Queue consumes the server's original reference.
        }
        if (result != -EAGAIN || nonblocking) break;
        if (signals_pending_quick(get_current_task())) { result = -EINTR; break; }
        poll_wait_readiness(observed, ~0ULL, true);
    }
    unix_close(server);
    return result;
}

int unix_listen(void *impl, int backlog)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk) return -EINVAL;
    if (sk->net_scope != linux_net_scope_current()) return -EACCES;
    UnixCredentialPin credentials;
    if (!credentials.acquire(unix_current_credentials(true))) return -EOVERFLOW;
    spin_lock(&sk->lock);
    int result = 0;
    if (sk->type != SOCK_STREAM && sk->type != SOCK_SEQPACKET) result = -EOPNOTSUPP;
    else if (sk->closed || (sk->state != UNIX_BOUND && sk->state != UNIX_LISTENING)) result = -EINVAL;
    else
    {
        if (sk->state == UNIX_BOUND) sk->credentials = credentials.take();
        sk->state = UNIX_LISTENING;
        sk->backlog = backlog > 0 ? size_t(backlog) : 1;
        if (sk->backlog > 4096) sk->backlog = 4096;
    }
    spin_unlock(&sk->lock);
    if (!result) poll_notify_readiness();
    return result;
}

int unix_accept(void *impl, void **out_new, struct sockaddr *addr, socklen_t *addrlen)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk || !out_new) return -EINVAL;
    if (sk->net_scope != linux_net_scope_current()) return -EACCES;
    for (;;)
    {
        uint32_t observed = poll_readiness_snapshot();
        spin_lock(&sk->lock);
        if (sk->state != UNIX_LISTENING || sk->closed)
        { spin_unlock(&sk->lock); return -EINVAL; }
        unix_sock *accepted = sk->pending_head;
        if (accepted)
        {
            sk->pending_head = accepted->pending_next;
            if (!sk->pending_head) sk->pending_tail = NULL;
            accepted->pending_next = NULL;
            --sk->pending_count;
            spin_unlock(&sk->lock);
            poll_notify_readiness();
            if (addr && addrlen)
            {
                socklen_t bytes = *addrlen < accepted->peer_length ? *addrlen : accepted->peer_length;
                memcpy(addr, &accepted->peer_addr, bytes);
                *addrlen = accepted->peer_length;
            }
            *out_new = accepted;
            return 0; // Transfer the queue's original endpoint reference.
        }
        bool nonblocking = (sk->open_flags & O_NONBLOCK) != 0;
        spin_unlock(&sk->lock);
        if (nonblocking) return -EAGAIN;
        if (signals_pending_quick(get_current_task())) return -EINTR;
        poll_wait_readiness(observed, ~0ULL, true);
    }
}

int unix_getsockname(void *impl, struct sockaddr *addr, socklen_t *addrlen)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk || !addr || !addrlen) return -EINVAL;
    spin_lock(&sk->lock);
    socklen_t bytes = *addrlen < sk->local_length ? *addrlen : sk->local_length;
    memcpy(addr, &sk->local_addr, bytes);
    *addrlen = sk->local_length;
    spin_unlock(&sk->lock);
    return 0;
}

int unix_getpeername(void *impl, struct sockaddr *addr, socklen_t *addrlen)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk || !addr || !addrlen) return -EINVAL;
    spin_lock(&sk->lock);
    if (sk->state != UNIX_CONNECTED) { spin_unlock(&sk->lock); return -ENOTCONN; }
    socklen_t bytes = *addrlen < sk->peer_length ? *addrlen : sk->peer_length;
    memcpy(addr, &sk->peer_addr, bytes);
    *addrlen = sk->peer_length;
    spin_unlock(&sk->lock);
    return 0;
}

int unix_getsockopt(void *impl, int level, int optname, void *optval, socklen_t *optlen)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || optval == NULL || optlen == NULL) return -EINVAL;

    if (level == SOL_SOCKET) {
        switch (optname) {
        case SO_PASSCRED: {
            spin_lock(&sk->lock);
            int value = sk->pass_credentials ? 1 : 0;
            spin_unlock(&sk->lock);
            size_t length = *optlen < sizeof(value) ? *optlen : sizeof(value);
            memcpy(optval, &value, length);
            *optlen = socklen_t(length);
            return 0;
        }
        case SO_TYPE: {
            int val = sk->type;
            size_t copy_len = *optlen < (socklen_t)sizeof(val) ? (size_t)*optlen : sizeof(val);
            memcpy(optval, &val, copy_len);
            *optlen = (socklen_t)sizeof(val);
            return 0;
        }
        case SO_ERROR: {
            int val = 0;
            size_t copy_len = *optlen < (socklen_t)sizeof(val) ? (size_t)*optlen : sizeof(val);
            memcpy(optval, &val, copy_len);
            *optlen = (socklen_t)sizeof(val);
            return 0;
        }
        case SO_PEERCRED: {
            // A connection keeps its establishment-time identity even after
            // the peer exits. No PCB pointer or numeric PID lookup is retained.
            const tcb_t reader = get_current_task();
            spin_lock(&sk->lock);
            socket_peercred value = sk->peer_credentials_valid ? unix_project_credentials(sk->peer_credentials, reader) :
                                                                  socket_peercred{0, uint32_t(-1), uint32_t(-1)};
            spin_unlock(&sk->lock);
            size_t length = *optlen < sizeof(value) ? *optlen : sizeof(value);
            memcpy(optval, &value, length);
            *optlen = socklen_t(length);
            return 0;
        }
        default: return -ENOPROTOOPT;
        }
    }
    return -ENOPROTOOPT;
}

int unix_setsockopt(void *impl, int level, int optname, const void *optval, socklen_t optlen)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk || !optval || optlen < sizeof(int)) return -EINVAL;
    if (level != SOL_SOCKET || optname != SO_PASSCRED || sk->type == SOCK_DGRAM) return -ENOPROTOOPT;
    int value;
    memcpy(&value, optval, sizeof(value));
    spin_lock(&sk->lock);
    sk->pass_credentials = value != 0;
    spin_unlock(&sk->lock);
    return 0;
}

int unix_shutdown(void *impl, int how)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || how < 0 || how > 2) return -EINVAL;
    spin_lock(&sk->lock);
    if (how != 1) sk->read_shutdown = true;
    if (how != 0) sk->write_shutdown = true;
    unix_sock *peer = sk->peer;
    if (peer) unix_sock_retain(peer);
    spin_unlock(&sk->lock);
    if (peer)
    {
        if (how != 0)
        {
            spin_lock(&peer->lock);
            peer->peer_write_shutdown = true;
            spin_unlock(&peer->lock);
        }
        unix_sock_release(peer);
    }
    poll_notify_readiness();
    return 0;
}

ssize_t unix_read(void *impl, void *buf, size_t size, uint64_t flags)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || buf == NULL) return -EINVAL;

    if (sk->type == SOCK_DGRAM) {
        spin_lock(&sk->lock);
        if (sk->dg_queue == NULL) sk->dg_queue = queue_init();
        while (sk->dg_queue->head == NULL) {
            if (sk->closed) { spin_unlock(&sk->lock); return 0; }
            if (flags & O_NONBLOCK) { spin_unlock(&sk->lock); return -EAGAIN; }
            spin_unlock(&sk->lock);
            scheduler_yield();
            spin_lock(&sk->lock);
        }
        struct unix_dgram *dg = (struct unix_dgram *)sk->dg_queue->head->data;
        size_t n = size < dg->len ? size : dg->len;
        memcpy(buf, dg->data, n);
        queue_remove_node(sk->dg_queue, sk->dg_queue->head);
        free(dg);
        spin_unlock(&sk->lock);
        return (ssize_t)n;
    }

    return unix_receive_rights(impl, buf, size, flags, false, NULL);
}

ssize_t unix_write(void *impl, const void *buf, size_t size, uint64_t flags)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || buf == NULL) return -EINVAL;
    if (sk->type == SOCK_SEQPACKET) return unix_send_packet(sk, buf, size, flags, NULL);

    if (sk->type == SOCK_DGRAM) {
        if (sk->net_scope != linux_net_scope_current()) return -EACCES;
        spin_lock(&sk->lock);
        const sockaddr_un address = sk->peer_addr;
        const socklen_t length = sk->peer_length;
        spin_unlock(&sk->lock);
        if (length <= sizeof(sa_family_t) || address.sun_family != AF_UNIX || address.sun_path[0] == '\0')
            return -EDESTADDRREQ;
        struct unix_sock *peer = unix_ns_lookup(sk->net_scope, address, length);
        if (peer == NULL) return -ECONNREFUSED;
        if (peer->dg_queue == NULL) {
            spin_lock(&peer->lock);
            if (peer->dg_queue == NULL) peer->dg_queue = queue_init();
            spin_unlock(&peer->lock);
        }
        struct unix_dgram *dg = (struct unix_dgram *)malloc(sizeof(struct unix_dgram) + size);
        if (dg == NULL) { unix_sock_release(peer); return -ENOMEM; }
        memcpy(&dg->addr, &sk->local_addr, sizeof(dg->addr));
        dg->len = size;
        memcpy(dg->data, buf, size);
        spin_lock(&peer->lock);
        queue_enqueue(peer->dg_queue, dg);
        spin_unlock(&peer->lock);
        unix_sock_release(peer);
        return (ssize_t)size;
    }

    return unix_send_rights(impl, buf, size, flags, NULL);
}

ssize_t unix_sendto(void *impl, const void *buf, size_t size, uint64_t flags,
                    const struct sockaddr *addr, socklen_t addrlen)
{
    (void)flags;
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || buf == NULL) return -EINVAL;

    // Anonymous connected streams (socketpair / Node IPC) have no pathname
    // peer address. Sending without an explicit destination uses their link.
    if (sk->type == SOCK_STREAM || sk->type == SOCK_SEQPACKET) return unix_write(impl, buf, size, flags);

    if (sk->net_scope != linux_net_scope_current()) return -EACCES;
    if (addr != NULL) {
        if (addrlen < sizeof(sa_family_t)) return -EINVAL;
        if (addr->sa_family != AF_UNIX) return -EAFNOSUPPORT;
        sockaddr_un destination;
        socklen_t length;
        if (!unix_address(addr, addrlen, &destination, &length)) return -EINVAL;
        if (destination.sun_path[0] == '\0') return -EDESTADDRREQ;

        struct unix_sock *peer = unix_ns_lookup(sk->net_scope, destination, length);
        if (peer == NULL) return -ECONNREFUSED;

        if (peer->dg_queue == NULL) {
            spin_lock(&peer->lock);
            if (peer->dg_queue == NULL) peer->dg_queue = queue_init();
            spin_unlock(&peer->lock);
        }
        struct unix_dgram *dg = (struct unix_dgram *)malloc(sizeof(struct unix_dgram) + size);
        if (dg == NULL) { unix_sock_release(peer); return -ENOMEM; }
        if (sk->local_addr.sun_family == AF_UNIX)
            memcpy(&dg->addr, &sk->local_addr, sizeof(dg->addr));
        else
            memset(&dg->addr, 0, sizeof(dg->addr));
        dg->addr.sun_family = AF_UNIX;
        dg->len = size;
        memcpy(dg->data, buf, size);
        spin_lock(&peer->lock);
        queue_enqueue(peer->dg_queue, dg);
        spin_unlock(&peer->lock);
        unix_sock_release(peer);
        return (ssize_t)size;
    }

    return unix_write(impl, buf, size, flags);
}

ssize_t unix_recvfrom(void *impl, void *buf, size_t size, uint64_t flags,
                      struct sockaddr *addr, socklen_t *addrlen)
{
    (void)flags;
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || buf == NULL) return -EINVAL;

    // recvmsg uses the provider's recvfrom entry even for connected streams.
    // Receive stream bytes from the ring; the datagram queue cannot satisfy it.
    if (sk->type == SOCK_STREAM || sk->type == SOCK_SEQPACKET)
    {
        ssize_t result = unix_read(impl, buf, size, flags);
        if (result >= 0 && addrlen) *addrlen = 0;
        return result;
    }

    spin_lock(&sk->lock);
    if (sk->dg_queue == NULL) sk->dg_queue = queue_init();
    while (sk->dg_queue->head == NULL) {
        if (sk->closed) { spin_unlock(&sk->lock); return 0; }
        spin_unlock(&sk->lock);
        scheduler_yield();
        spin_lock(&sk->lock);
    }
    struct unix_dgram *dg = (struct unix_dgram *)sk->dg_queue->head->data;
    size_t n = size < dg->len ? size : dg->len;
    memcpy(buf, dg->data, n);

    if (addr != NULL && addrlen != NULL) {
        socklen_t clen = *addrlen < (socklen_t)sizeof(dg->addr) ? *addrlen : (socklen_t)sizeof(dg->addr);
        memcpy(addr, &dg->addr, clen);
        *addrlen = sizeof(dg->addr);
    }

    queue_remove_node(sk->dg_queue, sk->dg_queue->head);
    free(dg);
    spin_unlock(&sk->lock);
    return (ssize_t)n;
}

int unix_poll(void *impl, size_t events)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk) return -EINVAL;
    // Readability and hangup are local. Only write readiness needs the
    // sender's identity and a temporary reference to the peer's queue.
    const bool check_write = (events & POLLOUT) != 0;
    const auto sender = check_write ? unix_current_credentials(false) : UnixKernelCredentials{};
    int revents = 0;
    spin_lock(&sk->lock);
    if (sk->type == SOCK_DGRAM)
    {
        if (sk->dg_queue && sk->dg_queue->head) revents |= POLLIN;
    }
    else if (sk->type == SOCK_SEQPACKET ? sk->packet_head != NULL : ring_readable(sk) != 0) revents |= POLLIN;
    if (sk->read_shutdown || sk->peer_write_shutdown) revents |= POLLIN;
    if (sk->closed)
    {
        revents |= POLLHUP;
        // Peer close makes the next connection-oriented read return EOF.
        // POLLIN must remain set after buffered data drains: callers may
        // inspect only readability before receiving the final zero length.
        if (sk->type == SOCK_STREAM || sk->type == SOCK_SEQPACKET) revents |= POLLIN;
    }
    bool write_shutdown = sk->write_shutdown;
    if (sk->state == UNIX_LISTENING && sk->pending_head) revents |= POLLIN;
    unix_sock *peer = check_write ? sk->peer : NULL;
    if (peer) unix_sock_retain(peer);
    else if (sk->type == SOCK_DGRAM) revents |= POLLOUT;
    spin_unlock(&sk->lock);

    if (peer)
    {
        spin_lock(&peer->lock);
        bool writable = sk->type == SOCK_SEQPACKET ?
            peer->packet_count < UNIX_PACKET_COUNT_MAX && peer->packet_bytes < UNIX_PACKET_BYTES_MAX :
            ring_writable(peer) != 0;
        if (sk->type == SOCK_STREAM && peer->credential_batches >= UNIX_CREDENTIAL_BATCHES_MAX)
        {
            UnixCredentialBatch *tail = peer->credential_tail;
            writable = writable && tail && unix_same_sender(tail->value, sender);
        }
        if (!write_shutdown && !peer->closed && !peer->read_shutdown && writable) revents |= POLLOUT;
        spin_unlock(&peer->lock);
        unix_sock_release(peer);
    }
    // EOF/hangup must reach epoll even when its caller requested only input.
    return revents & (int(events) | POLLHUP | POLLERR);
}

int unix_close(void *impl)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk) return 0;
    spin_lock(&g_unix_ns_lock);
    spin_lock(&sk->lock);
    sk->closed = true;
    unix_sock *peer = sk->peer;
    unix_sock *pending = sk->pending_head;
    sk->peer = sk->pending_head = sk->pending_tail = NULL;
    sk->pending_count = 0;
    sk->state = UNIX_FREE;
    unix_ns_remove_locked(sk);
    spin_unlock(&sk->lock);
    spin_unlock(&g_unix_ns_lock);

    while (pending)
    {
        unix_sock *next = pending->pending_next;
        pending->pending_next = NULL;
        unix_close(pending);
        pending = next;
    }
    if (peer)
    {
        // Transfer the link's reference to this local until detachment ends.
        // Concurrent opposite-end close may already own the other backlink.
        spin_lock(&peer->lock);
        bool backlink = peer->peer == sk;
        if (backlink) { peer->closed = true; peer->peer = NULL; }
        spin_unlock(&peer->lock);
        if (backlink) unix_sock_release(sk);
        unix_sock_release(peer);
    }
    poll_notify_readiness();
    unix_sock_release(sk);
    return 0;
}

int unix_set_flags(void *impl, uint64_t flags)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk) return -EINVAL;
    spin_lock(&sk->lock);
    sk->open_flags = flags;
    spin_unlock(&sk->lock);
    return 0;
}

int unix_socketpair(int type, int protocol, int sv[2])
{
    if (sv == NULL) return -EINVAL;
    if (type & ~(SOCK_TYPE_MASK | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    uint64_t flags = O_RDWR | (type & (SOCK_NONBLOCK | SOCK_CLOEXEC));
    type &= SOCK_TYPE_MASK;
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET) return -EPROTONOSUPPORT;

    init_unix_provider();

    void *s1 = NULL, *s2 = NULL;
    int ret = unix_create(AF_UNIX, type, protocol, &s1);
    if (ret < 0) return ret;
    ret = unix_create(AF_UNIX, type, protocol, &s2);
    if (ret < 0) { unix_close(s1); return ret; }

    struct unix_sock *sk1 = (struct unix_sock *)s1;
    struct unix_sock *sk2 = (struct unix_sock *)s2;
    const auto credentials = unix_current_credentials(true);
    UnixCredentialPin first, second;
    if (!first.acquire(credentials) || !second.acquire(credentials))
    {
        unix_close(sk2);
        unix_close(sk1);
        return -EOVERFLOW;
    }

    sk1->state = UNIX_CONNECTED;
    sk2->state = UNIX_CONNECTED;
    sk1->local_addr.sun_family = AF_UNIX;
    sk2->local_addr.sun_family = AF_UNIX;
    sk1->peer = sk2;
    sk2->peer = sk1;
    sk1->peer_credentials = first.take();
    sk2->peer_credentials = second.take();
    sk1->peer_credentials_valid = sk2->peer_credentials_valid = true;
    unix_sock_retain(sk2);
    unix_sock_retain(sk1);

    // The allocator consumes each supplied implementation on every path.
    sv[0] = socketfs_alloc_fd_with_provider(s1, flags, &g_unix_provider);
    if (sv[0] < 0) { unix_close(s2); return sv[0]; }
    sv[1] = socketfs_alloc_fd_with_provider(s2, flags, &g_unix_provider);
    if (sv[1] < 0)
    {
        fd_file_handle *handle = fd_detach_descriptor(get_current_task()->parent_group, size_t(sv[0]));
        if (handle) fd_retire_handle(handle);
        return sv[1];
    }
    return 0;
}
