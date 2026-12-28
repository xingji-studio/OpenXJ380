#pragma once

#include <krlibc.h>
#include <lock_queue.h>
#include <net/linux_net_scope.h>
#include <net/socket.h>
#include <syscall/syscall.h>
#include <cpu/lock.h>

#define UNIX_PATH_MAX   108
#define UNIX_RING_SIZE  65536
#define UNIX_RIGHTS_MAX 253
#define UNIX_RIGHTS_BATCHES_MAX 256
#define UNIX_CREDENTIAL_BATCHES_MAX 256
#define UNIX_PACKET_BYTES_MAX 65536
#define UNIX_PACKET_COUNT_MAX 256
// Internal receive option: report the full record length after copying only
// the caller's capacity. The Linux adapter derives MSG_TRUNC from this value.
#define UNIX_RECEIVE_RECORD_LENGTH 0x20

// Kernel-private SCM_RIGHTS storage. Prepared duplicate handles own their VFS
// references independently of the sender's descriptor table and lifetime.
struct UnixRights
{
    UnixRights *next;
    uint64_t start, end;
    size_t references, count;
    fd_file_handle *files[UNIX_RIGHTS_MAX];
};

void unix_rights_retain(UnixRights *rights);
void unix_rights_release(UnixRights *rights);

// Message credentials describe the task which sent these bytes. They are
// independent of SO_PEERCRED's immutable connection-establishment identity.
struct UnixMessageCredentials
{
    socket_peercred value;
    bool present;
};

struct LinuxPidIdentity;

// Stored IDs are in the initial namespace. The optional identity is owned
// by the socket or queued record and can outlive the task that sent it.
struct UnixKernelCredentials
{
    socket_peercred initial;
    LinuxPidIdentity *identity;
};

struct UnixCredentialBatch
{
    UnixCredentialBatch *next;
    uint64_t start, end;
    UnixKernelCredentials value;
};

struct sockaddr_un {
    sa_family_t sun_family;
    char        sun_path[UNIX_PATH_MAX];
};

enum unix_sock_state {
    UNIX_FREE = 0,
    UNIX_BINDING,
    UNIX_BOUND,
    UNIX_LISTENING,
    UNIX_CONNECTING,
    UNIX_CONNECTED,
};

struct unix_sock {
    enum unix_sock_state state;
    int                  type;
    int                  protocol;
    LinuxNetScope        net_scope; // Immutable, even when a descriptor is passed to another scope.
    uint64_t             path_inode; // Runtime tmpfs identity. Zero for abstract and native names.
    struct sockaddr_un   local_addr;
    struct sockaddr_un   peer_addr;

    struct unix_sock *peer;
    // Intrusive links: publication/removal never enters the allocator while
    // an endpoint or namespace spin lock is held.
    struct unix_sock *namespace_next, *pending_head, *pending_tail, *pending_next;
    size_t pending_count, backlog;
    socklen_t local_length, peer_length;
    uint64_t open_flags;

    uint8_t *in_buf;
    size_t   in_head, in_tail, in_cap;

    lock_queue *dg_queue;

    spin_t  lock;
    size_t  refcount;
    bool    closed;

    // Connection credentials are immutable snapshots, never borrowed PCBs.
    UnixKernelCredentials credentials, peer_credentials;
    bool peer_credentials_valid;

    uint64_t read_sequence, write_sequence;
    UnixRights *rights_head, *rights_tail;
    size_t rights_batches;
    UnixCredentialBatch *credential_head, *credential_tail;
    size_t credential_batches;
    bool pass_credentials;

    // SOCK_SEQPACKET records own their bytes and ancillary references. Allocate
    // before publication and reclaim after unlocking the endpoint.
    struct UnixPacket *packet_head, *packet_tail;
    size_t packet_count, packet_bytes;
    bool read_shutdown, write_shutdown, peer_write_shutdown;
};

struct UnixPacket
{
    UnixPacket *next;
    UnixRights *rights;
    size_t length;
    UnixKernelCredentials credentials;
    uint8_t bytes[];
};

struct unix_dgram {
    struct sockaddr_un addr;
    size_t             len;
    uint8_t            data[];
};

int  unix_create(int domain, int type, int protocol, void **out_impl);
int  unix_bind(void *impl, const struct sockaddr *addr, socklen_t addrlen);
int  unix_connect(void *impl, const struct sockaddr *addr, socklen_t addrlen);
int  unix_listen(void *impl, int backlog);
int  unix_accept(void *impl, void **out_new, struct sockaddr *addr, socklen_t *addrlen);
int  unix_getsockname(void *impl, struct sockaddr *addr, socklen_t *addrlen);
int  unix_getpeername(void *impl, struct sockaddr *addr, socklen_t *addrlen);
int  unix_getsockopt(void *impl, int level, int optname, void *optval, socklen_t *optlen);
int  unix_setsockopt(void *impl, int level, int optname, const void *optval, socklen_t optlen);
int  unix_shutdown(void *impl, int how);
ssize_t unix_read(void *impl, void *buf, size_t size, uint64_t flags);
ssize_t unix_write(void *impl, const void *buf, size_t size, uint64_t flags);
ssize_t unix_sendto(void *impl, const void *buf, size_t size, uint64_t flags,
                    const struct sockaddr *addr, socklen_t addrlen);
ssize_t unix_recvfrom(void *impl, void *buf, size_t size, uint64_t flags,
                      struct sockaddr *addr, socklen_t *addrlen);
int  unix_poll(void *impl, size_t events);
int  unix_close(void *impl);
int  unix_set_flags(void *impl, uint64_t flags);
int  unix_socketpair(int type, int protocol, int sv[2]);
bool unix_socket_accessible(void *impl);
// The send consumes *rights only when bytes are accepted. The receive returns
// one owned batch reference, including on PEEK; callers release it outside locks.
ssize_t unix_send_rights(void *impl, const void *buffer, size_t bytes, uint64_t flags, UnixRights **rights);
ssize_t unix_receive_rights(void *impl, void *buffer, size_t bytes, uint64_t flags, bool peek, UnixRights **rights,
                            UnixMessageCredentials *credentials = NULL);
// Validate explicitly supplied SCM_CREDENTIALS in the sender's own view.
socket_peercred unix_message_sender_credentials();
// Product/common-kernel helpers deliberately do not extend socket_provider_t.
bool socket_unix_stream(fd_file_handle *file);
bool socket_unix_seqpacket(fd_file_handle *file);
int socket_unix_setsockopt(fd_file_handle *file, int level, int optname, const void *optval, socklen_t optlen);
ssize_t socket_unix_send_rights(fd_file_handle *file, const void *buffer, size_t bytes, uint64_t flags,
                                UnixRights **rights);
ssize_t socket_unix_receive_rights(fd_file_handle *file, void *buffer, size_t bytes, uint64_t flags, bool peek,
                                   UnixRights **rights, UnixMessageCredentials *credentials = NULL);

extern socket_provider_t g_unix_provider;
void init_unix_provider(void);
