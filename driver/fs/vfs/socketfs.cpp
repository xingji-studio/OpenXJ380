#include <user/permissions.h>
#define ALL_IMPLEMENTATION

#include <dlinker.h>
#include <cpu/lock.h>
#include <errno.h>
#include <fs/vfs/vfs.h>
#include <krlibc.h>
#include <ioctl.h>
#include <net/linux_net_scope.h>
#include <net/socket.h>
#include <net/rtnetlink.h>
#include <net/uevent_netlink.h>
#include <net/unixsock.h>
#include <syscall/syscall.h>
#include <syscall/fd_lifetime.h>
#include <syscall/netlink_message.h>
#include <task/fs_context.h>
#include <task/pcb.h>
#include <task/poll.h>

typedef struct socketfs_handle {
    socket_provider_t provider;
    void             *socket;
    socket_setsockopt_fn setsockopt;
} socketfs_handle_t;

static int        socketfs_id      = 0;
static vfs_node_t socketfs_root    = NULL;

static spin_t           g_socket_provider_lock  = SPIN_INIT;
static socket_provider_t g_socket_provider_data = {};
static bool              g_socket_provider_ready = false;
static socket_setsockopt_fn g_socket_provider_setter = NULL;

static socket_setsockopt_fn socketfs_snapshot_setter(const socket_provider_t *provider)
{
    spin_lock(&g_socket_provider_lock);
    // Each socket keeps this extension with the provider that created it.
    socket_setsockopt_fn setter = provider->create == g_socket_provider_data.create &&
                                 provider->close == g_socket_provider_data.close ? g_socket_provider_setter : NULL;
    spin_unlock(&g_socket_provider_lock);
    return setter;
}

static inline bool socketfs_provider_valid(const socket_provider_t *provider)
{
    return provider != NULL && provider->create != NULL && provider->close != NULL &&
           provider->read != NULL && provider->write != NULL && provider->bind != NULL &&
           provider->recvfrom != NULL && provider->sendto != NULL &&
           provider->getsockname != NULL && provider->getpeername != NULL &&
           provider->getsockopt != NULL &&
           provider->connect != NULL && provider->listen != NULL && provider->accept != NULL &&
           provider->shutdown != NULL && provider->poll != NULL && provider->set_flags != NULL &&
           provider->resolve_ipv4 != NULL && provider->resolve_ipv6 != NULL &&
           provider->set_dns_server != NULL &&
           provider->get_dns_server != NULL && provider->set_ipv4_config != NULL &&
           provider->get_netinfo != NULL;
}

static int socketfs_snapshot_provider(socket_provider_t *out_provider)
{
    if (linux_net_scope_current()) return -EACCES;
    if (out_provider == NULL) {
        return -EINVAL;
    }

    spin_lock(&g_socket_provider_lock);
    if (!g_socket_provider_ready || !socketfs_provider_valid(&g_socket_provider_data)) {
        memset(out_provider, 0, sizeof(*out_provider));
        spin_unlock(&g_socket_provider_lock);
        return -ENOSYS;
    }
    *out_provider = g_socket_provider_data;
    spin_unlock(&g_socket_provider_lock);
    return 0;
}

static inline socketfs_handle_t *socketfs_get_handle(vfs_node_t node)
{
    if (node == NULL || node->fsid != socketfs_id || !(node->type & file_socket) || node->handle == NULL) {
        return NULL;
    }
    return (socketfs_handle_t *)node->handle;
}

static bool socketfs_accessible(const socketfs_handle_t *handle)
{
    if (handle->provider.create == unix_create) return unix_socket_accessible(handle->socket);
    // Internet and route sockets still belong to the single global stack.
    return linux_net_scope_current() == 0;
}

int socket_check_scope(vfs_node_t node)
{
    auto *handle = socketfs_get_handle(node);
    return handle && !socketfs_accessible(handle) ? -EACCES : 0;
}

static inline fd_file_handle *socketfs_get_fd_handle(int fd)
{
    tcb_t current = get_current_task();
    if (current == NULL || current->parent_group == NULL || current->parent_group->file_open == NULL) {
        return NULL;
    }
    if (fd < 0) {
        return NULL;
    }
    return (fd_file_handle *)queue_get(current->parent_group->file_open, fd);
}

