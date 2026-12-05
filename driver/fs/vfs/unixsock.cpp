#define ALL_IMPLEMENTATION
#include <net/unixsock.h>
#include <net/socket.h>
#include <errno.h>
#include <krlibc.h>
#include <mm/heap.h>
#include <task/pcb.h>
#include <task/poll.h>
#include <syscall/fd_lifetime.h>
#include <syscall/signal.h>
#include <user/user.h>

socket_provider_t g_unix_provider;

void init_unix_provider(void)
{
    static bool inited = false;
    if (inited) return;
    inited = true;
    memset(&g_unix_provider, 0, sizeof(g_unix_provider));
    g_unix_provider.create       = unix_create;
    g_unix_provider.close        = unix_close;
    g_unix_provider.read         = unix_read;
    g_unix_provider.write        = unix_write;
    g_unix_provider.bind         = unix_bind;
    g_unix_provider.recvfrom     = unix_recvfrom;
    g_unix_provider.sendto       = unix_sendto;
    g_unix_provider.getsockname  = unix_getsockname;
    g_unix_provider.getpeername  = unix_getpeername;
    g_unix_provider.getsockopt   = unix_getsockopt;
    g_unix_provider.connect      = unix_connect;
    g_unix_provider.listen       = unix_listen;
    g_unix_provider.accept       = unix_accept;
    g_unix_provider.shutdown     = unix_shutdown;
    g_unix_provider.poll         = unix_poll;
    g_unix_provider.set_flags    = unix_set_flags;
}

static lock_queue *g_unix_namespace = NULL;
static spin_t      g_unix_ns_lock   = SPIN_INIT;

static socket_peercred unix_current_credentials()
{
    const auto *user = task_effective_user();
    tcb_t task = get_current_task();
    int32_t pid = task && task->parent_group ? int32_t(task->parent_group->pid) : 0;
    return {pid, user_uid(user), user_gid(user)};
}

static void unix_sock_init(struct unix_sock *sk, int type, int protocol)
{
    sk->state    = UNIX_FREE;
    sk->type     = type;
    sk->protocol = protocol;
    sk->peer     = NULL;
    sk->conn_queue = NULL;
    sk->in_cap = UNIX_RING_SIZE;
    sk->in_buf = (uint8_t *)malloc(UNIX_RING_SIZE);
    sk->in_head = sk->in_tail = 0;
    sk->read_sequence = sk->write_sequence = 0;
    sk->rights_head = sk->rights_tail = NULL;
    sk->rights_batches = 0;
    sk->dg_queue = NULL;
    sk->lock     = SPIN_INIT;
    sk->refcount = 1;
    sk->closed   = false;
    sk->open_flags = 0;
    sk->peer_credentials_valid = false;
    sk->credentials = {};
    sk->peer_credentials = {};
    memset(&sk->local_addr, 0, sizeof(sk->local_addr));
    memset(&sk->peer_addr, 0, sizeof(sk->peer_addr));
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
    while (UnixRights *batch = sk->rights_head)
    {
        sk->rights_head = batch->next;
        unix_rights_release(batch);
    }
    if (sk->in_buf) free(sk->in_buf);
    if (sk->conn_queue)
    {
        // Unaccepted endpoints own their original reference through the queue.
        // Detach/close their peer links outside every endpoint/namespace lock.
        while (auto *pending = static_cast<unix_sock *>(queue_dequeue(sk->conn_queue))) unix_close(pending);
        queue_destroy(sk->conn_queue);
    }
    if (sk->dg_queue)
    {
        while (void *datagram = queue_dequeue(sk->dg_queue)) free(datagram);
        queue_destroy(sk->dg_queue);
    }
    free(sk);
}