static inline bool socketfs_is_socket_fd(int fd, fd_file_handle **out_handle)
{
    fd_file_handle *handle = socketfs_get_fd_handle(fd);
    if (out_handle != NULL) {
        *out_handle = handle;
    }
    return handle != NULL && handle->node != NULL && (handle->node->type & file_socket);
}

static inline void socketfs_sync_flags(socketfs_handle_t *handle, uint64_t flags)
{
    if (handle != NULL && handle->provider.set_flags != NULL) {
        handle->provider.set_flags(handle->socket, flags);
    }
}

static inline int socketfs_errno(ssize_t ret)
{
    return ret >= 0 ? 0 : (int)ret;
}

static errno_t socketfs_mount(const char *handle, vfs_node_t node)
{
    if ((uint64_t)handle != NETFS_REGISTER_ID) {
        return VFS_STATUS_FAILED;
    }
    node->fsid   = socketfs_id;
    node->type   = file_dir;
    node->handle = NULL;
    socketfs_root = node;
    return VFS_STATUS_SUCCESS;
}

static void socketfs_open(void *parent, const char *name, vfs_node_t node)
{
    (void)parent;
    (void)name;
    if (node == socketfs_root) {
        node->type = file_dir;
        return;
    }
    node->type = (node->type & file_delete) | file_socket;
    node->size = (uint64_t)-1;
}

static errno_t socketfs_stat(void *file, vfs_node_t node)
{
    (void)file;
    node->type = (node->type & file_delete) | file_socket;
    node->size = (uint64_t)-1;
    node->fsid = socketfs_id;
    return EOK;
}

static size_t socketfs_read_cb(void *file, void *addr, size_t offset, size_t size)
{
    (void)offset;
    socketfs_handle_t *handle = (socketfs_handle_t *)file;
    if (handle == NULL || handle->provider.read == NULL) {
        return VFS_STATUS_FAILED;
    }
    if (!socketfs_accessible(handle)) return VFS_STATUS_FAILED;
    ssize_t ret = handle->provider.read(handle->socket, addr, size, 0);
    return ret < 0 ? VFS_STATUS_FAILED : (size_t)ret;
}

static size_t socketfs_write_cb(void *file, const void *addr, size_t offset, size_t size)
{
    (void)offset;
    socketfs_handle_t *handle = (socketfs_handle_t *)file;
    if (handle == NULL || handle->provider.write == NULL) {
        return VFS_STATUS_FAILED;
    }
    if (!socketfs_accessible(handle)) return VFS_STATUS_FAILED;
    ssize_t ret = handle->provider.write(handle->socket, addr, size, 0);
    return ret < 0 ? VFS_STATUS_FAILED : (size_t)ret;
}

static errno_t socketfs_ioctl(void *file, size_t req, void *arg)
{
    if (req != SIOCGIFNAME && req != SIOCGIFINDEX) return -ENOTTY;
    if (!file) return -EBADF;
    if (!arg) return -EFAULT;
    if (linux_net_scope_current()) return -ENODEV;
    auto *value = static_cast<socket_ifreq_t *>(arg);
    // Use the same indices as NETLINK_ROUTE's link/address/route dumps. These
    // requests receive a kernel buffer copied by sys_ioctl, never a user pointer.
    const char *name     = "lo";
    int32_t     index    = 1;
    bool        loopback = req == SIOCGIFNAME ? value->value.index == 1 :
                                              strncmp(value->name, "lo", sizeof(value->name)) == 0;
    socket_netinfo_t info = {};
    if (!loopback)
    {
        if (socket_get_netinfo(&info) < 0 || !info.stack_ready || !info.ifname[0]) return -ENODEV;
        info.ifname[sizeof(info.ifname) - 1] = '\0';
        if (req == SIOCGIFNAME ? value->value.index != 2 : strncmp(value->name, info.ifname, sizeof(value->name)) != 0)
            return -ENODEV;
        name = info.ifname;
        index = 2;
    }
    if (req == SIOCGIFNAME)
    {
        memset(value->name, 0, sizeof(value->name));
        memcpy(value->name, name, strlen(name));
    }
    else
        value->value.index = index;
    return 0;
}

static errno_t socketfs_poll_cb(void *file, size_t events)
{
    socketfs_handle_t *handle = (socketfs_handle_t *)file;
    if (handle == NULL || handle->provider.poll == NULL) {
        return -EINVAL;
    }
    if (!socketfs_accessible(handle)) return POLLERR;
    return handle->provider.poll(handle->socket, events);
}

static errno_t socketfs_del(void *parent, vfs_node_t node)
{
    (void)parent;
    socketfs_handle_t *handle = socketfs_get_handle(node);
    if (handle != NULL) {
        // Local Unix transports intentionally omit network configuration/DNS
        // callbacks. Retirement needs their close callback, not registration's
        // full Internet-provider validation; otherwise peers never receive EOF.
        if (handle->provider.close != NULL) {
            handle->provider.close(handle->socket);
        }
        free(handle);
        node->handle = NULL;
    }
    return EOK;
}

static int socketfs_dummy()
{
    return -ENOSYS;
}

static struct vfs_callback socketfs_callbacks = {
    .mount    = socketfs_mount,
    .unmount  = (vfs_unmount_t)empty,
    .open     = socketfs_open,
    .close    = (vfs_close_t)empty,
    .read     = socketfs_read_cb,
    .write    = socketfs_write_cb,
    .readlink = (vfs_readlink_t)socketfs_dummy,
    .mkdir    = (vfs_mk_t)empty,
    .mkfile   = (vfs_mk_t)empty,
    .link     = (vfs_mk_t)socketfs_dummy,
    .symlink  = (vfs_mk_t)socketfs_dummy,
    .stat     = socketfs_stat,
    .ioctl    = socketfs_ioctl,
    .dup      = (vfs_dup_t)empty,
    .poll     = socketfs_poll_cb,
    .map      = (vfs_mapfile_t)empty,
    .resize   = (vfs_resize_t)socketfs_dummy,
    .del      = socketfs_del,
    .rename   = (vfs_rename_t)empty,
};

static int socketfs_publish(void *impl, uint64_t flags, const socket_provider_t &provider,
                            socket_setsockopt_fn setter)
{
    // Paths must never convey an open endpoint between processes or scopes.
    // Keep the registered filesystem, but publish its sockets only as FDs.
    vfs_node_t node = vfs_node_alloc(NULL, "anon_socket");
    auto *object = static_cast<socketfs_handle_t *>(calloc(1, sizeof(socketfs_handle_t)));
    auto *handle = static_cast<fd_file_handle *>(calloc(1, sizeof(fd_file_handle)));
    if (!node || !object || !handle)
    {
        if (node) { free(node->name); free(node); }
        free(object);
        free(handle);
        provider.close(impl);
        return -ENOMEM;
    }
    // Sockets are bidirectional open descriptions. libuv's uv_pipe_open
    // derives IPC writability from F_GETFL/O_ACCMODE, not from socket type.
    object->provider = provider;
    object->socket = impl;
    object->setsockopt = setter;
    node->type = file_socket | file_delete;
    node->fsid = socketfs_id;
    node->handle = object;
    node->size = uint64_t(-1);
    node->flags = handle->flags = flags | O_RDWR;
    handle->node = node;
    auto *task = get_current_task();
    int result = fd_install_handle(task ? task->parent_group : NULL, handle, 0, false);
    if (result < 0) fd_retire_handle(handle);
    return result;
}

int socketfs_alloc_fd_with_provider(void *impl, uint64_t flags, const socket_provider_t *provider)
{
    if (!socketfs_root || !impl || !provider || !provider->close)
    {
        if (impl && provider && provider->close) provider->close(impl);
        return -ENOSYS;
    }
    return socketfs_publish(impl, flags, *provider, socketfs_snapshot_setter(provider));
}

bool socket_poll_notifications_supported(vfs_node_t node)
{
    if (!node || node->fsid != socketfs_id) return false;
    socketfs_handle_t *handle = socketfs_get_handle(node);
    if (!handle || handle->provider.poll != unix_poll) return false;
    auto *endpoint = static_cast<unix_sock *>(handle->socket);
    // Datagram queues retain their legacy polling path until all transitions
    // have the same notification/lifetime contract as streams and seqpackets.
    return endpoint && (endpoint->type == SOCK_STREAM || endpoint->type == SOCK_SEQPACKET);
}
bool socket_unix_stream(fd_file_handle *file)
{
    socketfs_handle_t *handle = file ? socketfs_get_handle(file->node) : NULL;
    return handle && handle->provider.create == unix_create &&
           static_cast<unix_sock *>(handle->socket)->type == SOCK_STREAM;
}