static void unix_sock_release(struct unix_sock *sk)
{
    if (__atomic_sub_fetch(&sk->refcount, size_t(1), __ATOMIC_ACQ_REL) == 0) unix_sock_free(sk);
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

static void unix_ns_register(struct unix_sock *sk)
{
    if (sk->local_addr.sun_path[0] == '\0') return;
    spin_lock(&g_unix_ns_lock);
    if (g_unix_namespace == NULL)
        g_unix_namespace = queue_init();
    if (g_unix_namespace != NULL)
        queue_enqueue(g_unix_namespace, sk);
    spin_unlock(&g_unix_ns_lock);
}

static void unix_ns_unregister(struct unix_sock *sk)
{
    if (g_unix_namespace == NULL) return;
    spin_lock(&g_unix_ns_lock);
    lock_node *node = g_unix_namespace->head;
    while (node != NULL) {
        if (node->data == sk) {
            queue_remove_node(g_unix_namespace, node);
            break;
        }
        node = node->next;
    }
    spin_unlock(&g_unix_ns_lock);
}

static struct unix_sock *unix_ns_lookup(const char *path)
{
    if (g_unix_namespace == NULL || path == NULL) return NULL;
    spin_lock(&g_unix_ns_lock);
    lock_node *node = g_unix_namespace->head;
    while (node != NULL) {
        struct unix_sock *sk = (struct unix_sock *)node->data;
        if (sk != NULL && sk->state >= UNIX_BOUND &&
            sk->local_addr.sun_path[0] != '\0' &&
            !strcmp(sk->local_addr.sun_path, path)) {
            unix_sock_retain(sk);
            spin_unlock(&g_unix_ns_lock);
            return sk;
        }
        node = node->next;
    }
    spin_unlock(&g_unix_ns_lock);
    return NULL;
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
    size_t avail = ring_writable(sk);
    if (avail == 0 || len == 0) return 0;
    size_t n = len < avail ? len : avail;
    for (size_t i = 0; i < n; i++) {
        sk->in_buf[sk->in_head] = data[i];
        sk->in_head = (sk->in_head + 1) % sk->in_cap;
    }
    sk->write_sequence += n;
    return n;
}

static size_t ring_read(struct unix_sock *sk, uint8_t *data, size_t len)
{
    size_t avail = ring_readable(sk);
    if (avail == 0 || len == 0) return 0;
    size_t n = len < avail ? len : avail;
    for (size_t i = 0; i < n; i++) {
        data[i] = sk->in_buf[sk->in_tail];
        sk->in_tail = (sk->in_tail + 1) % sk->in_cap;
    }
    sk->read_sequence += n;
    return n;
}

ssize_t unix_send_rights(unix_sock *socket, const void *buffer, size_t bytes, uint64_t flags, UnixRights **rights)
{
    if (!bytes) return 0;
    unix_sock *peer = unix_peer_acquire(socket);
    if (!peer) return -EPIPE;

    ssize_t result;
    for (;;)
    {
        const uint32_t observed = poll_readiness_snapshot();
        spin_lock(&peer->lock);
        bool closed = peer->closed;
        const uint64_t start = peer->write_sequence;
        bool controls_full = rights && *rights && peer->rights_batches >= UNIX_RIGHTS_BATCHES_MAX;
        size_t written = closed || controls_full ? 0 :
                         ring_write(peer, static_cast<const uint8_t *>(buffer), bytes);
        if (written && rights && *rights)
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
        if (written)
        {
            poll_notify_readiness();
            result = ssize_t(written);
            break;
        }
        if (closed) { result = -EPIPE; break; }
        if (flags & O_NONBLOCK) { result = -EAGAIN; break; }
        if (signals_pending_quick(get_current_task())) { result = -EINTR; break; }
        poll_wait_readiness(observed, ~0ULL, true);
    }
    unix_sock_release(peer);
    return result;
}

ssize_t unix_receive_rights(unix_sock *socket, void *buffer, size_t bytes, uint64_t flags, bool peek,
                            UnixRights **rights)
{
    if (rights) *rights = NULL;
    if (!bytes) return 0;
    for (;;)
    {
        const uint32_t observed = poll_readiness_snapshot();
        spin_lock(&socket->lock);
        size_t available = ring_readable(socket);
        if (available)
        {
            size_t count = bytes < available ? bytes : available;
            UnixRights *batch = socket->rights_head;
            // A control-bearing write ends recvmsg at the end of its bytes.
            // The first read crossing its start owns the ancillary references.
            const uint64_t start = socket->read_sequence;
            bool controls = batch && batch->start - start < count;
            if (controls && rights && batch->end - socket->read_sequence < count)
                count = size_t(batch->end - socket->read_sequence);
            if (peek)
            {
                auto *destination = static_cast<uint8_t *>(buffer);
                for (size_t index = 0; index < count; ++index)
                    destination[index] = socket->in_buf[(socket->in_tail + index) % socket->in_cap];
                if (controls && rights) unix_rights_retain(batch);
            }
            else
            {
                ring_read(socket, static_cast<uint8_t *>(buffer), count);
                if (controls)
                {
                    // Plain reads may cross several batches. Detach in order
                    // under the lock and drop the consumed references outside.
                    UnixRights *last = batch;
                    while (!rights && last->next && last->next->start - start < count)
                    {
                        last = last->next;
                        --socket->rights_batches;
                    }
                    socket->rights_head = last->next;
                    if (!socket->rights_head) socket->rights_tail = NULL;
                    --socket->rights_batches;
                    last->next = NULL;
                }
            }
            spin_unlock(&socket->lock);
            if (!peek) poll_notify_readiness();
            if (controls)
            {
                if (rights) *rights = batch;
                else if (!peek)
                    while (batch)
                    {
                        UnixRights *next = batch->next;
                        unix_rights_release(batch);
                        batch = next;
                    }
            }
            return ssize_t(count);
        }
        bool closed = socket->closed || !socket->peer;
        spin_unlock(&socket->lock);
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
    if (type != SOCK_STREAM && type != SOCK_DGRAM) return -EPROTONOSUPPORT;

    struct unix_sock *sk = (struct unix_sock *)malloc(sizeof(struct unix_sock));
    if (sk == NULL) return -ENOMEM;
    unix_sock_init(sk, type, protocol);
    if (!sk->in_buf) { free(sk); return -ENOMEM; }
    *out_impl = sk;
    return 0;
}

int unix_bind(void *impl, const struct sockaddr *addr, socklen_t addrlen)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || addr == NULL) return -EINVAL;
    if (addrlen < (socklen_t)sizeof(sa_family_t)) return -EINVAL;

    const struct sockaddr_un *sunaddr = (const struct sockaddr_un *)addr;
    if (sunaddr->sun_family != AF_UNIX) return -EAFNOSUPPORT;

    spin_lock(&sk->lock);
    if (sk->state != UNIX_FREE) { spin_unlock(&sk->lock); return -EINVAL; }

    size_t max_path = 0;
    if (addrlen > (socklen_t)offsetof(struct sockaddr_un, sun_path)) {
        max_path = (size_t)addrlen - offsetof(struct sockaddr_un, sun_path);
        if (max_path > UNIX_PATH_MAX) max_path = UNIX_PATH_MAX;
    }

    if (max_path > 0 && sunaddr->sun_path[0] != '\0') {
        struct unix_sock *existing = unix_ns_lookup(sunaddr->sun_path);
        if (existing != NULL) {
            spin_unlock(&sk->lock);
            unix_sock_release(existing);
            return -EADDRINUSE;
        }
    }

    memcpy(&sk->local_addr, sunaddr, addrlen < sizeof(sk->local_addr) ? (size_t)addrlen : sizeof(sk->local_addr));
    sk->state = UNIX_BOUND;

    if (max_path > 0 && sunaddr->sun_path[0] != '\0')
        unix_ns_register(sk);

    spin_unlock(&sk->lock);
    return 0;
}