bool socket_unix_seqpacket(fd_file_handle *file)
{
    socketfs_handle_t *handle = file ? socketfs_get_handle(file->node) : NULL;
    return handle && handle->provider.create == unix_create &&
           static_cast<unix_sock *>(handle->socket)->type == SOCK_SEQPACKET;
}

ssize_t socket_unix_send_rights(fd_file_handle *file, const void *buffer, size_t bytes, uint64_t flags,
                                UnixRights **rights)
{
    if (!socket_unix_stream(file) && !socket_unix_seqpacket(file)) return -EOPNOTSUPP;
    auto *handle = socketfs_get_handle(file->node);
    if (!socketfs_accessible(handle)) return -EACCES;
    return unix_send_rights(handle->socket, buffer, bytes, flags, rights);
}

ssize_t socket_unix_receive_rights(fd_file_handle *file, void *buffer, size_t bytes, uint64_t flags, bool peek,
                                   UnixRights **rights, UnixMessageCredentials *credentials)
{
    if (!socket_unix_stream(file) && !socket_unix_seqpacket(file)) return -EOPNOTSUPP;
    auto *handle = socketfs_get_handle(file->node);
    if (!socketfs_accessible(handle)) return -EACCES;
    return unix_receive_rights(handle->socket, buffer, bytes, flags, peek, rights, credentials);
}

int socket_provider_register_with_options(const socket_provider_t *provider, socket_setsockopt_fn setter)
{
    if (!socketfs_provider_valid(provider)) {
        return -EINVAL;
    }

    spin_lock(&g_socket_provider_lock);
    g_socket_provider_data  = *provider;
    g_socket_provider_setter = setter;
    g_socket_provider_ready = true;
    spin_unlock(&g_socket_provider_lock);
    return 0;
}
EXPORT_SYMBOL(socket_provider_register_with_options);

int socket_provider_register(const socket_provider_t *provider)
{
    return socket_provider_register_with_options(provider, NULL);
}
EXPORT_SYMBOL(socket_provider_register);

int socketfs_setup(void)
{
    socketfs_id = vfs_regist("socketfs", &socketfs_callbacks, NETFS_REGISTER_ID, 0x534f434b);
    vfs_mkdir("/sock");
    vfs_node_t node = vfs_open("/sock");
    if (node == NULL) {
        return -ENOENT;
    }
    if (vfs_mount((char *)NETFS_REGISTER_ID, node) == VFS_STATUS_FAILED) {
        return -EIO;
    }
    return 0;
}

int socket_open(int domain, int type, int protocol)
{
    if (domain == AF_NETLINK)
    {
        if (protocol == NETLINK_KOBJECT_UEVENT) return uevent_netlink_open(type, protocol);
        return route_netlink_open(type, protocol);
    }
    if (domain == AF_UNIX || domain == AF_LOCAL) {
        init_unix_provider();
        void *impl = NULL;
        int ret = unix_create(domain, type, protocol, &impl);
        if (ret < 0) return ret;
        return socketfs_alloc_fd_with_provider(impl, 0, &g_unix_provider);
    }

    if (domain != AF_INET || linux_net_scope_current()) {
        return -EAFNOSUPPORT;
    }

    socket_provider_t provider = {};
    int               ret      = socketfs_snapshot_provider(&provider);
    if (ret < 0) {
        return ret;
    }

    void *impl = NULL;
    ret = provider.create(domain, type, protocol, &impl);
    if (ret < 0) {
        printk("socketfs: provider create failed domain=%d type=%d protocol=%d ret=%d\n",
               domain, type, protocol, ret);
        return ret;
    }
    return socketfs_alloc_fd_with_provider(impl, 0, &provider);
}