int unix_connect(void *impl, const struct sockaddr *addr, socklen_t addrlen)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || addr == NULL) return -EINVAL;

    const struct sockaddr_un *sunaddr = (const struct sockaddr_un *)addr;
    if (sunaddr->sun_family != AF_UNIX) return -EAFNOSUPPORT;

    const socket_peercred credentials = unix_current_credentials();
    spin_lock(&sk->lock);
    if (sk->state != UNIX_FREE && sk->state != UNIX_BOUND) {
        spin_unlock(&sk->lock);
        return -EINVAL;
    }

    if (sk->local_addr.sun_family != AF_UNIX)
        sk->local_addr.sun_family = AF_UNIX;

    memcpy(&sk->peer_addr, sunaddr, addrlen < sizeof(sk->peer_addr) ? (size_t)addrlen : sizeof(sk->peer_addr));

    if (sk->type == SOCK_DGRAM) {
        sk->state = UNIX_CONNECTED;
        spin_unlock(&sk->lock);
        return 0;
    }

    struct unix_sock *listener = NULL;
    if (sunaddr->sun_path[0] != '\0')
        listener = unix_ns_lookup(sunaddr->sun_path);

    if (listener == NULL) { spin_unlock(&sk->lock); return -ECONNREFUSED; }

    spin_lock(&listener->lock);
    if (listener->state != UNIX_LISTENING || listener->conn_queue == NULL) {
        spin_unlock(&listener->lock);
        spin_unlock(&sk->lock);
        unix_sock_release(listener);
        return -ECONNREFUSED;
    }

    struct unix_sock *server_sk = (struct unix_sock *)malloc(sizeof(struct unix_sock));
    if (server_sk == NULL) {
        spin_unlock(&listener->lock);
        spin_unlock(&sk->lock);
        unix_sock_release(listener);
        return -ENOMEM;
    }
    unix_sock_init(server_sk, SOCK_STREAM, 0);
    server_sk->state = UNIX_CONNECTED;
    server_sk->local_addr = listener->local_addr;
    server_sk->peer_addr  = sk->local_addr;
    server_sk->peer = sk;
    server_sk->peer_credentials = credentials;
    server_sk->peer_credentials_valid = true;
    sk->peer_credentials = listener->credentials;
    sk->peer_credentials_valid = true;

    // Both published peer links own independent endpoint references.
    unix_sock_retain(sk);
    unix_sock_retain(server_sk);
    sk->state = UNIX_CONNECTED;
    sk->peer  = server_sk;
    queue_enqueue(listener->conn_queue, server_sk);
    spin_unlock(&listener->lock);
    spin_unlock(&sk->lock);
    poll_notify_readiness();
    unix_sock_release(listener);
    return 0;
}