int socket_bind(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
    // Pathname publication can block in VFS. Keep this description alive
    // even if another thread closes and reuses its descriptor number.
    FdOperation descriptor;
    int error = descriptor.acquire(fd);
    if (error) return error;
    if (!addr) return -EINVAL;
    socketfs_handle_t *handle = socketfs_get_handle(descriptor.get()->node);
    if (handle == NULL || handle->provider.bind == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;

    return handle->provider.bind(handle->socket, addr, addrlen);
}

int socket_connect(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
    FdOperation descriptor;
    int error = descriptor.acquire(fd);
    if (error) return error;
    if (!addr) return -EINVAL;
    socketfs_handle_t *handle = socketfs_get_handle(descriptor.get()->node);
    if (handle == NULL || handle->provider.connect == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;

    return handle->provider.connect(handle->socket, addr, addrlen);
}

int socket_getsockname(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
    fd_file_handle *fd_handle = NULL;
    if (!socketfs_is_socket_fd(fd, &fd_handle) || addrlen == NULL) {
        return -EBADF;
    }

    socketfs_handle_t *handle = socketfs_get_handle(fd_handle->node);
    if (handle == NULL || handle->provider.getsockname == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;

    return handle->provider.getsockname(handle->socket, addr, addrlen);
}

int socket_getpeername(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
    fd_file_handle *fd_handle = NULL;
    if (!socketfs_is_socket_fd(fd, &fd_handle) || addrlen == NULL) {
        return -EBADF;
    }

    socketfs_handle_t *handle = socketfs_get_handle(fd_handle->node);
    if (handle == NULL || handle->provider.getpeername == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;

    return handle->provider.getpeername(handle->socket, addr, addrlen);
}

int socket_getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    FdOperation descriptor;
    int error = descriptor.acquire(fd);
    if (error) return error;
    fd_file_handle *file = descriptor.get();
    if (!file || !file->node || !(file->node->type & file_socket)) return -ENOTSOCK;
    if (!optval || !optlen) return -EINVAL;
    socketfs_handle_t *handle = socketfs_get_handle(file->node);
    if (handle == NULL || handle->provider.getsockopt == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;

    return handle->provider.getsockopt(handle->socket, level, optname, optval, optlen);
}

int socket_unix_setsockopt(fd_file_handle *file, int level, int optname, const void *optval, socklen_t optlen)
{
    if (!file || !file->node || !(file->node->type & file_socket)) return -ENOTSOCK;
    socketfs_handle_t *handle = socketfs_get_handle(file->node);
    if (!handle || handle->provider.create != unix_create) return -ENOPROTOOPT;
    if (!socketfs_accessible(handle)) return -EACCES;
    return unix_setsockopt(handle->socket, level, optname, optval, optlen);
}

int socket_setsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen)
{
    FdOperation descriptor;
    int error = descriptor.acquire(fd);
    if (error) return error;
    fd_file_handle *file = descriptor.get();
    if (!file || !file->node || !(file->node->type & file_socket)) return -ENOTSOCK;
    socketfs_handle_t *handle = socketfs_get_handle(file->node);
    if (!handle) return -ENOPROTOOPT;
    if (!socketfs_accessible(handle)) return -EACCES;
    if (handle->provider.create == uevent_netlink_provider.create)
        return uevent_netlink_setsockopt(handle->socket, level, optname, optval, optlen);
    if (handle->provider.create == unix_create)
        return unix_setsockopt(handle->socket, level, optname, optval, optlen);
    if (!handle->setsockopt) return -ENOPROTOOPT;
    return handle->setsockopt(handle->socket, level, optname, optval, optlen);
}

bool socket_is_netlink_fd(int fd)
{
    fd_file_handle *fd_handle = NULL;
    if (!socketfs_is_socket_fd(fd, &fd_handle)) return false;
    socketfs_handle_t *handle = socketfs_get_handle(fd_handle->node);
    return handle && (handle->provider.create == route_netlink_provider.create ||
                      handle->provider.create == uevent_netlink_provider.create);
}

bool socket_netlink_file(fd_file_handle *file)
{
    if (!file || !file->node || file->node->fsid != socketfs_id) return false;
    socketfs_handle_t *handle = socketfs_get_handle(file->node);
    return handle && (handle->provider.create == route_netlink_provider.create ||
                      handle->provider.create == uevent_netlink_provider.create);
}

ssize_t socket_netlink_receive(fd_file_handle *file, void *buffer, size_t size, uint64_t flags,
                               sockaddr_nl *source, bool *credentials)
{
    if (!socket_netlink_file(file)) return -ENOTSOCK;
    socketfs_handle_t *handle = socketfs_get_handle(file->node);
    int passcred = 0;
    socklen_t option_size = sizeof(passcred);
    *credentials = handle->provider.getsockopt(handle->socket, SOL_SOCKET, SO_PASSCRED,
                                               &passcred, &option_size) == 0 && passcred;
    socketfs_sync_flags(handle, file->node->flags);
    socklen_t source_size = sizeof(*source);
    return handle->provider.recvfrom(handle->socket, buffer, size,
                                     flags | (file->node->flags & O_NONBLOCK),
                                     reinterpret_cast<sockaddr *>(source), &source_size);
}

int socket_listen(int fd, int backlog)
{
    fd_file_handle *fd_handle = NULL;
    if (!socketfs_is_socket_fd(fd, &fd_handle)) {
        return -EBADF;
    }

    socketfs_handle_t *handle = socketfs_get_handle(fd_handle->node);
    if (handle == NULL || handle->provider.listen == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;

    return handle->provider.listen(handle->socket, backlog);
}

int socket_accept(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
    fd_file_handle *fd_handle = NULL;
    if (!socketfs_is_socket_fd(fd, &fd_handle)) {
        return -EBADF;
    }

    socketfs_handle_t *handle = socketfs_get_handle(fd_handle->node);
    if (handle == NULL || handle->provider.accept == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;

    void *new_socket = NULL;
    int   ret        = handle->provider.accept(handle->socket, &new_socket, addr, addrlen);
    if (ret < 0) {
        return ret;
    }

    return socketfs_publish(new_socket, fd_handle->node->flags, handle->provider, handle->setsockopt);
}

int socket_accept4(int fd, struct sockaddr *addr, socklen_t *addrlen, int flags)
{
    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    FdOperation listener;
    int error = listener.acquire(fd);
    if (error) return error;
    fd_file_handle *source = listener.get();
    if (!source || !(source->node->type & file_socket)) return -ENOTSOCK;
    socketfs_handle_t *provider_handle = socketfs_get_handle(source->node);
    if (!provider_handle || !provider_handle->provider.accept) return -EBADF;
    if (!socketfs_accessible(provider_handle)) return -EACCES;
    const socket_provider_t &provider = provider_handle->provider;
    void *socket = NULL;
    error = provider.accept(provider_handle->socket, &socket, addr, addrlen);
    if (error < 0) return error;

    uint64_t open_flags = O_RDWR;
    if (flags & SOCK_NONBLOCK) open_flags |= O_NONBLOCK;
    if (flags & SOCK_CLOEXEC) open_flags |= O_CLOEXEC;
    if (provider.set_flags && (error = provider.set_flags(socket, open_flags)) < 0)
    {
        provider.close(socket);
        return error;
    }
    // Set flags before publication so another thread's exec sees CLOEXEC at once.
    return socketfs_publish(socket, open_flags, provider, provider_handle->setsockopt);
}

int socket_shutdown(int fd, int how)
{
    FdOperation operation;
    int error = operation.acquire(fd);
    if (error) return error;
    fd_file_handle *fd_handle = operation.get();
    if (!fd_handle || !fd_handle->node || !(fd_handle->node->type & file_socket)) return -EBADF;
    if (task_fs_is_restricted(get_current_task()) && !socket_unix_stream(fd_handle) && !socket_unix_seqpacket(fd_handle))
        return -EPERM;

    socketfs_handle_t *handle = socketfs_get_handle(fd_handle->node);
    if (handle == NULL || handle->provider.shutdown == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;

    return handle->provider.shutdown(handle->socket, how);
}

ssize_t socket_read(vfs_node_t node, void *buffer, size_t size)
{
    socketfs_handle_t *handle = socketfs_get_handle(node);
    if (handle == NULL || buffer == NULL || handle->provider.read == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;
    socketfs_sync_flags(handle, node->flags);
    return handle->provider.read(handle->socket, buffer, size, node->flags);
}

ssize_t socket_write(vfs_node_t node, const void *buffer, size_t size)
{
    socketfs_handle_t *handle = socketfs_get_handle(node);
    if (handle == NULL || buffer == NULL || handle->provider.write == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;
    socketfs_sync_flags(handle, node->flags);
    return handle->provider.write(handle->socket, buffer, size, node->flags);
}

static uint64_t socketfs_message_flags(const socketfs_handle_t *handle, uint64_t status, uint64_t flags)
{
    if (handle->provider.create == unix_create) return status | flags;
    // Linux MSG_PEEK shares bit 1 with O_RDWR. Netlink interprets Linux flags
    // directly, while the Internet provider uses the lwIP flag definitions.
    status &= O_NONBLOCK;
    if (handle->provider.create == route_netlink_provider.create ||
        handle->provider.create == uevent_netlink_provider.create)
        return status | flags;
    constexpr uint64_t linux_peek = 0x02, linux_dontwait = 0x40;
    if (flags & linux_peek) status |= MSG_PEEK;
    if (flags & linux_dontwait) status |= O_NONBLOCK;
    return status;
}

ssize_t socket_recvfrom(int fd, void *buffer, size_t size, uint64_t flags, struct sockaddr *addr, socklen_t *addrlen)
{
    fd_file_handle *fd_handle = NULL;
    if (!socketfs_is_socket_fd(fd, &fd_handle)) {
        return -EBADF;
    }

    socketfs_handle_t *handle = socketfs_get_handle(fd_handle->node);
    if (handle == NULL || buffer == NULL || handle->provider.recvfrom == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;
    uint64_t status = fd_handle->node->flags;
    // MSG_DONTWAIT applies only to this call, including on a duplicated fd.
    socketfs_sync_flags(handle, status);
    return handle->provider.recvfrom(handle->socket, buffer, size, socketfs_message_flags(handle, status, flags),
                                     addr, addrlen);
}

ssize_t socket_sendto(int fd, const void *buffer, size_t size, uint64_t flags,
                      const struct sockaddr *addr, socklen_t addrlen)
{
    fd_file_handle *fd_handle = NULL;
    if (!socketfs_is_socket_fd(fd, &fd_handle)) {
        return -EBADF;
    }

    socketfs_handle_t *handle = socketfs_get_handle(fd_handle->node);
    if (handle == NULL || buffer == NULL || handle->provider.sendto == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;
    uint64_t status = fd_handle->node->flags;
    socketfs_sync_flags(handle, status);
    return handle->provider.sendto(handle->socket, buffer, size, socketfs_message_flags(handle, status, flags),
                                   addr, addrlen);
}

int socket_apply_flags(vfs_node_t node, uint64_t flags)
{
    socketfs_handle_t *handle = socketfs_get_handle(node);
    if (handle == NULL || handle->provider.set_flags == NULL) {
        return -EBADF;
    }
    if (!socketfs_accessible(handle)) return -EACCES;
    node->flags = flags;
    return handle->provider.set_flags(handle->socket, flags);
}

int socket_resolve_ipv4(const char *hostname, uint32_t *out_addr)
{
    socket_provider_t provider = {};
    int               ret      = socketfs_snapshot_provider(&provider);
    if (ret < 0) {
        return ret;
    }
    if (hostname == NULL || out_addr == NULL) {
        return -EINVAL;
    }
    return provider.resolve_ipv4(hostname, out_addr);
}

int socket_resolve_ipv6(const char *hostname, uint8_t out_addr[16])
{
    socket_provider_t provider = {};
    int               ret      = socketfs_snapshot_provider(&provider);
    if (ret < 0) {
        return ret;
    }
    if (hostname == NULL || out_addr == NULL) {
        return -EINVAL;
    }
    return provider.resolve_ipv6(hostname, out_addr);
}

int socket_set_dns_server(uint32_t addr)
{
    if (!permissions_have(XPERM_CS)) return -EACCES;
    socket_provider_t provider = {};
    int               ret      = socketfs_snapshot_provider(&provider);
    if (ret < 0) {
        return ret;
    }
    return provider.set_dns_server(addr);
}

int socket_get_dns_server(uint32_t *out_addr)
{
    socket_provider_t provider = {};
    int               ret      = socketfs_snapshot_provider(&provider);
    if (ret < 0) {
        return ret;
    }
    if (out_addr == NULL) {
        return -EINVAL;
    }
    return provider.get_dns_server(out_addr);
}

int socket_set_ipv4_config(const socket_ipv4_config_t *config)
{
    if (!permissions_have(XPERM_CS)) return -EACCES;
    socket_provider_t provider = {};
    int               ret      = socketfs_snapshot_provider(&provider);
    if (ret < 0) {
        return ret;
    }
    if (config == NULL) {
        return -EINVAL;
    }
    return provider.set_ipv4_config(config);
}

int socket_get_netinfo(socket_netinfo_t *out_info)
{
    socket_provider_t provider = {};
    int               ret      = socketfs_snapshot_provider(&provider);
    if (ret < 0) {
        return ret;
    }
    if (out_info == NULL) {
        return -EINVAL;
    }
    return provider.get_netinfo(out_info);
}