int unix_listen(void *impl, int backlog)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL) return -EINVAL;

    const socket_peercred credentials = unix_current_credentials();
    spin_lock(&sk->lock);
    if (sk->type != SOCK_STREAM) { spin_unlock(&sk->lock); return -EOPNOTSUPP; }
    if (sk->state != UNIX_BOUND) { spin_unlock(&sk->lock); return -EINVAL; }

    sk->credentials = credentials;
    sk->state = UNIX_LISTENING;
    if (sk->conn_queue == NULL)
        sk->conn_queue = queue_init();
    (void)backlog;
    spin_unlock(&sk->lock);
    return 0;
}

int unix_accept(void *impl, void **out_new, struct sockaddr *addr, socklen_t *addrlen)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || out_new == NULL) return -EINVAL;

    unix_sock *new_sk;
    for (;;)
    {
        const uint32_t observed = poll_readiness_snapshot();
        spin_lock(&sk->lock);
        if (sk->state != UNIX_LISTENING || sk->closed || !sk->conn_queue)
        {
            spin_unlock(&sk->lock);
            return -EINVAL;
        }
        if (sk->conn_queue->head)
        {
            new_sk = static_cast<unix_sock *>(sk->conn_queue->head->data);
            queue_remove_node(sk->conn_queue, sk->conn_queue->head);
            spin_unlock(&sk->lock);
            break;
        }
        bool nonblocking = (sk->open_flags & O_NONBLOCK) != 0;
        spin_unlock(&sk->lock);
        if (nonblocking) return -EAGAIN;
        if (signals_pending_quick(get_current_task())) return -EINTR;
        poll_wait_readiness(observed, ~0ULL, true);
    }

    if (addr && addrlen)
    {
        socklen_t copy = *addrlen < sizeof(new_sk->peer_addr) ? *addrlen : sizeof(new_sk->peer_addr);
        memcpy(addr, &new_sk->peer_addr, copy);
        *addrlen = sizeof(new_sk->peer_addr);
    }
    *out_new = new_sk;
    return 0;
}

int unix_getsockname(void *impl, struct sockaddr *addr, socklen_t *addrlen)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || addr == NULL || addrlen == NULL) return -EINVAL;
    socklen_t copy = *addrlen < (socklen_t)sizeof(sk->local_addr) ? *addrlen : (socklen_t)sizeof(sk->local_addr);
    memcpy(addr, &sk->local_addr, copy);
    *addrlen = sizeof(sk->local_addr);
    return 0;
}

int unix_getpeername(void *impl, struct sockaddr *addr, socklen_t *addrlen)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || addr == NULL || addrlen == NULL) return -EINVAL;
    if (sk->peer_addr.sun_family != AF_UNIX) return -ENOTCONN;
    socklen_t copy = *addrlen < (socklen_t)sizeof(sk->peer_addr) ? *addrlen : (socklen_t)sizeof(sk->peer_addr);
    memcpy(addr, &sk->peer_addr, copy);
    *addrlen = sizeof(sk->peer_addr);
    return 0;
}

int unix_getsockopt(void *impl, int level, int optname, void *optval, socklen_t *optlen)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || optval == NULL || optlen == NULL) return -EINVAL;

    if (level == SOL_SOCKET) {
        switch (optname) {
        case SO_PEERCRED:
        {
            spin_lock(&sk->lock);
            socket_peercred credentials = sk->peer_credentials;
            bool connected = sk->peer_credentials_valid;
            spin_unlock(&sk->lock);
            if (!connected) return -ENOTCONN;
            size_t length = *optlen < sizeof(credentials) ? *optlen : sizeof(credentials);
            memcpy(optval, &credentials, length);
            *optlen = sizeof(credentials);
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
        default: return -ENOPROTOOPT;
        }
    }
    return -ENOPROTOOPT;
}

int unix_shutdown(void *impl, int how)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL) return -EINVAL;
    (void)how;
    spin_lock(&sk->lock);
    sk->closed = true;
    spin_unlock(&sk->lock);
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

    return unix_receive_rights(sk, buf, size, flags, false, NULL);
}

ssize_t unix_write(void *impl, const void *buf, size_t size, uint64_t flags)
{
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || buf == NULL) return -EINVAL;

    if (sk->type == SOCK_DGRAM) {
        if (sk->peer_addr.sun_family != AF_UNIX || sk->peer_addr.sun_path[0] == '\0')
            return -EDESTADDRREQ;
        struct unix_sock *peer = unix_ns_lookup(sk->peer_addr.sun_path);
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

    const auto *bytes = static_cast<const uint8_t *>(buf);
    size_t written = 0;
    while (written < size)
    {
        ssize_t result = unix_send_rights(sk, bytes + written, size - written, flags, NULL);
        if (result <= 0) return written ? ssize_t(written) : result;
        written += size_t(result);
    }
    return ssize_t(written);
}

ssize_t unix_sendto(void *impl, const void *buf, size_t size, uint64_t flags,
                    const struct sockaddr *addr, socklen_t addrlen)
{
    (void)flags;
    struct unix_sock *sk = (struct unix_sock *)impl;
    if (sk == NULL || buf == NULL) return -EINVAL;

    // Anonymous connected streams (socketpair / Node IPC) have no pathname
    // peer address. Sending without an explicit destination uses their link.
    if (sk->type == SOCK_STREAM) return unix_write(impl, buf, size, flags);

    if (addr != NULL && addrlen >= (socklen_t)sizeof(sa_family_t)) {
        const struct sockaddr_un *sunaddr = (const struct sockaddr_un *)addr;
        if (sunaddr->sun_family != AF_UNIX) return -EAFNOSUPPORT;
        if (sunaddr->sun_path[0] == '\0') return -EDESTADDRREQ;

        struct unix_sock *peer = unix_ns_lookup(sunaddr->sun_path);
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

    if (sk->peer_addr.sun_family != AF_UNIX) return -EDESTADDRREQ;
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
    if (sk->type == SOCK_STREAM)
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
    int revents = 0;
    spin_lock(&sk->lock);
    if (sk->type == SOCK_DGRAM)
    {
        if (sk->dg_queue && sk->dg_queue->head) revents |= POLLIN;
    }
    else if (ring_readable(sk)) revents |= POLLIN;
    if (sk->closed) revents |= POLLHUP;
    if (sk->state == UNIX_LISTENING && sk->conn_queue && sk->conn_queue->head) revents |= POLLIN;
    unix_sock *peer = sk->peer;
    if (peer) unix_sock_retain(peer);
    else if (sk->type == SOCK_DGRAM) revents |= POLLOUT;
    spin_unlock(&sk->lock);

    if (peer)
    {
        spin_lock(&peer->lock);
        if (!peer->closed && ring_writable(peer)) revents |= POLLOUT;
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
    spin_lock(&sk->lock);
    sk->closed = true;
    unix_sock *peer = sk->peer;
    sk->peer = NULL;
    bool bound = sk->state >= UNIX_BOUND;
    sk->state = UNIX_FREE;
    spin_unlock(&sk->lock);

    if (peer)
    {
        // Transfer the link's reference to this local until detachment ends.
        // Concurrent opposite-end close may already own the other backlink.
        spin_lock(&peer->lock);
        bool backlink = peer->peer == sk;
        if (backlink)
        {
            peer->closed = true;
            peer->peer = NULL;
        }
        spin_unlock(&peer->lock);
        if (backlink) unix_sock_release(sk);
        unix_sock_release(peer);
    }
    if (bound) unix_ns_unregister(sk);
    poll_notify_readiness();
    unix_sock_release(sk); // The provider's original open-endpoint reference.
    return 0;
}

int unix_set_flags(void *impl, uint64_t flags)
{
    auto *sk = static_cast<unix_sock *>(impl);
    if (!sk) return -EINVAL;
    spin_lock(&sk->lock);
    bool changed = ((sk->open_flags ^ flags) & O_NONBLOCK) != 0;
    sk->open_flags = flags;
    spin_unlock(&sk->lock);
    if (changed) poll_notify_readiness();
    return 0;
}

int unix_socketpair(int type, int protocol, int sv[2])
{
    if (sv == NULL) return -EINVAL;
    if (type & ~(SOCK_TYPE_MASK | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    uint64_t flags = O_RDWR | (type & (SOCK_NONBLOCK | SOCK_CLOEXEC));
    type &= SOCK_TYPE_MASK;
    if (type != SOCK_STREAM && type != SOCK_DGRAM) return -EPROTONOSUPPORT;

    init_unix_provider();

    void *s1 = NULL, *s2 = NULL;
    int ret = unix_create(AF_UNIX, type, protocol, &s1);
    if (ret < 0) return ret;
    ret = unix_create(AF_UNIX, type, protocol, &s2);
    if (ret < 0) { unix_close(s1); return ret; }

    struct unix_sock *sk1 = (struct unix_sock *)s1;
    struct unix_sock *sk2 = (struct unix_sock *)s2;

    sk1->state = UNIX_CONNECTED;
    sk2->state = UNIX_CONNECTED;
    sk1->local_addr.sun_family = AF_UNIX;
    sk2->local_addr.sun_family = AF_UNIX;
    sk1->peer_credentials = sk2->peer_credentials = unix_current_credentials();
    sk1->peer_credentials_valid = sk2->peer_credentials_valid = true;
    sk1->peer = sk2;
    sk2->peer = sk1;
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
