#include <user/permissions.h>
#include <user/linux_credentials.h>
#include <user/linux_id_map_input.h>
#include <user/linux_user_namespace.h>
#include <user/linux_trace.h>
#include <input_method.h>
#include <syscall/syscall.h>
#include <syscall/fd_lifetime.h>
#include <syscall/linux_sandbox_dispatch.h>
#include <syscall/unix_message.h>
#include <syscall/netlink_message.h>
#include <syscall/seccomp.h>
#include <procfs.h>
#include <proto.hpp>
#include <fs/vfs/vfs.h>
#include <fs/vfs/memfile.h>
#include <graphics/render_file.h>
#include <fs/vfs/tmpfs.h>
#include <fs/fatfs/fatfs.h>
#include <fs/ext4/ext4.h>
#include <fs/iso9660/iso9660.h>
#include <ioctl.h>
#include <linux_termios2.h>
#include <cpu/fsgsbase.h>
#include <task/poll.h>
#include <task/eventfd.h>
#include <task/timerfd.h>
#include <task/exit_status.h>
#include <task/pidfd.h>
#include <task/fs_context.h>
#include <task/linux_task_identity.h>
#include <mm/lazyalloc.h>
#include <mm/frame.h>
#include <mm/buddy.h>
#include <mm/shared_frame.h>
#include <mm/uaccess.h>
#include <mm/hhdm.h>
#include "../build_settings.h"
#include <net/linux_net_scope.h>
#include <net/socket.h>
#include <net/unixsock.h>
#include <pipe.h>
#include <pty.h>
#include <rtc.h>
#include <tty.h>
#include <task/ipc.h>
#include <task/futex.h>
#include <task/termination.h>
#include <task/scheduler.h>
#include <task/eventfd.h>
#include <task/inotify.h>
#include <smp/smp.h>
#include <mutex.h>
#include <math.hpp>
#include <user/user.h>
#include <rng.h>

extern lock_queue *pcb_group_queue;

static constexpr size_t USER_IO_BOUNCE_BYTES = 0x10000UL;
static constexpr size_t USER_PATH_MAX        = 4096UL;
static constexpr size_t USER_IOV_MAX         = 1024UL;
static constexpr size_t USER_POLL_MAX        = FD_SETSIZE;

static void epoll_close_node(vfs_node_t node);

static bool linux_desktop_sandbox_trace(tcb_t task)
{
    return task && task->parent_group && task->parent_group->linux_abi &&
        (!strcmp(task->parent_group->name, "ChatGPT") ||
         !strcmp(task->parent_group->name, "browser_crashpad_handler") ||
         !strcmp(task->parent_group->name, "sh") ||
         !strcmp(task->parent_group->name, "readlink") ||
         !strcmp(task->parent_group->name, "dirname"));
}

static uint64_t linux_desktop_sandbox_clone(uint64_t flags, uint64_t stack, int *parent_tid, int *child_tid,
                                            uint64_t tls, X64_REGS *registers)
{
    uint64_t result = thread_clone(registers, flags, stack, parent_tid, child_tid, tls);
    tcb_t task = get_current_task();
    if (linux_desktop_sandbox_trace(task) && (flags & 0x70000000ULL))
    {
        const LinuxAbiIds ids = linux_task_abi_ids(*task->parent_group, task->linux_credential);
        try_write_serial_fmt("[codex-sandbox] clone pid=%llu flags=%llx uid=%u gid=%u restricted=%u result=%lld\n",
                             (unsigned long long)task->parent_group->pid,
                             (unsigned long long)flags,
                             ids.uid.effective, ids.gid.effective,
                             task_fs_is_restricted(task) ? 1U : 0U,
                             (long long)result);
    }
    return result;
}

bool linux_scoped_fs_syscall_allowed(uint64_t number)
{
    // Only admit syscalls that use the retained root, or use no filesystem
    // name. In particular, neither the legacy path mutators nor native entry
    // points (including alternate exec paths) may run under a restricted root.
    switch (number)
    {
    case SYS_OPEN: case SYS_OPENAT:
    case SYS_STAT: case SYS_LSTAT: case SYS_NEWFSTATAT: case SYS_STATX:
    case SYS_READLINK: case SYS_READLINKAT:
    case SYS_CHROOT: case SYS_CHDIR: case SYS_FCHDIR: case SYS_GETCWD:
    case SYS_GETDENTS: case SYS_GETDENTS64:
    case SYS_READ: case SYS_PREAD64: case SYS_READV:
    case SYS_WRITE: case SYS_PWRITE64: case SYS_WRITEV:
    case SYS_CLOSE: case SYS_CLOSE_RANGE: case SYS_LSEEK: case SYS_FCNTL:
    case SYS_DUP: case SYS_DUP2: case SYS_DUP3:
    case SYS_FSTAT: case SYS_FSTATFS: case SYS_FSYNC: case SYS_FDATASYNC:
    case SYS_GETPID: case SYS_GETTID: case SYS_GETPPID: case SYS_KILL: case SYS_UNAME:
    case SYS_GETUID: case SYS_GETEUID: case SYS_GETGID: case SYS_GETEGID: case SYS_UMASK:
    case SYS_GETRESUID: case SYS_GETRESGID: case SYS_CAPGET: case SYS_CAPSET:
    case SYS_GETPRIORITY: case SYS_SETPRIORITY:
    case SYS_SCHED_GETPARAM: case SYS_SCHED_GETSCHEDULER: case SYS_SCHED_SETAFFINITY: case SYS_SCHED_GETAFFINITY:
    case SYS_MLOCK: case SYS_MUNLOCK:
    case SYS_PRLIMIT64:
    case SYS_GETTIMEOFDAY: case SYS_CLOCK_GETTIME: case SYS_CLOCK_GETRES:
    case SYS_NANOSLEEP: case SYS_CLOCK_NANOSLEEP:
    case SYS_GETITIMER: case SYS_ALARM: case SYS_SETITIMER:
    case SYS_RT_SIGACTION: case SYS_RT_SIGPROCMASK: case SYS_RT_SIGRETURN: case SYS_RT_SIGTIMEDWAIT:
    case SYS_RT_TGSIGQUEUEINFO: case SYS_SIGALTSTACK:
    case SYS_PRCTL: case SYS_ARCH_PRCTL: case SYS_SECCOMP:
    case SYS_MMAP: case SYS_MPROTECT: case SYS_MUNMAP: case SYS_BRK:
    case SYS_MREMAP: case SYS_MINCORE: case SYS_MADVISE:
    case SYS_FUTEX: case SYS_SCHED_YIELD: case SYS_GETRANDOM:
    case SYS_SET_TID_ADDRESS: case SYS_SET_ROBUST_LIST: case SYS_RSEQ:
    case SYS_SOCKETPAIR: case SYS_SENDMSG: case SYS_RECVMSG: case SYS_SENDTO: case SYS_RECVFROM: case SYS_SHUTDOWN:
    case SYS_PIPE: case SYS_PIPE2: case SYS_EVENTFD: case SYS_EVENTFD2:
    case SYS_SELECT: case SYS_PSELECT6: case SYS_POLL: case SYS_PPOLL:
    case SYS_EPOLL_CREATE: case SYS_EPOLL_CREATE1: case SYS_EPOLL_CTL: case SYS_EPOLL_WAIT: case SYS_EPOLL_PWAIT:
    case SYS_FORK: case SYS_VFORK: case SYS_CLONE: case SYS_CLONE3:
    case SYS_TGKILL: case SYS_WAIT4: case SYS_WAITID: case SYS_EXIT: case SYS_EXIT_GROUP:
        return true;
    default:
        return false;
    }
}

bool linux_syscall_in_namespace(const thread_control_block *task)
{
    return task && (linux_credential_user_namespace(task->linux_credential) ||
                    linux_process_scope(task->parent_group) || linux_process_net_scope(task->parent_group));
}

bool linux_sandbox_blocks_syscall(thread_control_block *task, uint64_t number, X64_REGS *regs)
{
    if (task && task->parent_group && task->linux_seccomp)
    {
        const linux_seccomp_data data = {
            static_cast<int32_t>(number),
            0xc000003eU, // AUDIT_ARCH_X86_64
            regs->rip,
            {regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9},
        };
        LinuxSeccompDecision decision = seccomp_chain_evaluate(task->linux_seccomp, &data);
        if (decision.action == LINUX_SECCOMP_ERRNO)
        {
            regs->rax = static_cast<uint64_t>(-static_cast<int64_t>(decision.data));
            return true;
        }
        if (decision.action == LINUX_SECCOMP_TRAP)
        {
            // Preserve the original syscall registers in the synchronous frame.
            if (!signal_deliver_seccomp_trap(regs, data, decision.data))
                kill_proc(task->parent_group, process_signal_exit(SIGSYS), true);
            return true;
        }
        if (decision.action == LINUX_SECCOMP_KILL_PROCESS || decision.action == LINUX_SECCOMP_KILL_THREAD)
        {
            // Until per-thread termination is supported here, both kill
            // actions terminate the process and suppress the syscall.
            kill_proc_deferred(task->parent_group, process_signal_exit(SIGSYS));
            regs->rax = static_cast<uint64_t>(-EPERM);
            return true;
        }
    }
    if (task_fs_is_restricted(task) && !linux_scoped_fs_syscall_allowed(number))
    {
        regs->rax = static_cast<uint64_t>(-EPERM);
        return true;
    }
    return false;
}

static bool checked_add_size(size_t a, size_t b, size_t *out)
{
    if (out == NULL) return false;
    if (a > (size_t)-1 - b) return false;
    *out = a + b;
    return true;
}

static bool checked_mul_size(size_t a, size_t b, size_t *out)
{
    if (out == NULL) return false;
    if (a != 0 && b > (size_t)-1 / a) return false;
    *out = a * b;
    return true;
}

static bool align_up_u64(uint64_t value, uint64_t align, uint64_t *out)
{
    if (out == NULL || align == 0) return false;
    uint64_t addend = align - 1;
    if (value > UINT64_MAX - addend) return false;
    *out = (value + addend) & ~(align - 1);
    return true;
}

static bool add_u64_i64(uint64_t base, int64_t offset, uint64_t *out)
{
    if (out == NULL) return false;
    if (offset >= 0)
    {
        uint64_t addend = (uint64_t)offset;
        if (base > UINT64_MAX - addend) return false;
        *out = base + addend;
        return true;
    }

    uint64_t subtrahend = (uint64_t)(-(offset + 1)) + 1;
    if (base < subtrahend) return false;
    *out = base - subtrahend;
    return true;
}

static bool trace_xbps_wait_task()
{
    tcb_t task = get_current_task();
    if (task == NULL || task->parent_group == NULL || !task->parent_group->linux_abi) return false;
    return strstr(task->name, "xbps") != NULL || strstr(task->parent_group->name, "xbps") != NULL;
}

static size_t bounded_strlen(const char *str, size_t max_len)
{
    if (str == NULL) return 0;
    size_t len = 0;
    while (len < max_len && str[len] != '\0')
        len++;
    return len;
}

static bool user_bitmap_bytes(uint64_t nfds, size_t *out)
{
    if (out == NULL) return false;
    if (nfds > FD_SETSIZE) return false;
    *out = ((size_t)nfds + 7) / 8;
    return true;
}

static bool process_has_other_live_thread(pcb_t process, tcb_t exiting_thread)
{
    if (process == NULL || process->thread_queue == NULL) return false;

    bool has_live_thread = false;
    spin_lock(&process->thread_queue->lock);
    queue_foreach(process->thread_queue, node)
    {
        tcb_t thread = (tcb_t)node->data;
        if (thread == NULL || thread == exiting_thread) continue;
        if (thread->status == DEATH || thread->status == OUT) continue;
        if (strcmp(thread->name, "Window Message Thread") == 0) continue;

        has_live_thread = true;
        break;
    }
    spin_unlock(&process->thread_queue->lock);
    return has_live_thread;
}

static uint8_t dirent_type_from_node(vfs_node_t node)
{
    if (node->type & file_symlink) return DT_LNK;
    if (node->type & file_none) return DT_REG;
    if (node->type & file_block) return DT_BLK;
    if (node->type & file_stream) return DT_CHR;
    if (node->type & file_socket) return DT_SOCK;
    if (node->type & file_dir) return DT_DIR;
    return DT_UNKNOWN;
}

static page_directory_t *current_user_pagedir()
{
    tcb_t task = get_current_task();
    if (task == NULL || task->parent_group == NULL) return NULL;
    return task->parent_group->pagedir;
}

static int copy_string_from_user(char **out, const char *src, size_t max_len)
{
    if (out == NULL) return -EINVAL;
    *out = NULL;
    if (src == NULL || max_len == 0) return -EINVAL;

    page_directory_t *pagedir = current_user_pagedir();
    if (pagedir == NULL) return -EFAULT;

    char *tmp = (char *)malloc(max_len);
    if (tmp == NULL) return -ENOMEM;

    for (size_t i = 0; i < max_len; i++)
    {
        char c = 0;
        if (!copy_from_user_pagedir(pagedir, &c, src + i, sizeof(c)))
        {
            free(tmp);
            return -EFAULT;
        }
        tmp[i] = c;
        if (c == '\0')
        {
            *out = tmp;
            return 0;
        }
    }

    free(tmp);
    return -ENAMETOOLONG;
}

static uint64_t fill_stat_from_node(vfs_node_t node, struct stat *out)
{
    if (!vfs_check_access(node, NULL, IME_FILE_STAT)) return SYSCALL_FAULT_(vfs_last_error());
    if (node == NULL || out == NULL) return SYSCALL_FAULT_(EINVAL);
    if (ext4fs_owns_node(node))
    {
        int error = ext4fs_stat(node, out);
        return error < 0 ? SYSCALL_FAULT_(-error) : 0;
    }
    if (iso9660fs_owns_node(node))
    {
        int error = iso9660fs_stat(node, out);
        return error < 0 ? SYSCALL_FAULT_(-error) : 0;
    }
    memset(out, 0, sizeof(*out));
    uint64_t ctime_ns = node->createtime;
    uint64_t mtime_ns = node->writetime;
    uint64_t atime_ns = node->readtime;
    if (ctime_ns == 0) ctime_ns = mtime_ns;
    if (mtime_ns == 0) mtime_ns = ctime_ns;
    if (atime_ns == 0) atime_ns = mtime_ns;
    if (ctime_ns == 0 || mtime_ns == 0 || atime_ns == 0)
    {
        uint64_t now = realtime_ns();
        if (ctime_ns == 0) ctime_ns = now;
        if (mtime_ns == 0) mtime_ns = now;
        if (atime_ns == 0) atime_ns = now;
    }
    out->st_gid     = (int)node->group;
    out->st_uid     = (int)node->owner;
    out->st_ino     = node->inode;
    out->st_size    = node->size == (uint64_t)-1 ? 0 : (long long int)node->size;
    out->st_mode    = node->mode | ((node->type & file_symlink)  ? S_IFLNK
                                   : (node->type & file_dir)    ? S_IFDIR
                                   : (node->type & file_block)  ? S_IFBLK
                                   : (node->type & file_socket) ? S_IFSOCK
                                   : (node->type & file_pipe)   ? S_IFIFO
                                   : (node->type & file_none)   ? S_IFREG
                                   : (node->type & (file_stream | file_ptmx | file_pts)) ? S_IFCHR
                                                                : S_IFREG);
    out->st_nlink   = 1;
    uint64_t links = 1;
    int link_error = procfs_stat_link_count(node, &links);
    if (link_error) return uint64_t(link_error);
    out->st_nlink = links;
    out->st_dev     = (long)node->dev;
    out->st_rdev    = (long)node->rdev;
    out->st_blksize = PAGE_SIZE;
    out->st_blocks  = (node->size == (uint64_t)-1) ? 0 : (node->size + PAGE_SIZE - 1) / PAGE_SIZE;
    out->st_atim = (struct timespec){.tv_sec = atime_ns / 1000000000ULL, .tv_nsec = atime_ns % 1000000000ULL};
    out->st_mtim = (struct timespec){.tv_sec = mtime_ns / 1000000000ULL, .tv_nsec = mtime_ns % 1000000000ULL};
    out->st_ctim = (struct timespec){.tv_sec = ctime_ns / 1000000000ULL, .tv_nsec = ctime_ns % 1000000000ULL};
    return 0;
}

static uint32_t current_uid()
{
    return user_uid(task_effective_user());
}

static uint32_t current_gid()
{
    return user_gid(task_effective_user());
}

static void stamp_node_owner(vfs_node_t node)
{
    if (node == NULL) return;
    node->owner = current_uid();
    node->group = current_gid();
}

static uint64_t stat_kernel_path(const char *path, struct stat *out)
{
    if (path == NULL || out == NULL) return SYSCALL_FAULT_(EINVAL);
    vfs_node_t node = vfs_open_no_follow(path);
    if (node == NULL) return SYSCALL_FAULT_(ENOENT);
    FdOperation descriptor;
    int followed = procfs_acquire_fd_link(node, descriptor);
    if (followed)
    {
        uint64_t ret = followed < 0 ? uint64_t(followed) : fill_stat_from_node(descriptor.get()->node, out);
        vfs_close(node);
        return ret;
    }
    if (node->type & file_symlink)
    {
        vfs_close(node);
        node = vfs_open(path);
        if (node == NULL) return SYSCALL_FAULT_(ENOENT);
    }
    uint64_t ret = fill_stat_from_node(node, out);
    vfs_close(node);
    return ret;
}

static uint64_t lstat_kernel_path(const char *path, struct stat *out)
{
    if (path == NULL || out == NULL) return SYSCALL_FAULT_(EINVAL);
    vfs_node_t node = vfs_open_no_follow(path);
    if (node == NULL) return SYSCALL_FAULT_(ENOENT);
    uint64_t ret = fill_stat_from_node(node, out);
    vfs_close(node);
    return ret;
}

static bool uses_path_descriptor(int dirfd, const char *path)
{
    return dirfd != AT_FDCWD && *path && *path != '/';
}

static int scoped_base_at(const FsPathSnapshot &paths, int dirfd, const char *path,
                          FdOperation &descriptor, vfs_node_t &base)
{
    base = paths.cwd();
    if (uses_path_descriptor(dirfd, path))
    {
        int error = descriptor.acquire(dirfd);
        if (error) return error;
        fd_file_handle *handle = descriptor.get();
        if (!handle || !handle->node) return -EBADF;
        base = handle->node;
    }
    return 0;
}

static vfs_node_t open_scoped_at(const FsPathSnapshot &paths, int dirfd, const char *path, bool follow)
{
    FdOperation descriptor;
    vfs_node_t base;
    int error = scoped_base_at(paths, dirfd, path, descriptor, base);
    if (error)
    {
        permissions_set_file_error(-error);
        return nullptr;
    }
    return vfs_open_scoped(paths.root(), base, path, follow);
}

static bool exact_directory_path(const char *path, const char *name)
{
    size_t length = strlen(name);
    return !strncmp(path, name, length) && (!path[length] || (path[length] == '/' && !path[length + 1]));
}

static uint64_t stat_path_at(int dirfd, char *path, bool follow, struct stat *out)
{
    tcb_t task = get_current_task();
    if (task_fs_is_restricted(task))
    {
        FsPathSnapshot paths;
        int error = paths.acquire(task);
        if (error) return SYSCALL_FAULT_(-error);
        const char *name = path && *path ? path : ".";
        FdOperation descriptor;
        vfs_node_t base;
        error = scoped_base_at(paths, dirfd, name, descriptor, base);
        if (error) return SYSCALL_FAULT_(-error);

        vfs_node_t node = nullptr;
        if (follow && uses_path_descriptor(dirfd, name))
        {
            if (exact_directory_path(name, "self/task"))
            {
                int found = procfs_retain_self_directory(base, ProcfsSelfDirectory::Threads, node);
                if (found < 0) return SYSCALL_FAULT_(-found);
            }
            else
            {
                // Follow only a terminal decimal FD for the calling
                // process. A metadata pin cannot turn it into a VFS base.
                FdOperation target;
                int followed = procfs_acquire_self_descriptor(base, name, target);
                if (followed < 0) return SYSCALL_FAULT_(-followed);
                if (followed) return fill_stat_from_node(target.get()->node, out);
            }
        }
        if (!node) node = vfs_open_scoped(paths.root(), base, name, follow);
        if (!node) return SYSCALL_FAULT_(vfs_last_error());
        uint64_t result = fill_stat_from_node(node, out);
        vfs_close(node);
        return result;
    }
    char empty[] = "";
    char *resolved = at_resolve_pathname(dirfd, path ? path : empty);
    if (!resolved) return SYSCALL_FAULT_(vfs_last_error());
    uint64_t result = follow ? stat_kernel_path(resolved, out) : lstat_kernel_path(resolved, out);
    free(resolved);
    return result;
}

static bool busybox_debug_current_linux_abi()
{
    if (!CONFIG_TRACE_LINUX_ABI) return false;
    tcb_t task = get_current_task();
    return task != NULL && task->parent_group != NULL && task->parent_group->linux_abi;
}

static uint64_t copy_stat_to_user(struct stat *user_stat, const struct stat *kstat)
{
    if (user_stat == NULL || kstat == NULL) return SYSCALL_FAULT_(EINVAL);
    page_directory_t *pagedir = current_user_pagedir();
    if (!copy_to_user_pagedir(pagedir, user_stat, kstat, sizeof(*kstat))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

static uint64_t statfs_kernel_node(vfs_node_t node, struct statfs *buf)
{
    if (node == NULL || buf == NULL) return SYSCALL_FAULT_(EINVAL);
    if (!vfs_check_access(node, NULL, IME_FILE_STAT)) return SYSCALL_FAULT_(vfs_last_error());
    vfs_filesystem_t filesystem = get_filesystem_node(node);
    if (filesystem == NULL) return SYSCALL_FAULT_(EINVAL);

    static constexpr uint64_t kDefaultFsBlockSize = PAGE_SIZE;
    static constexpr uint64_t kDefaultFsBlocks    = (128ULL * 1024ULL * 1024ULL) / kDefaultFsBlockSize;
    static constexpr uint64_t kDefaultFsBavail    = (96ULL * 1024ULL * 1024ULL) / kDefaultFsBlockSize;

    struct statfs kbuf;
    memset(&kbuf, 0, sizeof(kbuf));
    kbuf.f_type    = filesystem->magic;
    kbuf.f_bsize   = node->blksz != 0 ? node->blksz : kDefaultFsBlockSize;
    kbuf.f_frsize  = kbuf.f_bsize;
    kbuf.f_blocks  = kDefaultFsBlocks;
    kbuf.f_bfree   = kDefaultFsBavail;
    kbuf.f_bavail  = kDefaultFsBavail;
    kbuf.f_files   = 1024 * 1024;
    kbuf.f_ffree   = 1024 * 1024;
    kbuf.f_namelen = 255;

    if (strcmp(filesystem->name, "fatfs") == 0)
    {
        struct statfs fatfs_buf;
        if (fatfs_statfs(node, &fatfs_buf) == EOK) kbuf = fatfs_buf;
    }

    if (ext4fs_owns_node(node))
    {
        int error = ext4fs_statfs(node, &kbuf);
        if (error < 0) return SYSCALL_FAULT_(-error);
    }

    if (iso9660fs_owns_node(node))
    {
        int error = iso9660fs_statfs(node, &kbuf);
        if (error < 0) return SYSCALL_FAULT_(-error);
    }

    if (!copy_to_user_pagedir(current_user_pagedir(), buf, &kbuf, sizeof(kbuf))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

static int resolve_user_path_at(int dirfd, char *pathname, char **resolved)
{
    if (resolved == NULL) return -EINVAL;
    *resolved = NULL;

    char *kpath = NULL;
    int ret = copy_string_from_user(&kpath, pathname, USER_PATH_MAX);
    if (ret < 0) return ret;

    char *path = at_resolve_pathname(dirfd, kpath);
    free(kpath);
    if (path == NULL) return -ENOENT;

    *resolved = path;
    return 0;
}

static uint8_t *allocate_user_io_bounce(fd_file_handle *handle, size_t size, bool socket_mode, size_t &bounce_bytes,
                                        bool writing = false)
{
    bounce_bytes = MIN(size, USER_IO_BOUNCE_BYTES);
    // A 384 KiB write holds two 192 KiB ext4 transactions and three
    // 128 KiB user copies. Keep packet, pipe and device sizes unchanged.
    if (!socket_mode && size > USER_IO_BOUNCE_BYTES && (handle->node->type & file_none) &&
        ext4fs_owns_node(handle->node))
        bounce_bytes = MIN(size, (writing ? 6 : 2) * USER_IO_BOUNCE_BYTES);
    uint8_t *bounce = (uint8_t *)malloc(bounce_bytes);
    if (!bounce && bounce_bytes > 2 * USER_IO_BOUNCE_BYTES)
    {
        bounce_bytes = 2 * USER_IO_BOUNCE_BYTES;
        bounce = (uint8_t *)malloc(bounce_bytes);
    }
    if (!bounce && bounce_bytes > USER_IO_BOUNCE_BYTES)
    {
        bounce_bytes = USER_IO_BOUNCE_BYTES;
        bounce = (uint8_t *)malloc(bounce_bytes);
    }
    return bounce;
}

static int64_t write_from_user_buffer(fd_file_handle *handle, const uint8_t *buffer, size_t size, bool socket_mode,
                                      size_t explicit_offset = 0, bool positioned = false)
{
    if (handle == NULL) return -EBADF;
    if (eventfd_is_node(handle->node)) return eventfd_write_user(handle, buffer, size);
    if (inotify_is_node(handle->node)) return -EBADF;
    if (socket_mode && socket_unix_seqpacket(handle)) return unix_packet_send_buffer_user(handle, buffer, size, 0);
    if (size == 0) return 0;
    if (buffer == NULL) return -EFAULT;

    pcb_t process = get_current_task()->parent_group;
    size_t bounce_bytes;
    uint8_t *bounce = allocate_user_io_bounce(handle, size, socket_mode, bounce_bytes, true);
    if (bounce == NULL) return -ENOMEM;

    size_t total = 0;
    while (total < size)
    {
        size_t requested = MIN(size - total, bounce_bytes);
        size_t chunk = 0;
        // Preserve the completed prefix at the old user-copy fault boundary.
        while (chunk < requested)
        {
            size_t part = MIN(requested - chunk, 2 * USER_IO_BOUNCE_BYTES);
            if (!copy_from_user_pagedir(process->pagedir, bounce + chunk, buffer + total + chunk, part)) break;
            chunk += part;
        }
        if (!chunk)
        {
            free(bounce);
            return total > 0 ? (int64_t)total : -EFAULT;
        }

        if (socket_mode)
        {
            ssize_t wrote = socket_write(handle->node, bounce, chunk);
            if (wrote < 0)
            {
                free(bounce);
                return total > 0 ? (int64_t)total : wrote;
            }
            total += (size_t)wrote;
            if ((size_t)wrote < chunk) break;
            continue;
        }

        size_t write_offset = (handle->node->type & file_pipe) ? 0 :
            (__atomic_load_n(&handle->flags, __ATOMIC_ACQUIRE) & O_APPEND) ? handle->node->size :
            positioned ? explicit_offset + total : handle->offset;
        size_t wrote        = vfs_write(handle->node, bounce, write_offset, chunk);
        if ((handle->node->type & file_pipe) && wrote == (size_t)-EPIPE)
        {
            free(bounce);
            signal_send_process(process, SIGPIPE);
            return total > 0 ? (int64_t)total : -EPIPE;
        }
        if ((ssize_t)wrote < 0)
        {
            free(bounce);
            return total > 0 ? (int64_t)total : wrote == (size_t)VFS_STATUS_FAILED ? -vfs_last_error() : (int64_t)wrote;
        }
        if (!positioned && !(handle->node->type & file_pipe) && handle->node->size != (uint64_t)-1)
            handle->offset = write_offset + wrote;
        total += wrote;
        if (wrote < requested) break;
    }

    free(bounce);
    if (!socket_mode) vfs_update(handle->node);
    return (int64_t)total;
}

static bool trace_xbps_task()
{
    tcb_t task = get_current_task();
    if (task == NULL || task->parent_group == NULL || !task->parent_group->linux_abi) return false;
    return strstr(task->name, "xbps") != NULL || strstr(task->parent_group->name, "xbps") != NULL;
}

static void mirror_linux_output_to_serial(const char *tag, const uint8_t *buffer, size_t size)
{
    static constexpr size_t OUTPUT_SERIAL_CHUNK = 256;
    if (buffer == NULL || size == 0) return;

    tcb_t task = get_current_task();
    if (task == NULL || task->parent_group == NULL || !task->parent_group->linux_abi) return;

    char bounce[OUTPUT_SERIAL_CHUNK + 1];
    size_t total = 0;
    while (total < size)
    {
        size_t chunk = MIN(size - total, OUTPUT_SERIAL_CHUNK);
        if (!copy_from_user_pagedir(task->parent_group->pagedir, bounce, buffer + total, chunk)) break;
        bounce[chunk] = '\0';
        write_serial_fmt("[%s %s] %s", tag, task->name, bounce);
        total += chunk;
    }
}

static size_t ioctl_arg_size(int request)
{
    switch (request)
    {
    case SIOCGIFNAME:
    case SIOCGIFINDEX:
        return sizeof(socket_ifreq_t);
    case linux_tcgets2:
    case linux_tcsets2:
    case linux_tcsetsw2:
    case linux_tcsetsf2:
        return sizeof(LinuxTermios2);
    case TCGETS:
    case TCSETS:
    case TCSETSW:
    case TCSETSF:
        return sizeof(struct termios);
    case TIOCGWINSZ:
    case TIOCSWINSZ:
        return sizeof(struct winsize);
    case FS_IOC_GETFLAGS:
    case FS_IOC_SETFLAGS:
        return sizeof(unsigned long);
    case TIOCGPTN:
    case TIOCSPTLCK:
    case TIOCGPTLCK:
    case TIOCGPGRP:
    case TIOCSPGRP:
    case FIONBIO:
    case FIONREAD:
    case KDGETMODE:
    case KDSETMODE:
    case KDGKBMODE:
    case KDSKBMODE:
    case VT_OPENQRY:
        return sizeof(int);
    case VT_GETMODE:
    case VT_SETMODE:
        return sizeof(struct vt_mode);
    case FBIOGET_FSCREENINFO:
        return sizeof(struct fb_fix_screeninfo);
    case FBIOGET_VSCREENINFO:
    case FBIOPUT_VSCREENINFO:
    case FBIOPAN_DISPLAY:
        return sizeof(struct fb_var_screeninfo);
    default:
        return 0;
    }
}

static bool ioctl_writes_user(int request)
{
    switch (request)
    {
    case SIOCGIFNAME:
    case SIOCGIFINDEX:
    case linux_tcgets2:
    case TCGETS:
    case FIONREAD:
    case FS_IOC_GETFLAGS:
    case TIOCGWINSZ:
    case TIOCGPTN:
    case TIOCGPTLCK:
    case TIOCGPGRP:
    case KDGETMODE:
    case KDGKBMODE:
    case VT_OPENQRY:
    case VT_GETMODE:
    case FBIOGET_FSCREENINFO:
    case FBIOGET_VSCREENINFO:
    case FBIOPUT_VSCREENINFO:
    case FBIOPAN_DISPLAY:
        return true;
    default:
        return false;
    }
}

static bool ioctl_reads_user(int request)
{
    switch (request)
    {
    case SIOCGIFNAME:
    case SIOCGIFINDEX:
    case linux_tcsets2:
    case linux_tcsetsw2:
    case linux_tcsetsf2:
    case TCSETS:
    case TCSETSW:
    case TCSETSF:
    case TIOCSWINSZ:
    case TIOCSPTLCK:
    case TIOCSPGRP:
    case FIONBIO:
    case FS_IOC_SETFLAGS:
    case KDSETMODE:
    case KDSKBMODE:
    case VT_SETMODE:
    case FBIOPUT_VSCREENINFO:
    case FBIOPAN_DISPLAY:
        return true;
    default:
        return false;
    }
}

static int64_t read_to_user_buffer(fd_file_handle *handle, uint8_t *buffer, size_t size, bool socket_mode,
                                   size_t offset, bool update_offset)
{
    if (handle == NULL || buffer == NULL) return -EINVAL;
    if (socket_mode && socket_unix_seqpacket(handle)) return unix_packet_receive_buffer_user(handle, buffer, size, 0);
    if (size == 0) return 0;

    page_directory_t *pagedir = current_user_pagedir();
    size_t bounce_bytes;
    uint8_t *bounce = allocate_user_io_bounce(handle, size, socket_mode, bounce_bytes);
    if (bounce == NULL) return -ENOMEM;

    size_t total = 0;
    while (total < size)
    {
        size_t chunk = MIN(size - total, bounce_bytes);
        ssize_t read_now;
        if (socket_mode)
        {
            read_now = socket_read(handle->node, bounce, chunk);
            if (read_now < 0)
            {
                free(bounce);
                return total > 0 ? (int64_t)total : read_now;
            }
        }
        else
        {
            bool nonblocking_pty = (handle->node->type & (file_ptmx | file_pts)) &&
                                   (__atomic_load_n(&handle->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK);
            size_t got = nonblocking_pty ? pty_read_nonblocking(handle->node, bounce, chunk)
                                        : vfs_read(handle->node, bounce, offset + total, chunk);
            if ((ssize_t)got < 0)
            {
                free(bounce);
                return total > 0 ? (int64_t)total : got == (size_t)VFS_STATUS_FAILED ? -vfs_last_error() : (int64_t)got;
            }
            read_now = (ssize_t)got;
        }

        if (read_now == 0) break;
        // Preserve 64 KiB progress if a later user range faults, even when
        // the filesystem supplied both halves in one read.
        size_t copied = 0;
        while (copied < (size_t)read_now)
        {
            size_t part = MIN((size_t)read_now - copied, USER_IO_BOUNCE_BYTES);
            if (!copy_to_user_pagedir(pagedir, buffer + total, bounce + copied, part))
            {
                free(bounce);
                return total > 0 ? (int64_t)total : -EFAULT;
            }
            if (update_offset && handle->node->size != (uint64_t)-1) handle->offset += part;
            total += part;
            copied += part;
        }
        if ((size_t)read_now < chunk) break;
    }

    free(bounce);
    return (int64_t)total;
}

static int64_t pipe_read_to_user_buffer(fd_file_handle *handle, uint8_t *buffer, size_t size)
{
    if (handle == NULL || handle->node == NULL || buffer == NULL) return -EINVAL;
    if (size == 0) return 0;

    size_t bounce_bytes = MIN(size, USER_IO_BOUNCE_BYTES);
    uint8_t *bounce = (uint8_t *)malloc(bounce_bytes);
    if (bounce == NULL) return -ENOMEM;

    size_t got = vfs_read(handle->node, bounce, 0, bounce_bytes);
    if ((ssize_t)got < 0)
    {
        // Pipe waits return negative errno values as well as the legacy VFS
        // sentinel. Propagate either before treating the result as a length.
        int64_t error = got == (size_t)VFS_STATUS_FAILED ? -vfs_last_error() : (int64_t)got;
        free(bounce);
        return error;
    }

    if (got != 0 && !copy_to_user_pagedir(current_user_pagedir(), buffer, bounce, got))
    {
        free(bounce);
        return -EFAULT;
    }

    free(bounce);
    return (int64_t)got;
}

static bool wait4_pid_matches(pcb_t child, long pid, size_t current_group = 0,
                              const LinuxPidNamespace *observer = nullptr)
{
    if (child == NULL) return false;
    int32_t visible_pid = linux_process_pid(child, observer);
    if (!visible_pid) return false;
    if (pid == 0) return __atomic_load_n(&child->process_group_id, __ATOMIC_ACQUIRE) == current_group;
    if (pid < -1) return __atomic_load_n(&child->process_group_id, __ATOMIC_ACQUIRE) == (size_t)-pid;
    return pid == -1 || visible_pid == pid;
}

static bool wait4_has_child(pcb_t parent, long pid, size_t current_group = 0)
{
    if (parent == NULL || parent->child_pcb == NULL) return false;

    bool found = false;
    auto *observer = linux_process_scope(parent);
    spin_lock(&parent->child_pcb->lock);
    queue_foreach(parent->child_pcb, node)
    {
        pcb_t child = (pcb_t)node->data;
        if (wait4_pid_matches(child, pid, current_group, observer))
        {
            found = true;
            break;
        }
    }
    spin_unlock(&parent->child_pcb->lock);

    return found;
}

static pcb_t wait4_find_zombie_child(pcb_t parent, long pid, size_t current_group = 0)
{
    if (parent == NULL || parent->child_pcb == NULL) return NULL;

    pcb_t found = NULL;
    auto *observer = linux_process_scope(parent);
    spin_lock(&parent->child_pcb->lock);
    queue_foreach(parent->child_pcb, node)
    {
        pcb_t child = (pcb_t)node->data;
        // Exit publication precedes quiescent descriptor cleanup. A successful
        // wait must observe that cleanup (including record-lock release), not
        // transfer the child to WAIT and strand or defer its unfinished drain.
        if (child != NULL && child->status == ZOMBIE &&
            __atomic_load_n(&child->fd_cleanup_state, __ATOMIC_ACQUIRE) == 2 &&
            !__atomic_load_n(&child->wait_owner, __ATOMIC_ACQUIRE) &&
            wait4_pid_matches(child, pid, current_group, observer))
        {
            // The parent child-list lock publishes one exclusive waiter.
            // WAIT is unschedulable and cannot be mistaken for another zombie.
            __atomic_store_n(&child->wait_owner, get_current_task(), __ATOMIC_RELEASE);
            __atomic_store_n(&child->status, WAIT, __ATOMIC_RELEASE);
            found = child;
            break;
        }
    }
    spin_unlock(&parent->child_pcb->lock);

    return found;
}

static ipc_message_t wait4_pop_exit_message(pcb_t parent, long pid, bool wait)
{
    if (parent == NULL || parent->ipc_queue == NULL) return NULL;

    while (true)
    {
        size_t remaining = parent->ipc_queue->size;
        for (size_t i = 0; i < remaining; ++i)
        {
            ipc_message_t message = (ipc_message_t)queue_dequeue(parent->ipc_queue);
            if (message == NULL) break;

            if (message->type == IPC_MSG_TYPE_EPID && (pid == -1 || message->pid == pid)) return message;

            lock_queue_enqueue(parent->ipc_queue, message);
        }

        if (!wait) return NULL;

        scheduler_sleep_ns(1000000ULL);
    }
}

static void wait4_discard_exit_message(pcb_t parent, int pid)
{
    ipc_message_t message = wait4_pop_exit_message(parent, pid, false);
    if (message != NULL) free(message);
}

static void wait_release_child(pcb_t parent, pcb_t child)
{
    // Copy failures and WNOWAIT release the same exclusive lifetime claim.
    // The child remains waitable; its exit message belongs to a future reap.
    spin_lock(&parent->child_pcb->lock);
    __atomic_store_n(&child->wait_owner, (tcb_t)NULL, __ATOMIC_RELEASE);
    if (child->status == WAIT) __atomic_store_n(&child->status, ZOMBIE, __ATOMIC_RELEASE);
    spin_unlock(&parent->child_pcb->lock);
}

static uint64_t wait4_reap_child(pcb_t parent, pcb_t child, int *status)
{
    if (parent == NULL || child == NULL) return SYSCALL_FAULT_(ECHILD);

    int32_t visible_pid = linux_process_pid(child, linux_process_scope(parent));
    uint64_t child_pid = child->pid;
    if (status != NULL)
    {
        int wait_status = child->linux_abi ? process_linux_wait_status(child->exit_code) :
            (child->exit_code & 0xff) << 8;
        if (!copy_to_user_pagedir(parent->pagedir, status, &wait_status, sizeof(wait_status)))
        {
            wait_release_child(parent, child);
            return SYSCALL_FAULT_(EFAULT);
        }
    }

    wait4_discard_exit_message(parent, child_pid);
    if (trace_xbps_wait_task())
    {
        write_serial_fmt("[DEBUG-xbps-wait] reap parent=%s pid=%llu child=%s child_pid=%llu exit=%d status=%d\n",
                         parent->name,
                         (unsigned long long)parent->pid,
                         child->name,
                         (unsigned long long)child_pid,
                         child->exit_code,
                         child->status);
    }
    process_complete_wait(child);
    return visible_pid;
}

sys_(exit, int exit_code)
{
    tcb_t exit_thread = get_current_task();
    pcb_t  exit_process = exit_thread != NULL ? exit_thread->parent_group : NULL;
    if (exit_thread == NULL || exit_process == NULL)
    {
        open_interrupt;
        cpu_hlt;
    }

    write_serial_fmt("sys_exit: Thread %s exit with code %d.\n", exit_thread->name, exit_code);

    close_interrupt;
    if (process_has_other_live_thread(exit_process, exit_thread))
    {
        kill_thread(exit_thread);
    }
    else
    {
        kill_proc(exit_process, exit_process->linux_abi ? exit_code & 0xff : exit_code, true);
    }
    // Return through the syscall boundary so termination can retire this task
    // after the dispatcher unwinds every protected operation.
    return 0;
}

static int prepare_linux_id_map_open(fd_file_handle *handle, tcb_t opener)
{
    LinuxCredential *target = NULL;
    LinuxIdMapFileKind kind;
    int result = procfs_acquire_linux_id_map_target(handle->node, kind, target);
    if (result != 1) return result ? result : -ENODEV;
    LinuxIdMapFile *map = NULL;
    int error = linux_id_map_file_open(linux_credential_user_namespace(target), kind, opener->linux_credential, map);
    linux_credential_release(target);
    if (error) return error;
    error = fd_bind_linux_id_map(handle, map);
    if (error) linux_id_map_file_close(map);
    return error;
}

// Takes ownership of the lookup reference, even on failure.
static uint64_t install_open_node(vfs_node_t node, const char *path, uint64_t flags)
{
    tcb_t opener = get_current_task();
    LinuxIdMapFileKind map_kind;
    const bool map_node = procfs_is_linux_id_map_node(node, map_kind);
    const bool map_write = map_node && !(flags & O_PATH);
    int access_mode = (flags & O_PATH) ? IME_FILE_STAT :
        (flags & O_ACCMODE) == O_WRONLY ? IME_FILE_WRITE :
        (flags & O_ACCMODE) == O_RDWR ? IME_FILE_READ_WRITE :
        (node->type & file_dir) ? IME_FILE_LIST : IME_FILE_READ;
    int map_open_error = 0;
    if (map_node)
    {
        if (flags & O_DIRECTORY) map_open_error = ENOTDIR;
        else if (flags & (O_CREAT | O_TRUNC | O_APPEND)) map_open_error = EINVAL;
        else if (map_write && (flags & O_ACCMODE) != O_WRONLY) map_open_error = EACCES;
        else if (map_write && !opener->parent_group->linux_abi) map_open_error = EPERM;
    }
    if (map_open_error)
    {
        vfs_close(node);
        return SYSCALL_FAULT_(map_open_error);
    }
    // The map operation modifies its pinned namespace, not the filesystem.
    // Keep native file permissions and the generic procfs read-only checks.
    permissions_clear_file_error();
    bool allowed = map_write ? ime_vfs_access(node, NULL, IME_FILE_WRITE) :
                              vfs_check_access(node, NULL, access_mode);
    if (!allowed)
    {
        int error = map_write && !permissions_file_error() ? EACCES : vfs_last_error();
        vfs_close(node);
        return SYSCALL_FAULT_(error);
    }
    vfs_update(node);
    if (gfx_render_is_endpoint(node))
    {
        vfs_node_t opened = NULL;
        int error = gfx_render_open_file(node, flags, &opened);
        vfs_close(node);
        if (error) return SYSCALL_FAULT_(-error);
        node = opened;
    }
    if ((node->type & file_socket) && !(flags & O_PATH))
    {
        vfs_close(node);
        return SYSCALL_FAULT_(ENXIO);
    }
    if (!(node->type & (file_dir | file_symlink)) && node->handle == NULL)
    {
        vfs_close(node);
        return SYSCALL_FAULT_(ENODEV);
    }
    if ((flags & O_TRUNC) && !(node->type & file_dir))
    {
        if (vfs_resize(node, 0) != VFS_STATUS_SUCCESS)
        {
            vfs_close(node);
            return SYSCALL_FAULT_(EIO);
        }
    }

    fd_file_handle *fd_handle = (fd_file_handle *)calloc(1, sizeof(fd_file_handle));
    if (!fd_handle) { vfs_close(node); return SYSCALL_FAULT_(ENOMEM); }
    fd_handle->offset = flags & O_APPEND ? node->size : 0;
    fd_handle->node   = node;
    fd_handle->flags  = flags;
    if (!map_node) fd_handle->node->flags = flags;
    if (map_write)
    {
        int error = prepare_linux_id_map_open(fd_handle, opener);
        if (error)
        {
            fd_retire_handle(fd_handle);
            return SYSCALL_FAULT_(-error);
        }
    }
    int index = fd_install_handle(opener->parent_group, fd_handle, 0, false);
    if (index < 0)
    {
        write_serial_fmt("sys_open: open %s failed.\n", path);
        fd_retire_handle(fd_handle);
        return SYSCALL_FAULT_(-index);
    }
    return index;
}

static uint64_t open_kernel_path(char *path, uint64_t flags, uint64_t mode)
{
    vfs_node_t node = vfs_open(path);
    if (node && (flags & O_CREAT) && (flags & O_EXCL))
    {
        vfs_close(node);
        return SYSCALL_FAULT_(EEXIST);
    }
    if (!node && (flags & O_CREAT) && (!permissions_file_error() || permissions_file_error() == ENOENT))
    {
        uint16_t create_mode = uint16_t(mode & 07777 & ~task_fs_umask(get_current_task()));
        int created = mode & O_DIRECTORY ?
            vfs_mkdir_mode(path, create_mode, current_uid(), current_gid()) :
            vfs_mkfile_mode(path, create_mode, current_uid(), current_gid());
        if (!created)
        {
            node = vfs_open(path);
            if (node && !ext4fs_owns_node(node))
            {
                stamp_node_owner(node);
                if (create_mode) node->mode = create_mode;
            }
        }
    }
    return node ? install_open_node(node, path, flags) :
                  SYSCALL_FAULT_(permissions_file_error() ? vfs_last_error() : ENOENT);
}

static uint64_t open_user_path_at(int dirfd, char *user_path, uint64_t flags, uint64_t mode)
{
    char *kpath = NULL;
    int ret = copy_string_from_user(&kpath, user_path, USER_PATH_MAX);
    if (ret < 0) return SYSCALL_FAULT_((int)-ret);

    constexpr uint64_t tmpfile_bit = O_TMPFILE & ~O_DIRECTORY;
    if (flags & tmpfile_bit)
    {
        if (flags & O_PATH) flags &= ~tmpfile_bit;
        else
        {
            free(kpath);
            if ((flags & O_TMPFILE) != O_TMPFILE || (flags & O_CREAT) || !(flags & O_ACCMODE))
                return SYSCALL_FAULT_(EINVAL);
            // The VFS cannot create unnamed inodes. Let callers fall back to a
            // named temporary file instead of giving them a directory descriptor.
            return SYSCALL_FAULT_(EOPNOTSUPP);
        }
    }

    tcb_t task = get_current_task();
    if (task_fs_is_restricted(task))
    {
        // Name-based creation and truncation do not yet have a scoped VFS
        // transaction. Existing files are opened through their lookup pin.
        if (flags & (O_CREAT | O_TRUNC))
        {
            free(kpath);
            return SYSCALL_FAULT_(EOPNOTSUPP);
        }
        FsPathSnapshot paths;
        int error = paths.acquire(task);
        FdOperation descriptor;
        vfs_node_t base, node = nullptr;
        if (!error) error = scoped_base_at(paths, dirfd, kpath, descriptor, base);
        if (!error && uses_path_descriptor(dirfd, kpath) && procfs_is_mount_root(base) &&
            (flags & O_DIRECTORY) && !(flags & ~(O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)))
        {
            if (exact_directory_path(kpath, "."))
            {
                // Reopen the held procfs directory with an independent cursor.
                // The caller's root still governs traversal and enumeration.
                node = vfs_open_scoped(base, base, ".", false);
                if (!node) error = -vfs_last_error();
            }
            else if (exact_directory_path(kpath, "self/fd"))
            {
                int found = procfs_retain_self_directory(base, ProcfsSelfDirectory::Descriptors, node);
                if (found < 0) error = found;
            }
        }
        if (!error && !node)
        {
            node = vfs_open_scoped(paths.root(), base, kpath, !(flags & O_NOFOLLOW));
            if (!node) error = -vfs_last_error();
        }
        if (!error && (node->type & file_symlink) && !(flags & O_PATH)) error = -ELOOP;
        if (!error && (flags & O_DIRECTORY) && !(node->type & file_dir)) error = -ENOTDIR;
        uint64_t result;
        if (error)
        {
            if (node) vfs_close(node);
            result = SYSCALL_FAULT_(-error);
        }
        else result = install_open_node(node, kpath, flags);
        free(kpath);
        return result;
    }

    const bool sandbox_map = !strcmp(kpath, "/proc/self/uid_map") || !strcmp(kpath, "/proc/self/gid_map") ||
                             !strcmp(kpath, "/proc/self/setgroups");
    const bool sandbox_trace = sandbox_map && linux_desktop_sandbox_trace(task);
    char *resolved = at_resolve_pathname(dirfd, kpath);
    free(kpath);
    if (!resolved) return SYSCALL_FAULT_(permissions_file_error() ? vfs_last_error() : ENOENT);

    uint64_t open_ret = open_kernel_path(resolved, flags, mode);
    if (sandbox_trace)
        try_write_serial_fmt("[codex-sandbox] open-map pid=%llu path=%s flags=%llx result=%lld\n",
                             (unsigned long long)task->parent_group->pid, resolved,
                             (unsigned long long)flags, (long long)open_ret);
    free(resolved);
    return open_ret;
}

sys_(open, char *path0, uint64_t flags, uint64_t mode)
{
    return open_user_path_at(AT_FDCWD, path0, flags, mode);
}

sys_(close, int fd)
{
    if (unlikely(fd < 0)) return SYSCALL_FAULT_(EINVAL);
    fd_file_handle *handle = fd_detach_descriptor(get_current_task()->parent_group, size_t(fd));
    if (handle == NULL) return SYSCALL_FAULT_(EBADF);
    int error = fd_retire_handle(handle);
    return error < 0 ? SYSCALL_FAULT_(-error) : 0;
}

sys_(close_range, uint32_t first, uint32_t last, uint32_t flags)
{
    if ((flags & ~(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC)) != 0) return SYSCALL_FAULT_(EINVAL);
    if (flags & CLOSE_RANGE_UNSHARE) return SYSCALL_FAULT_(ENOSYS);
    if (first > last) return SYSCALL_FAULT_(EINVAL);
    pcb_t process = get_current_task()->parent_group;
    if (!process) return SYSCALL_FAULT_(EBADF);
    if (flags & CLOSE_RANGE_CLOEXEC)
    {
        fd_mark_cloexec(process, first, last);
        return 0;
    }
    while (fd_file_handle *handle = fd_detach_matching(process, first, last, false)) fd_retire_handle(handle);
    return 0;
}

static int write_linux_id_map(const FdOperation &operation, fd_file_handle *handle, const uint8_t *buffer, size_t size)
{
    const LinuxIdMapFile *map = operation.linux_id_map();
    uint64_t flags = __atomic_load_n(&handle->flags, __ATOMIC_ACQUIRE);
    if (!map || (flags & O_PATH) || (flags & O_ACCMODE) != O_WRONLY) return -EBADF;
    if ((flags & O_APPEND) || handle->offset || !size || size >= LINUX_ID_MAP_INPUT_LIMIT) return -EINVAL;
    tcb_t writer = get_current_task();
    if (!writer->parent_group->linux_abi) return -EPERM;
    permissions_clear_file_error();
    if (!ime_vfs_access(handle->node, NULL, IME_FILE_WRITE))
    {
        int error = permissions_file_error();
        return error ? -error : -EACCES;
    }
    char *input = static_cast<char *>(malloc(size));
    if (!input) return -ENOMEM;
    // One full user copy precedes parsing and commit. A partial user copy
    // cannot change the map or the description's shared cursor.
    int result = -EFAULT;
    if (copy_from_user_pagedir(current_user_pagedir(), input, buffer, size))
        result = linux_id_map_file_write(map, writer->linux_credential, handle->offset, input, size);
    free(input);
    if (result > 0) handle->offset += size_t(result);
    return result;
}

sys_(write, int fd, uint8_t *buffer, size_t size)
{
    pcb_t process = get_current_task()->parent_group;
    if (process != NULL && process->linux_abi)
    {
        // write_serial_fmt("[busybox-debug] sys_write fd=%d size=%llu\n", fd, (unsigned long long)size);
    }
    if (unlikely(fd < 0)) return SYSCALL_FAULT_(EBADF);
    // Readline writes prompts and individual key echoes to stderr. Mirroring
    // every write can wait for UART queue space before the PTY receives it.
    // Keep this diagnostic copy scoped to the traced package-manager tasks.
    if (trace_xbps_task())
    {
        if (fd == 2) mirror_linux_output_to_serial("stderr", buffer, size);
        else if (fd == 1) mirror_linux_output_to_serial("stdout", buffer, size);
    }
    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    FdPositionScope position;
    operation_error = position.acquire(operation);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (!handle) return SYSCALL_FAULT_(EBADF);
    if (int error = vfs_check_caller_view(handle->node)) return SYSCALL_FAULT_(-error);
    LinuxIdMapFileKind kind;
    if (procfs_is_linux_id_map_node(handle->node, kind))
    {
        int ret = write_linux_id_map(operation, handle, buffer, size);
        if (linux_desktop_sandbox_trace(get_current_task()))
            try_write_serial_fmt("[codex-sandbox] write-map pid=%llu kind=%u size=%llu result=%d\n",
                                 (unsigned long long)process->pid, unsigned(kind),
                                 (unsigned long long)size, ret);
        return ret < 0 ? SYSCALL_FAULT_(-ret) : uint64_t(ret);
    }
    if (handle->node->type & file_socket)
    {
        int64_t ret = write_from_user_buffer(handle, buffer, size, true);
        if (ret < 0) return SYSCALL_FAULT_((int)-ret);
        return (uint64_t)ret;
    }
    int64_t ret = write_from_user_buffer(handle, buffer, size, false);
    if (ret < 0) return SYSCALL_FAULT_((int)-ret);
    return (uint64_t)ret;
}

static uint64_t read_from_handle(fd_file_handle *handle, uint8_t *buffer, size_t size)
{
    if (int error = vfs_check_caller_view(handle->node)) return SYSCALL_FAULT_(-error);
    if (eventfd_is_node(handle->node)) return eventfd_read_user(handle, buffer, size);
    if (timerfd_is_node(handle->node))
        return timerfd_read_user(handle, buffer, size,
                                 __atomic_load_n(&handle->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK);
    if (inotify_is_node(handle->node)) return inotify_read_user(handle, buffer, size);
    if (handle->node->type & file_socket)
    {
        int64_t ret = read_to_user_buffer(handle, buffer, size, true, 0, false);
        return ret < 0 ? SYSCALL_FAULT_((int)-ret) : (uint64_t)ret;
    }
    if (handle->node->type & file_pipe)
    {
        vfs_update(handle->node);
        if (handle->node->size == 0 && (__atomic_load_n(&handle->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK))
        {
            pipe_specific_t *spec = (pipe_specific_t *)handle->node->handle;
            pipe_info_t *pipe = spec != NULL ? spec->info : NULL;
            if (pipe == NULL || pipe->write_fds != 0) return SYSCALL_FAULT_(EWOULDBLOCK);
        }
        int64_t ret = pipe_read_to_user_buffer(handle, buffer, size);
        return ret < 0 ? SYSCALL_FAULT_((int)-ret) : (uint64_t)ret;
    }
    if (handle->node->type & file_pipe && handle->node->size == 0 &&
        (__atomic_load_n(&handle->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK))
    {
        return SYSCALL_FAULT_(EWOULDBLOCK);
    }
    if (handle->node->size != (uint64_t)-1 && !procfs_file_has_dynamic_size(handle->node))
    {
        if (handle->offset >= handle->node->size)
        {
            if (handle->node->type & file_pipe) { goto pipe; }
            return 0;
        }
    }
read:;
    {
        int64_t read_ret = read_to_user_buffer(handle, buffer, size, false, handle->offset, true);
        return read_ret < 0 ? SYSCALL_FAULT_((int)-read_ret) : (uint64_t)read_ret;
    }
pipe:;
    while (handle->offset >= handle->node->size)
    {
        vfs_update(handle->node);
        scheduler_yield();
    }
    goto read;
}

sys_(read, int fd, uint8_t *buffer, size_t size)
{
    pcb_t process = get_current_task()->parent_group;
    if (process != NULL && process->linux_abi)
    {
        // write_serial_fmt("[busybox-debug] sys_read fd=%d size=%llu\n", fd, (unsigned long long)size);
    }
    if (unlikely(fd < 0 || buffer == NULL)) return SYSCALL_FAULT_(EINVAL);
    if (unlikely(size == 0)) return 0;
    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    FdPositionScope position;
    operation_error = position.acquire(operation);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (!handle) return SYSCALL_FAULT_(EBADF);
    return read_from_handle(handle, buffer, size);
}

static bool socket_address_length_valid(const struct sockaddr *address, socklen_t length)
{
    // sockaddr_nl is 12 bytes, shorter than the generic Internet sockaddr.
    // Inspect the family only after the address has been copied from userspace.
    if (address->sa_family == AF_UNIX)
        return length >= sizeof(sa_family_t) && length <= sizeof(struct sockaddr_un);
    size_t minimum = address->sa_family == AF_NETLINK ? sizeof(struct sockaddr_nl) :
                     address->sa_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr);
    return length >= minimum && length <= sizeof(struct sockaddr_storage);
}

sys_(sendto, int fd, const void *buffer, size_t size, uint64_t flags, const struct sockaddr *addr, socklen_t addrlen)
{
    if (fd < 0 || (buffer == NULL && size > 0)) return SYSCALL_FAULT_(EINVAL);
    FdOperation packet_pin;
    int packet_error = packet_pin.acquire(fd);
    if (packet_error) return SYSCALL_FAULT_(-packet_error);
    if (socket_unix_seqpacket(packet_pin.get()))
    {
        if (addr && addrlen) return SYSCALL_FAULT_(EISCONN);
        return uint64_t(unix_packet_send_buffer_user(packet_pin.get(), buffer, size, flags));
    }
    const bool stream = socket_unix_stream(packet_pin.get());
    if (!stream && task_fs_is_restricted(get_current_task())) return SYSCALL_FAULT_(EPERM);
    if (addr != NULL && (addrlen < sizeof(sa_family_t) || addrlen > sizeof(struct sockaddr_storage)))
        return SYSCALL_FAULT_(EINVAL);

    page_directory_t *pagedir = current_user_pagedir();
    if (pagedir == NULL) return SYSCALL_FAULT_(EFAULT);

    struct sockaddr_storage kaddr;
    const struct sockaddr *kaddr_ptr = NULL;
    if (addr != NULL)
    {
        memset(&kaddr, 0, sizeof(kaddr));
        if (!copy_from_user_pagedir(pagedir, &kaddr, addr, addrlen)) return SYSCALL_FAULT_(EFAULT);
        kaddr_ptr = (const struct sockaddr *)&kaddr;
        if (!socket_address_length_valid(kaddr_ptr, addrlen)) return SYSCALL_FAULT_(EINVAL);
    }

    if (stream)
    {
        if (addr && addrlen) return SYSCALL_FAULT_(EISCONN);
        return uint64_t(unix_stream_send_buffer_user(packet_pin.get(), buffer, size, flags));
    }

    if (size == 0) return 0;

    size_t bounce_bytes = MIN(size, USER_IO_BOUNCE_BYTES);
    uint8_t *bounce = (uint8_t *)malloc(bounce_bytes);
    if (bounce == NULL) return SYSCALL_FAULT_(ENOMEM);

    size_t total = 0;
    while (total < size)
    {
        size_t chunk = MIN(size - total, bounce_bytes);
        if (!copy_from_user_pagedir(pagedir, bounce, (const uint8_t *)buffer + total, chunk))
        {
            free(bounce);
            return total > 0 ? total : SYSCALL_FAULT_(EFAULT);
        }

        ssize_t ret = socket_sendto(fd, bounce, chunk, flags, kaddr_ptr, addrlen);
        if (ret < 0)
        {
            free(bounce);
            return total > 0 ? total : SYSCALL_FAULT_((int)-ret);
        }
        total += (size_t)ret;
        if ((size_t)ret < chunk) break;
    }

    free(bounce);
    return total;
}

sys_(recvfrom, int fd, void *buffer, size_t size, uint64_t flags, struct sockaddr *addr, socklen_t *addrlen)
{
    if (fd < 0 || (buffer == NULL && size > 0)) return SYSCALL_FAULT_(EINVAL);
    if (addr != NULL && addrlen == NULL) return SYSCALL_FAULT_(EINVAL);

    page_directory_t *pagedir = current_user_pagedir();
    if (pagedir == NULL) return SYSCALL_FAULT_(EFAULT);

    FdOperation packet_pin;
    int packet_error = packet_pin.acquire(fd);
    if (packet_error) return SYSCALL_FAULT_(-packet_error);
    bool packet = socket_unix_seqpacket(packet_pin.get());
    if (packet || socket_unix_stream(packet_pin.get()))
    {
        int64_t received = packet ? unix_packet_receive_buffer_user(packet_pin.get(), buffer, size, flags) :
                                    unix_stream_receive_buffer_user(packet_pin.get(), buffer, size, flags);
        if (received < 0) return uint64_t(received);
        socklen_t length = 0;
        if (addr && !copy_to_user_pagedir(pagedir, addrlen, &length, sizeof(length))) return SYSCALL_FAULT_(EFAULT);
        return uint64_t(received);
    }
    if (task_fs_is_restricted(get_current_task())) return SYSCALL_FAULT_(EPERM);
    struct sockaddr_storage kaddr;
    socklen_t kaddrlen = sizeof(kaddr);
    socklen_t user_addr_capacity = 0;
    if (addrlen != NULL && !copy_from_user_pagedir(pagedir, &kaddrlen, addrlen, sizeof(kaddrlen)))
        return SYSCALL_FAULT_(EFAULT);
    user_addr_capacity = kaddrlen;
    if (kaddrlen > sizeof(kaddr)) kaddrlen = sizeof(kaddr);
    memset(&kaddr, 0, sizeof(kaddr));

    if (size == 0) return 0;

    size_t bounce_bytes = MIN(size, USER_IO_BOUNCE_BYTES);
    uint8_t *bounce = (uint8_t *)malloc(bounce_bytes);
    if (bounce == NULL) return SYSCALL_FAULT_(ENOMEM);

    ssize_t ret = socket_recvfrom(fd, bounce, bounce_bytes, flags,
                                  addr != NULL ? (struct sockaddr *)&kaddr : NULL,
                                  addrlen != NULL ? &kaddrlen : NULL);
    if (ret < 0)
    {
        free(bounce);
        return SYSCALL_FAULT_((int)-ret);
    }

    if (!copy_to_user_pagedir(pagedir, buffer, bounce, (size_t)ret))
    {
        free(bounce);
        return SYSCALL_FAULT_(EFAULT);
    }
    free(bounce);

    if (addr != NULL)
    {
        socklen_t copy_len = MIN(user_addr_capacity, kaddrlen);
        if (copy_len > 0 && !copy_to_user_pagedir(pagedir, addr, &kaddr, copy_len)) return SYSCALL_FAULT_(EFAULT);
    }
    if (addrlen != NULL && !copy_to_user_pagedir(pagedir, addrlen, &kaddrlen, sizeof(kaddrlen)))
        return SYSCALL_FAULT_(EFAULT);
    return (uint64_t)ret;
}

sys_(sendmsg, int fd, const struct msghdr *msg, uint64_t flags)
{
    if (fd < 0 || msg == NULL) return SYSCALL_FAULT_(EINVAL);

    page_directory_t *pagedir = current_user_pagedir();
    if (pagedir == NULL) return SYSCALL_FAULT_(EFAULT);

    struct msghdr kmsg;
    if (!copy_from_user_pagedir(pagedir, &kmsg, msg, sizeof(kmsg))) return SYSCALL_FAULT_(EFAULT);
    FdOperation socket_pin;
    int socket_error = socket_pin.acquire(fd);
    if (socket_error) return SYSCALL_FAULT_(-socket_error);
    if (socket_unix_stream(socket_pin.get()) || socket_unix_seqpacket(socket_pin.get()))
        return uint64_t(unix_message_send_user(socket_pin.get(), kmsg, flags));
    // Confined callers can use their connected Unix endpoints without any
    // destination lookup through the global filesystem or socket provider.
    if (task_fs_is_restricted(get_current_task())) return SYSCALL_FAULT_(EPERM);
    if (kmsg.msg_iovlen > USER_IOV_MAX) return SYSCALL_FAULT_(EINVAL);
    if (kmsg.msg_iovlen > 0 && kmsg.msg_iov == NULL) return SYSCALL_FAULT_(EINVAL);
    if (kmsg.msg_name != NULL &&
        (kmsg.msg_namelen < sizeof(sa_family_t) || kmsg.msg_namelen > sizeof(struct sockaddr_storage)))
        return SYSCALL_FAULT_(EINVAL);

    struct sockaddr_storage kaddr;
    const struct sockaddr *kaddr_ptr = NULL;
    if (kmsg.msg_name != NULL)
    {
        memset(&kaddr, 0, sizeof(kaddr));
        if (!copy_from_user_pagedir(pagedir, &kaddr, kmsg.msg_name, kmsg.msg_namelen))
            return SYSCALL_FAULT_(EFAULT);
        kaddr_ptr = (const struct sockaddr *)&kaddr;
        if (!socket_address_length_valid(kaddr_ptr, kmsg.msg_namelen)) return SYSCALL_FAULT_(EINVAL);
    }

    size_t iov_bytes = 0;
    if (!checked_mul_size(kmsg.msg_iovlen, sizeof(struct iovec), &iov_bytes)) return SYSCALL_FAULT_(EINVAL);
    struct iovec *kiov = NULL;
    if (iov_bytes > 0)
    {
        kiov = (struct iovec *)malloc(iov_bytes);
        if (kiov == NULL) return SYSCALL_FAULT_(ENOMEM);
        if (!copy_from_user_pagedir(pagedir, kiov, kmsg.msg_iov, iov_bytes))
        {
            free(kiov);
            return SYSCALL_FAULT_(EFAULT);
        }
    }

    uint8_t *bounce = (uint8_t *)malloc(USER_IO_BOUNCE_BYTES);
    if (bounce == NULL && kmsg.msg_iovlen > 0)
    {
        free(kiov);
        return SYSCALL_FAULT_(ENOMEM);
    }

    size_t total = 0;
    for (size_t i = 0; i < kmsg.msg_iovlen; i++)
    {
        const uint8_t *base = (const uint8_t *)kiov[i].iov_base;
        size_t len = kiov[i].iov_len;
        if (base == NULL && len > 0)
        {
            free(bounce);
            free(kiov);
            return total > 0 ? total : SYSCALL_FAULT_(EFAULT);
        }
        size_t done = 0;
        while (done < len)
        {
            size_t chunk = MIN(len - done, USER_IO_BOUNCE_BYTES);
            if (!copy_from_user_pagedir(pagedir, bounce, base + done, chunk))
            {
                free(bounce);
                free(kiov);
                return total > 0 ? total : SYSCALL_FAULT_(EFAULT);
            }
            ssize_t ret = socket_sendto(fd, bounce, chunk, flags, kaddr_ptr, kmsg.msg_namelen);
            if (ret < 0)
            {
                free(bounce);
                free(kiov);
                return total > 0 ? total : SYSCALL_FAULT_((int)-ret);
            }
            total += (size_t)ret;
            done += (size_t)ret;
            if ((size_t)ret < chunk) goto out;
        }
    }

out:
    free(bounce);
    free(kiov);
    return total;
}

sys_(sendmmsg, int fd, struct mmsghdr *mmsg, uint32_t vlen, uint64_t flags)
{
    if (fd < 0 || mmsg == NULL) return SYSCALL_FAULT_(EINVAL);
    if (vlen == 0) return 0;
    if (vlen > USER_IOV_MAX) return SYSCALL_FAULT_(EINVAL);

    page_directory_t *pagedir = current_user_pagedir();
    if (pagedir == NULL) return SYSCALL_FAULT_(EFAULT);

    uint32_t sent = 0;
    for (uint32_t i = 0; i < vlen; i++)
    {
        struct mmsghdr *user_entry = mmsg + i;
        struct mmsghdr kentry;
        if (!copy_from_user_pagedir(pagedir, &kentry, user_entry, sizeof(kentry)))
            return sent > 0 ? sent : SYSCALL_FAULT_(EFAULT);

        uint64_t ret = sys_sendmsg(fd, &user_entry->msg_hdr, flags, 0, 0, 0, regs);
        if ((int64_t)ret < 0) return sent > 0 ? sent : ret;
        if (ret > UINT32_MAX) ret = UINT32_MAX;

        kentry.msg_len = (uint32_t)ret;
        if (!copy_to_user_pagedir(pagedir, &user_entry->msg_len, &kentry.msg_len, sizeof(kentry.msg_len)))
            return sent > 0 ? sent : SYSCALL_FAULT_(EFAULT);

        sent++;
    }

    return sent;
}

sys_(recvmsg, int fd, struct msghdr *msg, uint64_t flags)
{
    if (fd < 0 || msg == NULL) return SYSCALL_FAULT_(EINVAL);

    page_directory_t *pagedir = current_user_pagedir();
    if (pagedir == NULL) return SYSCALL_FAULT_(EFAULT);

    struct msghdr kmsg;
    if (!copy_from_user_pagedir(pagedir, &kmsg, msg, sizeof(kmsg))) return SYSCALL_FAULT_(EFAULT);
    FdOperation socket_pin;
    int socket_error = socket_pin.acquire(fd);
    if (socket_error) return SYSCALL_FAULT_(-socket_error);
    if (socket_unix_stream(socket_pin.get()) || socket_unix_seqpacket(socket_pin.get()))
        return uint64_t(unix_message_receive_user(socket_pin.get(), kmsg, msg, flags));
    if (socket_netlink_file(socket_pin.get()))
        return uint64_t(netlink_message_receive_user(socket_pin.get(), kmsg, msg, flags));
    if (task_fs_is_restricted(get_current_task())) return SYSCALL_FAULT_(EPERM);
    if (kmsg.msg_iovlen > USER_IOV_MAX) return SYSCALL_FAULT_(EINVAL);
    if (kmsg.msg_iovlen > 0 && kmsg.msg_iov == NULL) return SYSCALL_FAULT_(EINVAL);

    size_t iov_bytes = 0;
    if (!checked_mul_size(kmsg.msg_iovlen, sizeof(struct iovec), &iov_bytes)) return SYSCALL_FAULT_(EINVAL);
    struct iovec *kiov = NULL;
    if (iov_bytes > 0)
    {
        kiov = (struct iovec *)malloc(iov_bytes);
        if (kiov == NULL) return SYSCALL_FAULT_(ENOMEM);
        if (!copy_from_user_pagedir(pagedir, kiov, kmsg.msg_iov, iov_bytes))
        {
            free(kiov);
            return SYSCALL_FAULT_(EFAULT);
        }
    }

    struct sockaddr_storage kaddr;
    socklen_t kaddrlen = sizeof(kaddr);
    socklen_t user_addr_capacity = kmsg.msg_namelen;
    memset(&kaddr, 0, sizeof(kaddr));

    // Receive once and scatter the result. Receiving for each iovec would
    // duplicate the prefix on MSG_PEEK and consume more than one UDP packet.
    // One bounce buffer holds a full Internet datagram. Streams may return
    // a short read, just as they do through recvfrom.
    size_t capacity = 0;
    for (size_t i = 0; i < kmsg.msg_iovlen; i++)
    {
        if (!kiov[i].iov_base && kiov[i].iov_len)
        {
            free(kiov);
            return SYSCALL_FAULT_(EFAULT);
        }
        capacity += MIN(kiov[i].iov_len, USER_IO_BOUNCE_BYTES - capacity);
    }
    size_t total = 0;
    if (capacity)
    {
        auto *bounce = static_cast<uint8_t *>(malloc(capacity));
        if (!bounce)
        {
            free(kiov);
            return SYSCALL_FAULT_(ENOMEM);
        }
        ssize_t received = socket_recvfrom(fd, bounce, capacity, flags,
                                           kmsg.msg_name ? (struct sockaddr *)&kaddr : NULL,
                                           kmsg.msg_name ? &kaddrlen : NULL);
        if (received < 0)
        {
            free(bounce);
            free(kiov);
            return SYSCALL_FAULT_((int)-received);
        }
        size_t available = MIN(size_t(received), capacity);
        for (size_t i = 0; i < kmsg.msg_iovlen && total < available; ++i)
        {
            size_t bytes = MIN(kiov[i].iov_len, available - total);
            if (bytes && !copy_to_user_pagedir(pagedir, kiov[i].iov_base, bounce + total, bytes))
            {
                free(bounce);
                free(kiov);
                return SYSCALL_FAULT_(EFAULT);
            }
            total += bytes;
        }
        free(bounce);
    }
    free(kiov);

    if (kmsg.msg_name != NULL && capacity)
    {
        socklen_t copy_len = MIN(user_addr_capacity, kaddrlen);
        if (copy_len > 0 && !copy_to_user_pagedir(pagedir, kmsg.msg_name, &kaddr, copy_len))
            return SYSCALL_FAULT_(EFAULT);
        kmsg.msg_namelen = kaddrlen;
    }
    else
    {
        kmsg.msg_namelen = 0;
    }
    kmsg.msg_controllen = 0;
    kmsg.msg_flags = 0;
    if (!copy_to_user_pagedir(pagedir, msg, &kmsg, sizeof(kmsg))) return SYSCALL_FAULT_(EFAULT);
    return total;
}

sys_(setsockopt, int fd, int level, int optname, const void *optval, socklen_t optlen)
{
    if (fd < 0) return SYSCALL_FAULT_(EBADF);
    FdOperation descriptor_pin;
    int descriptor_error = descriptor_pin.acquire(fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *handle = descriptor_pin.get();
    if (handle == NULL) return SYSCALL_FAULT_(EBADF);
    if (!(handle->node->type & file_socket)) return SYSCALL_FAULT_(ENOTSOCK);
    if (optlen != 0 && optval == NULL) return SYSCALL_FAULT_(EFAULT);
    if (optlen > 4096) return SYSCALL_FAULT_(EINVAL);
    if (optlen != 0 && !user_range_mapped(current_user_pagedir(), optval, optlen)) return SYSCALL_FAULT_(EFAULT);

    if (socket_is_netlink_fd(fd))
    {
        if (optlen == 0) return SYSCALL_FAULT_(EINVAL);
        void *option = malloc(optlen);
        if (!option) return SYSCALL_FAULT_(ENOMEM);
        if (!copy_from_user_pagedir(current_user_pagedir(), option, optval, optlen))
        {
            free(option);
            return SYSCALL_FAULT_(EFAULT);
        }
        int result = socket_setsockopt(fd, level, optname, option, optlen);
        free(option);
        return result < 0 ? SYSCALL_FAULT_(-result) : 0;
    }

    // Preserve the existing compatibility behavior for other options. In
    // particular, glibc DNS uses advisory options absent from this provider.
    bool socket_option = level == SOL_SOCKET && (optname == SO_REUSEADDR || optname == SO_PASSCRED);
    bool tcp_option = level == IPPROTO_TCP && optname == TCP_NODELAY;
    if (!socket_option && !tcp_option) return 0;
    if (optlen < sizeof(int)) return SYSCALL_FAULT_(EINVAL);
    // The implemented option receives a kernel copy, never a user pointer.
    int value = 0;
    if (!copy_from_user_pagedir(current_user_pagedir(), &value, optval, sizeof(value)))
        return SYSCALL_FAULT_(EFAULT);
    // PASSCRED changes the already pinned endpoint. Do not resolve the numeric
    // descriptor again after a concurrent close may have reused that slot.
    int result = optname == SO_PASSCRED ? socket_unix_setsockopt(handle, level, optname, &value, sizeof(value)) :
                                        socket_setsockopt(fd, level, optname, &value, sizeof(value));
    return result < 0 ? SYSCALL_FAULT_(-result) : 0;
}

sys_(getsockopt, int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    if (fd < 0) return SYSCALL_FAULT_(EBADF);
    if (optlen == NULL) return SYSCALL_FAULT_(EFAULT);

    FdOperation descriptor_pin;
    int descriptor_error = descriptor_pin.acquire(fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *handle = descriptor_pin.get();
    if (handle == NULL) return SYSCALL_FAULT_(EBADF);
    if (!(handle->node->type & file_socket)) return SYSCALL_FAULT_(ENOTSOCK);

    page_directory_t *pagedir = current_user_pagedir();
    socklen_t capacity = 0;
    if (!copy_from_user_pagedir(pagedir, &capacity, optlen, sizeof(capacity))) return SYSCALL_FAULT_(EFAULT);
    if (capacity && !optval) return SYSCALL_FAULT_(EFAULT);
    // SO_PEERCRED is a record. Bound the provider's kernel storage separately
    // from the user capacity and copy only the returned initialized bytes.
    uint8_t value[256] = {};
    socklen_t koptlen = MIN(capacity, socklen_t(sizeof(value)));
    int sock_ret = socket_getsockopt(fd, level, optname, value, &koptlen);
    if (sock_ret < 0) return SYSCALL_FAULT_(-sock_ret);
    socklen_t copied = MIN(capacity, MIN(koptlen, socklen_t(sizeof(value))));
    if (copied && !copy_to_user_pagedir(pagedir, optval, value, copied)) return SYSCALL_FAULT_(EFAULT);
    if (!copy_to_user_pagedir(pagedir, optlen, &koptlen, sizeof(koptlen))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

static uint64_t socket_name_to_user(int fd, struct sockaddr *addr, socklen_t *addrlen, bool peer)
{
    if (fd < 0) return SYSCALL_FAULT_(EBADF);
    if (addrlen == NULL) return SYSCALL_FAULT_(EFAULT);

    page_directory_t *pagedir = current_user_pagedir();
    socklen_t user_addr_capacity = 0;
    if (!copy_from_user_pagedir(pagedir, &user_addr_capacity, addrlen, sizeof(user_addr_capacity)))
        return SYSCALL_FAULT_(EFAULT);

    struct sockaddr_storage kaddr;
    memset(&kaddr, 0, sizeof(kaddr));
    socklen_t kaddrlen = MIN(user_addr_capacity, (socklen_t)sizeof(kaddr));

    int ret = peer ? socket_getpeername(fd, (struct sockaddr *)&kaddr, &kaddrlen)
                   : socket_getsockname(fd, (struct sockaddr *)&kaddr, &kaddrlen);
    if (ret < 0) return SYSCALL_FAULT_(-ret);

    if (addr != NULL)
    {
        socklen_t copy_len = MIN(user_addr_capacity, MIN(kaddrlen, socklen_t(sizeof(kaddr))));
        if (copy_len > 0 && !copy_to_user_pagedir(pagedir, addr, &kaddr, copy_len)) return SYSCALL_FAULT_(EFAULT);
    }
    if (!copy_to_user_pagedir(pagedir, addrlen, &kaddrlen, sizeof(kaddrlen))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(getsockname, int fd, struct sockaddr *addr, socklen_t *addrlen)
{
    return socket_name_to_user(fd, addr, addrlen, false);
}

sys_(getpeername, int fd, struct sockaddr *addr, socklen_t *addrlen)
{
    return socket_name_to_user(fd, addr, addrlen, true);
}

//要IPC

// sys_(waitpid, int pid, int *status, uint64_t options)

// {
//     pcb_t wait_p;
//     if (get_current_task()->parent_group->child_pcb->size == 0) return SYSCALL_FAULT_(ECHILD);
//     if (pid == -1) goto wait;
//     wait_p = found_pcb(pid);
//     if (wait_p == NULL) return SYSCALL_FAULT_(ECHILD);
// wait:
//     int ret_pid = 0;
//     int   status0 = waitpid(pid, &ret_pid);
//     if (status) *status = status0;
//     return ret_pid;
// }

sys_(wait4, unsigned long pid_value, int *status, int options, void *rusage)
{
    static constexpr int LINUX_WNOHANG    = 1;
    static constexpr int LINUX_WUNTRACED  = 2;
    static constexpr int LINUX_WCONTINUED = 8;
    static constexpr int LINUX_WALL       = 0x40000000;

    pcb_t parent = get_current_task()->parent_group;
    long  pid    = (long)(int32_t)(uint32_t)pid_value;
    bool  trace  = trace_xbps_wait_task();
    (void)rusage;
    if (parent == NULL || parent->child_pcb == NULL) return SYSCALL_FAULT_(ECHILD);
    if ((options & ~(LINUX_WNOHANG | LINUX_WUNTRACED | LINUX_WCONTINUED | LINUX_WALL)) != 0 ||
        ((options & LINUX_WALL) && !parent->linux_abi)) return SYSCALL_FAULT_(EINVAL);

    // Crashpad consumes the attach stop as a waitable event. Claim the event
    // before copying status so concurrent waiters cannot consume it twice;
    // a bad user pointer returns ownership to the tracer for a later retry.
    int32_t traced_pid = 0;
    int traced_status = 0;
    bool traced_event = false;
    if ((options & LINUX_WALL) && pcb_group_queue)
    {
        spin_lock(&pcb_group_queue->lock);
        if (__atomic_load_n(&parent->linux_ptrace_wait_pending, __ATOMIC_ACQUIRE) == 1 &&
            parent->linux_ptrace_wait_pid > 0 &&
            (pid == -1 || pid == parent->linux_ptrace_wait_pid))
        {
            traced_pid = parent->linux_ptrace_wait_pid;
            traced_status = parent->linux_ptrace_wait_status;
            __atomic_store_n(&parent->linux_ptrace_wait_pending, 2, __ATOMIC_RELEASE);
            traced_event = true;
        }
        spin_unlock(&pcb_group_queue->lock);
    }
    if (traced_event)
    {
        if (status != NULL &&
            !copy_to_user_pagedir(parent->pagedir, status, &traced_status, sizeof(traced_status)))
        {
            spin_lock(&pcb_group_queue->lock);
            if (__atomic_load_n(&parent->linux_ptrace_wait_pending, __ATOMIC_ACQUIRE) == 2)
                __atomic_store_n(&parent->linux_ptrace_wait_pending, 1, __ATOMIC_RELEASE);
            spin_unlock(&pcb_group_queue->lock);
            return SYSCALL_FAULT_(EFAULT);
        }
        spin_lock(&pcb_group_queue->lock);
        if (__atomic_load_n(&parent->linux_ptrace_wait_pending, __ATOMIC_ACQUIRE) == 2)
        {
            parent->linux_ptrace_wait_pid = 0;
            parent->linux_ptrace_wait_status = 0;
            __atomic_store_n(&parent->linux_ptrace_wait_pending, 0, __ATOMIC_RELEASE);
        }
        spin_unlock(&pcb_group_queue->lock);
        return traced_pid;
    }

    // Capture group selection once at syscall entry, including concurrent
    // setpgid by another thread. Child matching never follows a stale PCB.
    size_t selected_group = __atomic_load_n(&parent->process_group_id, __ATOMIC_ACQUIRE);
    if (auto *observer = linux_process_scope(parent); observer && pid < -1)
    {
        if (-pid > INT32_MAX) return SYSCALL_FAULT_(ECHILD);
        selected_group = linux_find_global_process_group(observer, int32_t(-pid));
        if (!selected_group) return SYSCALL_FAULT_(ECHILD);
        pid = 0;
    }
    if (!wait4_has_child(parent, pid, selected_group)) return SYSCALL_FAULT_(ECHILD);

    if (trace)
    {
        write_serial_fmt("[DEBUG-xbps-wait] enter parent=%s parent_pid=%llu wait_pid=%ld options=0x%x children=%llu ipc=%llu\n",
                         parent->name,
                         (unsigned long long)parent->pid,
                         pid,
                         options,
                         (unsigned long long)parent->child_pcb->size,
                         parent->ipc_queue != NULL ? (unsigned long long)parent->ipc_queue->size : 0ULL);
    }

    pcb_t zombie = wait4_find_zombie_child(parent, pid, selected_group);
    if (zombie != NULL) return wait4_reap_child(parent, zombie, status);
    if (options & LINUX_WNOHANG) return 0;

    uint64_t spins = 0;
    while (true)
    {
        zombie = wait4_find_zombie_child(parent, pid, selected_group);
        if (zombie != NULL) return wait4_reap_child(parent, zombie, status);

        if (!wait4_has_child(parent, pid, selected_group)) return SYSCALL_FAULT_(ECHILD);

        if (trace && (spins == 1000 || spins == 10000 || spins == 100000))
        {
            write_serial_fmt("[DEBUG-xbps-wait] waiting parent=%s wait_pid=%ld children=%llu ipc=%llu spins=%llu\n",
                             parent->name,
                             pid,
                             (unsigned long long)parent->child_pcb->size,
                             parent->ipc_queue != NULL ? (unsigned long long)parent->ipc_queue->size : 0ULL,
                             (unsigned long long)spins);
        }
        ++spins;
        if (signals_pending_quick(get_current_task())) return SYSCALL_FAULT_(EINTR);
        // The family list is authoritative. Native IPC records carry global
        // IDs and cannot select a Linux child by its observer-relative PID.
        // Sleep with no borrowed child pointer or lifetime gate held.
        scheduler_sleep_ns(1000000ULL);
    }
}

sys_(ptrace, unsigned long request, int32_t pid, void *addr, unsigned long data)
{
    static constexpr unsigned long LINUX_PTRACE_ATTACH = 16;
    static constexpr unsigned long LINUX_PTRACE_DETACH = 17;
    (void)addr;

    tcb_t task = get_current_task();
    pcb_t tracer = task ? task->parent_group : NULL;
    if (!task || !tracer || !tracer->linux_abi) return SYSCALL_FAULT_(ENOSYS);
    if (pid <= 0) return SYSCALL_FAULT_(ESRCH);
    if (request != LINUX_PTRACE_ATTACH && request != LINUX_PTRACE_DETACH) return SYSCALL_FAULT_(EIO);
    if (request == LINUX_PTRACE_DETACH && data != 0) return SYSCALL_FAULT_(EIO);
    if (!pcb_group_queue) return SYSCALL_FAULT_(ESRCH);

    const LinuxPidNamespace *observer = linux_process_scope(tracer);
    int64_t result = -ESRCH;
    bool reschedule = false;
    char target_name[sizeof(tracer->name)] = {};

    // PID translation, same-user permission and the attach/detach state
    // transition share the process-list lock. No user copy or wait occurs
    // while that lock is held.
    spin_lock(&pcb_group_queue->lock);
    pcb_t target = NULL;
    queue_foreach(pcb_group_queue, node)
    {
        pcb_t candidate = static_cast<pcb_t>(node->data);
        if (!candidate || candidate == tracer || candidate->status == DEATH || candidate->status == OUT ||
            candidate->status == ZOMBIE || linux_process_pid(candidate, observer) != pid) continue;
        target = candidate;
        break;
    }

    if (target)
    {
        strncpy(target_name, target->name, sizeof(target_name) - 1);
        if (request == LINUX_PTRACE_ATTACH)
        {
            const uint32_t tracer_uid = user_uid(&tracer->permission_user);
            const uint32_t target_uid = user_uid(&target->permission_user);
            if (tracer_uid != 0 && tracer_uid != target_uid) result = -EPERM;
            else if (target->linux_ptrace_tracer_pid != 0 || tracer->linux_ptrace_wait_pending != 0) result = -EPERM;
            else
            {
                target->linux_ptrace_tracer_pid = tracer->pid;
                target->linux_ptrace_saved_status = __atomic_load_n(&target->status, __ATOMIC_ACQUIRE);
                __atomic_store_n(&target->status, FUTEX, __ATOMIC_RELEASE);
                tracer->linux_ptrace_wait_pid = pid;
                tracer->linux_ptrace_wait_status = (SIGSTOP << 8) | 0x7f;
                __atomic_store_n(&tracer->linux_ptrace_wait_pending, 1, __ATOMIC_RELEASE);
                result = 0;
                reschedule = true;
            }
        }
        else if (target->linux_ptrace_tracer_pid != tracer->pid) result = -ESRCH;
        else
        {
            target->linux_ptrace_tracer_pid = 0;
            if (target->status == FUTEX)
                __atomic_store_n(&target->status, static_cast<TaskStatus>(target->linux_ptrace_saved_status),
                                 __ATOMIC_RELEASE);
            target->linux_ptrace_saved_status = 0;
            if (tracer->linux_ptrace_wait_pid == pid)
            {
                tracer->linux_ptrace_wait_pid = 0;
                tracer->linux_ptrace_wait_status = 0;
                __atomic_store_n(&tracer->linux_ptrace_wait_pending, 0, __ATOMIC_RELEASE);
            }
            result = 0;
            reschedule = true;
        }
    }
    spin_unlock(&pcb_group_queue->lock);

    if (reschedule)
        for (unsigned cpu = 0; cpu < get_cpu_num(); ++cpu) scheduler_request_reschedule(cpu);

    write_serial_fmt("LINUX_PTRACE task=%s request=%lu pid=%d target=%s result=%lld\n", task->name,
                     request, pid, target_name, (long long)result);
    return static_cast<uint64_t>(result);
}

// Linux x86-64 siginfo has a 16-byte header and a 112-byte payload. The
// native siginfo_t is a different ABI and must never be copied to Linux here.
struct LinuxWaitSiginfo
{
    int32_t number, error, code, alignment;
    int32_t pid;
    uint32_t uid;
    int32_t status;
    uint8_t reserved[100];
};
static_assert(sizeof(LinuxWaitSiginfo) == 128, "Linux waitid siginfo size");
static_assert(__builtin_offsetof(LinuxWaitSiginfo, pid) == 16, "Linux waitid child offset");
static_assert(__builtin_offsetof(LinuxWaitSiginfo, status) == 24, "Linux waitid status offset");

sys_(waitid, int idtype, int id, void *info, int options, struct rusage *usage)
{
    static constexpr int LINUX_WNOHANG    = 1;
    static constexpr int LINUX_WSTOPPED   = 2;
    static constexpr int LINUX_WEXITED    = 4;
    static constexpr int LINUX_WCONTINUED = 8;
    static constexpr int LINUX_WNOWAIT    = 0x01000000;
    constexpr int events = LINUX_WEXITED | LINUX_WSTOPPED | LINUX_WCONTINUED;
    if (!(options & events) || (options & ~(events | LINUX_WNOHANG | LINUX_WNOWAIT)))
        return SYSCALL_FAULT_(EINVAL);
    if (idtype < 0 || idtype > 3 || (idtype == 1 && id <= 0) || (idtype == 2 && id < 0))
        return SYSCALL_FAULT_(EINVAL);
    // Stop/continue transitions are not retained as parent wait events yet.
    // Report that limit instead of consuming an exit for an unsupported event.
    if (options & (LINUX_WSTOPPED | LINUX_WCONTINUED)) return SYSCALL_FAULT_(EOPNOTSUPP);

    pcb_t parent = get_current_task()->parent_group;
    if (!parent || !parent->child_pcb) return SYSCALL_FAULT_(ECHILD);
    auto *observer = linux_process_scope(parent);
    FdOperation descriptor;
    bool nonblocking = false;
    if (idtype == 3) // P_PIDFD: pin the original open file across close/reuse.
    {
        int error = descriptor.acquire(id);
        if (error) return SYSCALL_FAULT_(-error);
        uint64_t target = 0, flags = 0;
        error = pidfd_target(descriptor.get()->node, target);
        if (error) return SYSCALL_FAULT_(-error);
        error = descriptor.status_flags(flags);
        if (error) return SYSCALL_FAULT_(-error);
        nonblocking = flags & O_NONBLOCK;
        id = 0;
        // A descriptor stores a global identity. Convert it once while the
        // registry pins the target; the ordinary child claim does the rest.
        spin_lock(&pcb_group_queue->lock);
        queue_foreach(pcb_group_queue, node)
        {
            pcb_t process = static_cast<pcb_t>(node->data);
            if (process && process->pid == target)
            {
                id = linux_process_pid(process, observer);
                break;
            }
        }
        spin_unlock(&pcb_group_queue->lock);
        if (!id) return SYSCALL_FAULT_(ECHILD);
        idtype = 1;
    }
    long pid = -1;
    size_t selected_group = 0;
    if (idtype == 1) pid = id;
    if (idtype == 2)
    {
        // Using the explicit group parameter also handles PGID 1 without
        // confusing wait4's -1 (all children) selector.
        pid = 0;
        selected_group = id ? linux_find_global_process_group(observer, id) :
                              __atomic_load_n(&parent->process_group_id, __ATOMIC_ACQUIRE);
        if (id && !selected_group) return SYSCALL_FAULT_(ECHILD);
    }

    for (;;)
    {
        // No PCB pointer survives a sleep. A selected zombie is pinned by the
        // ordinary wait_owner claim, after descriptor cleanup has completed.
        if (!wait4_has_child(parent, pid, selected_group)) return SYSCALL_FAULT_(ECHILD);
        pcb_t child = wait4_find_zombie_child(parent, pid, selected_group);
        LinuxWaitSiginfo result = {};
        struct rusage child_usage = {};
        if (child)
        {
            int status = child->linux_abi ? process_linux_wait_status(child->exit_code) :
                (child->exit_code & 0xff) << 8;
            result.number = SIGCHLD;
            result.code = (status & 0x7f) ? 2 : 1; // CLD_KILLED / CLD_EXITED; no core dump is produced.
            result.pid = linux_process_pid(child, observer);
            result.uid = user_uid(&child->permission_user);
            result.status = (status & 0x7f) ? status & 0x7f : (status >> 8) & 0xff;
            // Match getrusage's current accounting: combined charged CPU time
            // is reported as user time; untracked counters remain zero.
            uint64_t runtime_ns = __atomic_load_n(&child->cpu_runtime_ns, __ATOMIC_ACQUIRE);
            child_usage.ru_utime.tv_sec = (long)(runtime_ns / 1000000000ULL);
            child_usage.ru_utime.tv_usec = (long)((runtime_ns % 1000000000ULL) / 1000ULL);
        }
        else if (!(options & LINUX_WNOHANG))
        {
            if (nonblocking) return SYSCALL_FAULT_(EAGAIN);
            if (signals_pending_quick(get_current_task())) return SYSCALL_FAULT_(EINTR);
            scheduler_sleep_ns(1000000ULL);
            continue;
        }

        // User copies may fault or wait, so perform them outside spin locks.
        // Preserve the child on failure, including a failure of the second copy.
        bool copied = !usage || copy_to_user_pagedir(parent->pagedir, usage, &child_usage, sizeof(child_usage));
        if (copied && info) copied = copy_to_user_pagedir(parent->pagedir, info, &result, sizeof(result));
        if (!copied)
        {
            if (child) wait_release_child(parent, child);
            return SYSCALL_FAULT_(EFAULT);
        }
        if (child)
        {
            if (options & LINUX_WNOWAIT) wait_release_child(parent, child);
            else
            {
                wait4_discard_exit_message(parent, (int)child->pid);
                process_complete_wait(child);
            }
        }
        return 0;
    }
}

sys_(pidfd_open, int pid, uint32_t flags)
{
    return uint64_t(pidfd_create(pid, flags));
}

sys_(sigret)
{
    return signal_return(regs);
}

sys_(getpid)
{
    if (unlikely(arg0 == UINT64_MAX || arg1 == UINT64_MAX || arg2 == UINT64_MAX || arg3 == UINT64_MAX ||
                 arg4 == UINT64_MAX))
        return 1;
    pcb_t process = get_current_task()->parent_group;
    return linux_process_pid(process, linux_process_scope(process));
}

sys_(socket, int domain, int type, int protocol)
{
    int sock_type = type & SOCK_TYPE_MASK;
    uint64_t fd_flags = 0;
    if (type & SOCK_CLOEXEC) fd_flags |= O_CLOEXEC;
    if (type & SOCK_NONBLOCK) fd_flags |= O_NONBLOCK;

    int ret = socket_open(domain, sock_type, protocol);
    if (ret < 0) return SYSCALL_FAULT_(-ret);
    if (fd_flags != 0)
    {
        fd_file_handle *handle = (fd_file_handle *)queue_get(get_current_task()->parent_group->file_open, ret);
        if (handle != NULL)
        {
            handle->flags |= fd_flags;
            handle->node->flags |= fd_flags;
            if (handle->node->type & file_socket)
            {
                int flags_ret = socket_apply_flags(handle->node, handle->node->flags);
                if (flags_ret < 0) return SYSCALL_FAULT_(-flags_ret);
            }
        }
    }
    return ret;
}

sys_(socketpair, int domain, int type, int protocol, int *sv)
{
    if (sv == NULL) return SYSCALL_FAULT_(EFAULT);
    if (domain == AF_UNIX || domain == AF_LOCAL)
    {
        int fds[2] = {-1, -1};
        int ret = unix_socketpair(type, protocol, fds);
        if (ret < 0) return SYSCALL_FAULT_(-ret);
        page_directory_t *pagedir = current_user_pagedir();
        if (!copy_to_user_pagedir(pagedir, sv, fds, sizeof(fds))) return SYSCALL_FAULT_(EFAULT);
        return 0;
    }
    return SYSCALL_FAULT_(EAFNOSUPPORT);
}

sys_(connect, int fd, const struct sockaddr *addr, socklen_t addrlen)
{
    if (addr == NULL) return SYSCALL_FAULT_(EINVAL);
    if (addrlen < sizeof(sa_family_t) || addrlen > sizeof(struct sockaddr_storage)) return SYSCALL_FAULT_(EINVAL);
    struct sockaddr_storage kaddr;
    memset(&kaddr, 0, sizeof(kaddr));
    if (!copy_from_user_pagedir(current_user_pagedir(), &kaddr, addr, addrlen)) return SYSCALL_FAULT_(EFAULT);
    if (!socket_address_length_valid((const struct sockaddr *)&kaddr, addrlen)) return SYSCALL_FAULT_(EINVAL);
    int ret = socket_connect(fd, (const struct sockaddr *)&kaddr, addrlen);
    if (ret < 0) return SYSCALL_FAULT_(-ret);
    return ret;
}

sys_(accept, int fd, struct sockaddr *addr, socklen_t *addrlen)
{
    socklen_t kaddrlen = sizeof(struct sockaddr_storage);
    if (addrlen != NULL && !copy_from_user_pagedir(current_user_pagedir(), &kaddrlen, addrlen, sizeof(kaddrlen)))
        return SYSCALL_FAULT_(EFAULT);
    if (addr != NULL && addrlen == NULL) return SYSCALL_FAULT_(EINVAL);
    if (kaddrlen > sizeof(struct sockaddr_storage)) kaddrlen = sizeof(struct sockaddr_storage);
    socklen_t capacity = kaddrlen;

    struct sockaddr_storage kaddr;
    memset(&kaddr, 0, sizeof(kaddr));
    int ret = socket_accept(fd, addr ? (struct sockaddr *)&kaddr : NULL, addr ? &kaddrlen : NULL);
    if (ret < 0) return SYSCALL_FAULT_(-ret);
    if (addr != NULL && !copy_to_user_pagedir(current_user_pagedir(), addr, &kaddr,
                                           MIN(capacity, MIN(kaddrlen, socklen_t(sizeof(kaddr))))))
        return SYSCALL_FAULT_(EFAULT);
    if (addrlen != NULL && !copy_to_user_pagedir(current_user_pagedir(), addrlen, &kaddrlen, sizeof(kaddrlen)))
        return SYSCALL_FAULT_(EFAULT);
    return ret;
}

sys_(accept4, int fd, struct sockaddr *addr, socklen_t *addrlen, int flags)
{
    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) return SYSCALL_FAULT_(EINVAL);
    socklen_t length = sizeof(struct sockaddr_storage);
    if (addr && !addrlen) return SYSCALL_FAULT_(EFAULT);
    if (addrlen && !copy_from_user_pagedir(current_user_pagedir(), &length, addrlen, sizeof(length)))
        return SYSCALL_FAULT_(EFAULT);
    if (length > sizeof(struct sockaddr_storage)) length = sizeof(struct sockaddr_storage);
    size_t capacity = length;
    struct sockaddr_storage address = {};
    int result = socket_accept4(fd, addr ? (struct sockaddr *)&address : NULL, addr ? &length : NULL, flags);
    if (result < 0) return SYSCALL_FAULT_(-result);
    if (addr)
    {
        FdOperation accepted;
        int error = accepted.acquire(result);
        if (error) return SYSCALL_FAULT_(-error);
        if (!copy_to_user_pagedir(current_user_pagedir(), addr, &address, MIN(capacity, MIN(length, sizeof(address)))) ||
            !copy_to_user_pagedir(current_user_pagedir(), addrlen, &length, sizeof(length)))
        {
            fd_file_handle *retired = fd_detach_descriptor_if(get_current_task()->parent_group, result, accepted.get());
            if (retired) fd_retire_handle(retired);
            return SYSCALL_FAULT_(EFAULT);
        }
    }
    return result;
}

static bool scheduler_query_is_current(int pid)
{
    tcb_t task = get_current_task();
    auto *process = task ? task->parent_group : nullptr;
    auto *scope = linux_process_scope(process);
    return process && (pid == 0 || pid == linux_thread_tid(task, scope) || pid == linux_process_pid(process, scope));
}

static constexpr int LINUX_PRIO_PROCESS = 0;
static constexpr int LINUX_PRIO_PGRP    = 1;
static constexpr int LINUX_PRIO_USER    = 2;

static bool linux_priority_process_matches_locked(pcb_t process, pcb_t caller,
                                                  const LinuxPidNamespace *observer, int which, int who)
{
    if (process == NULL || process->status == DEATH || process->status == OUT || process->status == ZOMBIE)
        return false;

    switch (which)
    {
    case LINUX_PRIO_PROCESS:
        return who == 0 ? process == caller : linux_process_pid(process, observer) == who;
    case LINUX_PRIO_PGRP:
    {
        int32_t group = who == 0 ? linux_process_group(caller, observer) : who;
        return group > 0 && linux_process_group(process, observer) == group;
    }
    case LINUX_PRIO_USER:
    {
        uint32_t uid = who == 0 ? current_uid() : static_cast<uint32_t>(who);
        return user_uid(&process->permission_user) == uid;
    }
    default: return false;
    }
}

static bool linux_priority_has_visible_target_locked(pcb_t caller, const LinuxPidNamespace *observer,
                                                     int which, int who)
{
    if (which == LINUX_PRIO_PROCESS && who == 0)
        return caller != NULL && caller->status != DEATH && caller->status != OUT && caller->status != ZOMBIE;

    if (pcb_group_queue == NULL) return false;
    queue_foreach(pcb_group_queue, node)
    {
        auto *process = static_cast<pcb_t>(node->data);
        if (linux_priority_process_matches_locked(process, caller, observer, which, who)) return true;
    }
    return false;
}

static bool scheduler_affinity_target_exists(int tid);

static bool scheduler_policy_known(int policy)
{
    // Linux priority ranges are properties of its public ABI, even when the
    // underlying scheduler cannot grant a requested real-time policy.
    return policy == 0 || policy == 1 || policy == 2 || policy == 3 || policy == 5 || policy == 6;
}

sys_(sched_get_priority_min, int policy)
{
    if (!scheduler_policy_known(policy)) return SYSCALL_FAULT_(EINVAL);
    return policy == 1 || policy == 2 ? 1 : 0;
}

sys_(sched_get_priority_max, int policy)
{
    if (!scheduler_policy_known(policy)) return SYSCALL_FAULT_(EINVAL);
    return policy == 1 || policy == 2 ? 99 : 0;
}

sys_(sched_setscheduler, int pid, int policy, const int *priority)
{
    if (pid < 0 || !priority) return SYSCALL_FAULT_(EINVAL);
    int requested = 0;
    if (!copy_from_user_pagedir(current_user_pagedir(), &requested, priority, sizeof(requested)))
        return SYSCALL_FAULT_(EFAULT);
    if (!scheduler_policy_known(policy) || policy == 6) return SYSCALL_FAULT_(EINVAL);
    bool realtime = policy == 1 || policy == 2;
    if (realtime ? requested < 1 || requested > 99 : requested != 0) return SYSCALL_FAULT_(EINVAL);
    if (!scheduler_query_is_current(pid))
    {
        // Never resolve namespace-local IDs against the global task registry.
        if (linux_process_scope(get_current_task()->parent_group)) return SYSCALL_FAULT_(ESRCH);
        return SYSCALL_FAULT_(scheduler_affinity_target_exists(pid) ? EPERM : ESRCH);
    }
    // Every current task uses the normal EEVDF policy. A successful OTHER/0
    // request is an idempotent operation; no real-time guarantees are claimed.
    if (realtime) return SYSCALL_FAULT_(EPERM);
    if (policy != 0) return SYSCALL_FAULT_(EOPNOTSUPP);
    return 0;
}

sys_(sched_getparam, int pid, int *priority)
{
    if (pid < 0) return SYSCALL_FAULT_(EINVAL);
    if (!scheduler_query_is_current(pid)) return SYSCALL_FAULT_(ESRCH);
    int normal_priority = 0;
    if (!copy_to_user_pagedir(current_user_pagedir(), priority, &normal_priority, sizeof(normal_priority)))
        return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(sched_getscheduler, int pid)
{
    if (pid < 0) return SYSCALL_FAULT_(EINVAL);
    return scheduler_query_is_current(pid) ? 0 : SYSCALL_FAULT_(ESRCH); // SCHED_OTHER.
}

sys_(getpriority, int which, int who)
{
    if (which < LINUX_PRIO_PROCESS || which > LINUX_PRIO_USER || who < 0) return SYSCALL_FAULT_(EINVAL);

    tcb_t task = get_current_task();
    pcb_t caller = task != NULL ? task->parent_group : NULL;
    if (caller == NULL || pcb_group_queue == NULL) return SYSCALL_FAULT_(ESRCH);
    const auto *observer = linux_process_scope(caller);

    spin_lock(&pcb_group_queue->lock);
    bool found = linux_priority_has_visible_target_locked(caller, observer, which, who);
    spin_unlock(&pcb_group_queue->lock);
    if (!found) return SYSCALL_FAULT_(ESRCH);

    // XJ380 does not yet store a Linux nice value in the PCB. Keep the ABI
    // stable with the default nice value (0), encoded as 20 by getpriority.
    return 20;
}

sys_(setpriority, int which, int who, int nice_value)
{
    if (which < LINUX_PRIO_PROCESS || which > LINUX_PRIO_USER || who < 0 || nice_value < -20 || nice_value > 19)
        return SYSCALL_FAULT_(EINVAL);

    tcb_t task = get_current_task();
    pcb_t caller = task != NULL ? task->parent_group : NULL;
    if (caller == NULL || pcb_group_queue == NULL) return SYSCALL_FAULT_(ESRCH);
    const auto *observer = linux_process_scope(caller);

    spin_lock(&pcb_group_queue->lock);
    bool found = linux_priority_has_visible_target_locked(caller, observer, which, who);
    spin_unlock(&pcb_group_queue->lock);
    if (!found) return SYSCALL_FAULT_(ESRCH);

    // Accept the Linux ABI request while retaining the existing scheduler
    // policy. A future PCB nice field can replace this compatibility no-op.
    (void)nice_value;
    return 0;
}


sys_(stat, char *fn, struct stat *buf)
{
    if (unlikely(fn == NULL || buf == NULL)) return SYSCALL_FAULT_(EINVAL);

    char *user_path = NULL;
    int ret = copy_string_from_user(&user_path, fn, USER_PATH_MAX);
    if (ret < 0) return SYSCALL_FAULT_((int)-ret);

    struct stat kstat;
    uint64_t stat_ret = *user_path ? stat_path_at(AT_FDCWD, user_path, true, &kstat) : SYSCALL_FAULT_(ENOENT);
    free(user_path);
    if ((int64_t)stat_ret < 0) return stat_ret;
    return copy_stat_to_user(buf, &kstat);
}


sys_(arch_prctl, uint64_t code, uint64_t addr)
{
    tcb_t thread = get_current_task();
    switch (code)
    {
    case ARCH_SET_FS:
        if (addr != 0 && check_user_overflow(addr, 1)) return SYSCALL_FAULT_(EINVAL);
        // A selector reload must not replace a native EPF thread's FS base.
        thread->fs = 0;
        thread->fs_base = addr;
        write_fsbase(thread->fs_base);
        break;
    case ARCH_SET_GS:
        if (addr != 0 && check_user_overflow(addr, 1)) return SYSCALL_FAULT_(EPERM);
        write_gsbase(addr);
        thread->user_gs_base = addr;
        break;
    case ARCH_GET_FS:
    case ARCH_GET_GS:
    {
        // Native xapi uses the return value. Linux writes to the caller's pointer.
        uint64_t base = code == ARCH_GET_GS ? read_gsbase() : thread->fs_base;
        if (!thread->parent_group || !thread->parent_group->linux_abi) return base;
        if (!addr || !copy_to_user_pagedir(current_user_pagedir(), reinterpret_cast<void *>(addr), &base, sizeof(base)))
            return SYSCALL_FAULT_(EFAULT);
        break;
    }
    default: return SYSCALL_FAULT;
    }
    return 0;
}

#define PR_SET_NAME 15
#define PR_GET_NAME 16
#define PR_GET_SECCOMP 21
#define PR_SET_SECCOMP 22
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39

#define SECCOMP_SET_MODE_STRICT 0
#define SECCOMP_SET_MODE_FILTER 1
#define SECCOMP_GET_ACTION_AVAIL 2

static uint64_t linux_seccomp_install(tcb_t task, uint64_t program_address)
{
    if (task == NULL || task->parent_group == NULL) return SYSCALL_FAULT_(ESRCH);
    if (program_address == 0) return SYSCALL_FAULT_(EFAULT);

    linux_sock_fprog program = {};
    page_directory_t *pagedir = current_user_pagedir();
    if (pagedir == NULL || !copy_from_user_pagedir(pagedir, &program,
                                                    reinterpret_cast<const void *>(program_address),
                                                    sizeof(program)))
    {
        return SYSCALL_FAULT_(EFAULT);
    }
    if (program.len == 0 || program.len > 4096) return SYSCALL_FAULT_(EINVAL);
    // Feature probes pass an unreadable descriptor before setting NNP. Read
    // and validate the header first; only authorized callers can load BPF.
    if (!__atomic_load_n(&task->linux_no_new_privs, __ATOMIC_ACQUIRE)) return SYSCALL_FAULT_(EACCES);
    if (program.filter == NULL) return SYSCALL_FAULT_(EINVAL);

    size_t bytes = size_t(program.len) * sizeof(linux_sock_filter);
    auto *instructions = static_cast<linux_sock_filter *>(malloc(bytes));
    if (instructions == NULL) return SYSCALL_FAULT_(ENOMEM);
    if (!copy_from_user_pagedir(pagedir, instructions, program.filter, bytes))
    {
        free(instructions);
        return SYSCALL_FAULT_(EFAULT);
    }

    int error = 0;
    linux_seccomp_filter *filter = seccomp_filter_create(instructions, program.len, task->linux_seccomp, &error);
    free(instructions);
    if (filter == NULL) return static_cast<uint64_t>(error);

    linux_seccomp_filter *previous = task->linux_seccomp;
    task->linux_seccomp = filter;
    __atomic_add_fetch(&task->linux_seccomp_filters, size_t(1), __ATOMIC_RELEASE);
    seccomp_filter_unref(previous);
    return 0;
}

sys_(seccomp, uint32_t operation, uint32_t flags, uint64_t arguments)
{
    tcb_t task = get_current_task();
    if (operation == SECCOMP_SET_MODE_FILTER)
    {
        // Flag validation precedes the program copy. EFAULT on a null TSYNC
        // probe would advertise synchronization that we cannot provide once
        // siblings exist. Let Linux callers install filters per thread.
        if (flags != 0) return SYSCALL_FAULT_(EINVAL);
        return linux_seccomp_install(task, arguments);
    }
    if (operation == SECCOMP_GET_ACTION_AVAIL)
    {
        if (flags != 0) return SYSCALL_FAULT_(EINVAL);
        uint32_t action = 0;
        if (arguments == 0 ||
            !copy_from_user_pagedir(current_user_pagedir(), &action,
                                    reinterpret_cast<const void *>(arguments), sizeof(action)))
            return SYSCALL_FAULT_(EFAULT);
        return seccomp_action_available(action) ? 0 : SYSCALL_FAULT_(EOPNOTSUPP);
    }
    if (operation == SECCOMP_SET_MODE_STRICT) return SYSCALL_FAULT_(EOPNOTSUPP);
    return SYSCALL_FAULT_(EINVAL);
}

sys_(prctl, int option, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a4; (void)a5;
    tcb_t task = get_current_task();
    switch (option) {
    case PR_SET_NO_NEW_PRIVS:
        if (task == NULL) return SYSCALL_FAULT_(ESRCH);
        if (a2 != 1) return SYSCALL_FAULT_(EINVAL);
        __atomic_store_n(&task->linux_no_new_privs, true, __ATOMIC_RELEASE);
        return 0;
    case PR_GET_NO_NEW_PRIVS:
        if (task == NULL) return SYSCALL_FAULT_(ESRCH);
        return __atomic_load_n(&task->linux_no_new_privs, __ATOMIC_ACQUIRE) ? 1 : 0;
    case PR_GET_SECCOMP:
        if (task == NULL) return SYSCALL_FAULT_(ESRCH);
        return task->linux_seccomp != NULL ? 2 : 0;
    case PR_SET_SECCOMP:
        if (a2 == 1) return SYSCALL_FAULT_(EOPNOTSUPP);
        if (a2 != 2) return SYSCALL_FAULT_(EINVAL);
        return linux_seccomp_install(task, a3);
    case PR_SET_NAME:
        if (task == NULL) return SYSCALL_FAULT_(ESRCH);
        if (a2 == 0) return SYSCALL_FAULT_(EFAULT);
        {
            page_directory_t *pagedir = current_user_pagedir();
            char name[32] = {};
            size_t limit = task->parent_group != NULL && task->parent_group->linux_abi ? 15 : sizeof(name) - 1;
            size_t length = 0;
            for (; length < limit; ++length)
            {
                if (!copy_from_user_pagedir(pagedir, name + length, (const char *)a2 + length, 1))
                    return SYSCALL_FAULT_(EFAULT);
                if (name[length] == '\0') break;
            }
            name[limit] = '\0';
            strncpy(task->name, name, sizeof(task->name) - 1);
            if (task->parent_group != NULL && !task->parent_group->linux_abi)
                strncpy(task->parent_group->name, name, sizeof(task->parent_group->name) - 1);
        }
        return 0;
    case PR_GET_NAME:
        if (task == NULL) return SYSCALL_FAULT_(ESRCH);
        if (a2 == 0) return SYSCALL_FAULT_(EFAULT);
        {
            page_directory_t *pagedir = current_user_pagedir();
            size_t length = task->parent_group != NULL && task->parent_group->linux_abi ? 16 : sizeof(task->name);
            if (!copy_to_user_pagedir(pagedir, (void *)a2, task->name, length))
                return SYSCALL_FAULT_(EFAULT);
        }
        return 0;
    default:
        return SYSCALL_FAULT_(EINVAL);
    }
}

sys_(yield)
{
    scheduler_yield();
    return 0;
}

sys_(uname, struct utsname *utsname)
{
    if (unlikely(utsname == NULL)) return SYSCALL_FAULT_(EINVAL);
    struct utsname kname;
    memset(&kname, 0, sizeof(kname));
    tcb_t task = get_current_task();
    bool linux_abi = task && task->parent_group && task->parent_group->linux_abi;
    const char *sysname = linux_abi ? "Linux" : KN_NAME;
    char machine[] = "x86_64";
    // Static glibc checks the numeric Linux release before entering main.
    // This is a compatibility identity, separate from the native OS version.
    const char *release = linux_abi ? "3.2.0-xj380" : "2.1.0";
    char version[] = OS_VERSION;
    strncpy(kname.sysname, sysname, sizeof(kname.sysname) - 1);
    memcpy(kname.nodename, "localhost", 10);
    strncpy(kname.release, release, sizeof(kname.release) - 1);
    memcpy(kname.version, version, sizeof(version));
    memcpy(kname.machine, machine, sizeof(machine));
    if (!copy_to_user_pagedir(current_user_pagedir(), utsname, &kname, sizeof(kname))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}
void scheduler_nano_sleep(uint64_t nano) {
    scheduler_sleep_ns(nano);
}

static uint64_t clock_now_ns_for_sleep(int clockid)
{
    switch (clockid)
    {
    case 0:
        return realtime_ns();
    case 1:
    case 4:
    case 6:
    case 7:
        return bootNanoTime();
    default:
        return UINT64_MAX;
    }
}

static uint64_t timespec_to_ns_checked(const struct timespec *ts, bool *ok)
{
    if (ok != NULL) *ok = false;
    if (ts == NULL) return 0;
    if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L) return 0;
    if ((uint64_t)ts->tv_sec > (UINT64_MAX - (uint64_t)ts->tv_nsec) / 1000000000ULL) return 0;
    if (ok != NULL) *ok = true;
    return (uint64_t)ts->tv_sec * 1000000000ULL + (uint64_t)ts->tv_nsec;
}

sys_(nano_sleep, void *time_handle)
{
    struct timespec k_req;
    if (unlikely(time_handle == NULL)) return SYSCALL_FAULT_(EINVAL);
    if (!copy_from_user_pagedir(get_current_task()->parent_group->pagedir, &k_req, time_handle, sizeof(k_req)))
    {
        return SYSCALL_FAULT_(EFAULT);
    }
    bool ok = false;
    uint64_t nsec = timespec_to_ns_checked(&k_req, &ok);
    if (!ok) return SYSCALL_FAULT_(EINVAL);
    scheduler_nano_sleep(nsec);
    return 0;
}

sys_(clock_nanosleep, int clockid, int flags, const struct timespec *request, struct timespec *remain)
{
    (void)remain;
    constexpr int TIMER_ABSTIME = 1;
    if (request == NULL) return SYSCALL_FAULT_(EFAULT);
    if ((flags & ~TIMER_ABSTIME) != 0) return SYSCALL_FAULT_(EINVAL);

    uint64_t now = clock_now_ns_for_sleep(clockid);
    if (now == UINT64_MAX) return SYSCALL_FAULT_(EINVAL);

    struct timespec k_req;
    if (!copy_from_user_pagedir(current_user_pagedir(), &k_req, request, sizeof(k_req)))
        return SYSCALL_FAULT_(EFAULT);

    bool ok = false;
    uint64_t target_or_delta = timespec_to_ns_checked(&k_req, &ok);
    if (!ok) return SYSCALL_FAULT_(EINVAL);

    uint64_t sleep_ns = target_or_delta;
    if (flags & TIMER_ABSTIME) sleep_ns = target_or_delta > now ? target_or_delta - now : 0;
    scheduler_nano_sleep(sleep_ns);
    return 0;
}

sys_(ioctl, int fd, int options, void *arg2)
{
    pcb_t process = get_current_task()->parent_group;
    if (process != NULL && process->linux_abi)
    {
        // write_serial_fmt("[busybox-debug] sys_ioctl fd=%d req=0x%x arg=0x%llx\n",
        //                  fd,
        //                  options,
        //                  (unsigned long long)(uintptr_t)arg2);
    }
    if (unlikely(fd < 0)) return SYSCALL_FAULT_(EINVAL);
    FdOperation descriptor_pin;
    int descriptor_error = descriptor_pin.acquire(fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *handle = descriptor_pin.get();
    if (handle == NULL) return SYSCALL_FAULT_(EBADF);

    // The terminal stores a global foreground group. Space-local group
    // numbers must not be interpreted as global selectors on its behalf.
    if (linux_process_scope(process) && (options == TIOCGPGRP || options == TIOCSPGRP || options == TIOCGSID))
        return SYSCALL_FAULT_(EOPNOTSUPP);
    if (socket_check_scope(handle->node) < 0) return SYSCALL_FAULT_(EACCES);

    if (gfx_render_is_file(handle->node)) return gfx_render_ioctl(handle->node, uint32_t(options), arg2);

    size_t arg_size = ioctl_arg_size(options);
    size_t user_arg_size = arg_size;
    if (process != NULL && process->linux_abi &&
        (options == TCGETS || options == TCSETS || options == TCSETSW || options == TCSETSF))
    {
        // Linux x86-64 TCGETS/TCSETS carry 19 control bytes (36 bytes total).
        // Keep the native kernel buffer and ABI; never copy its extra bytes to
        // a Linux caller, or read beyond a Linux caller's input structure.
        static_assert(__builtin_offsetof(struct termios, c_cc) == 17 && NCCS >= 19, "termios prefix ABI");
        user_arg_size = 36;
    }
    void *karg = arg2;
    if (arg_size > 0)
    {
        if (arg2 == NULL) return SYSCALL_FAULT_(EFAULT);
        karg = calloc(1, arg_size);
        if (karg == NULL) return SYSCALL_FAULT_(ENOMEM);
        if (ioctl_reads_user(options) && !copy_from_user_pagedir(current_user_pagedir(), karg, arg2, user_arg_size))
        {
            free(karg);
            return SYSCALL_FAULT_(EFAULT);
        }
    }
    else if (arg2 == NULL)
    {
        karg = NULL;
    }

    // libuv opens child stdout/stderr pipes with FIONBIO, just as it does
    // sockets. O_NONBLOCK belongs to the pinned open-file description.
    if (options == FIONBIO)
    {
        int nonblock = 0;
        if (karg == NULL)
        {
            return SYSCALL_FAULT_(EFAULT);
        }
        nonblock = *(int *)karg;
        int flag_error = descriptor_pin.set_status_flags(O_NONBLOCK, nonblock ? O_NONBLOCK : 0);
        if (flag_error)
        {
            if (arg_size > 0) free(karg);
            return SYSCALL_FAULT_(-flag_error);
        }
        int ret = 0;
        if (handle->node->type & file_socket)
        {
            if (nonblock) handle->node->flags |= O_NONBLOCK;
            else handle->node->flags &= ~O_NONBLOCK;
            ret = socket_apply_flags(handle->node, handle->node->flags);
        }
        if (arg_size > 0) free(karg);
        if (trace_xbps_task())
        {
            write_serial_fmt("[DEBUG-xbps-syscall] ioctl FIONBIO fd=%d value=%d flags=0x%llx ret=%d\n",
                             fd,
                             nonblock,
                             (unsigned long long)handle->node->flags,
                             ret);
        }
        return ret < 0 ? SYSCALL_FAULT_(-ret) : 0;
    }

    int ret = vfs_ioctl(handle->node, options, karg);
    if (ret == EOK && arg_size > 0 && ioctl_writes_user(options) &&
        !copy_to_user_pagedir(current_user_pagedir(), arg2, karg, user_arg_size))
    {
        free(karg);
        return SYSCALL_FAULT_(EFAULT);
    }
    if (arg_size > 0) free(karg);
    if (process != NULL && process->linux_abi)
    {
        // write_serial_fmt("[busybox-debug] sys_ioctl ret=%d\n", ret);
    }
    return ret;
}

sys_(writev, int fd, struct iovec *iov, int iovcnt)
{
    if (unlikely(fd < 0)) return SYSCALL_FAULT_(EBADF);
    if (unlikely(iovcnt < 0 || (size_t)iovcnt > USER_IOV_MAX)) return SYSCALL_FAULT_(EINVAL);
    page_directory_t *pagedir = get_current_task()->parent_group->pagedir;
    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    if (iovcnt == 0) return 0;
    size_t iov_bytes = 0;
    if (iov == NULL || !checked_mul_size((size_t)iovcnt, sizeof(struct iovec), &iov_bytes) ||
        !user_range_mapped(current_user_pagedir(), iov, iov_bytes))
    {
        return SYSCALL_FAULT_(EFAULT);
    }
    FdPositionScope position;
    operation_error = position.acquire(operation);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (handle == NULL) return SYSCALL_FAULT_(EBADF);
    if (socket_unix_seqpacket(handle))
    {
        msghdr message = {};
        message.msg_iov = iov;
        message.msg_iovlen = size_t(iovcnt);
        return uint64_t(unix_message_send_user(handle, message, 0));
    }
    if (handle->node->type & file_socket)
    {
        size_t total = 0;
        for (int i = 0; i < iovcnt; i++)
        {
            struct iovec kiov;
            if (!copy_from_user_pagedir(pagedir, &kiov, &iov[i], sizeof(kiov)))
            {
                return total > 0 ? total : SYSCALL_FAULT_(EFAULT);
            }
            int64_t ret = write_from_user_buffer(handle, (const uint8_t *)kiov.iov_base, kiov.iov_len, true);
            if (ret < 0)
            {
                if (total > 0) return total;
                return SYSCALL_FAULT_((int)-ret);
            }
            if (!checked_add_size(total, (size_t)ret, &total)) return SYSCALL_FAULT_(EINVAL);
            if ((size_t)ret < kiov.iov_len) break;
        }
        return total;
    }
    size_t          total  = 0;
    for (int i = 0; i < iovcnt; i++)
    {
        struct iovec kiov;
        if (!copy_from_user_pagedir(pagedir, &kiov, &iov[i], sizeof(kiov)))
        {
            return total > 0 ? total : SYSCALL_FAULT_(EFAULT);
        }
        int64_t status = write_from_user_buffer(handle, (const uint8_t *)kiov.iov_base, kiov.iov_len, false);
        if (status < 0) return total > 0 ? total : SYSCALL_FAULT_((int)-status);
        if (!checked_add_size(total, (size_t)status, &total)) return SYSCALL_FAULT_(EINVAL);
        if ((size_t)status < kiov.iov_len) break;
    }
    return total;
}

sys_(readv, int fd, struct iovec *iov, int iovcnt0)
{
    if (unlikely(fd < 0 || iov == NULL)) return SYSCALL_FAULT_(EINVAL);
    if (unlikely(iovcnt0 < 0 || (size_t)iovcnt0 > USER_IOV_MAX)) return SYSCALL_FAULT_(EINVAL);
    if (iovcnt0 == 0) return 0;
    size_t          iovcnt = (size_t)iovcnt0;
    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    FdPositionScope position;
    operation_error = position.acquire(operation);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (handle == NULL) return SYSCALL_FAULT_(EBADF);
    if (socket_unix_seqpacket(handle))
    {
        msghdr message = {};
        message.msg_iov = iov;
        message.msg_iovlen = iovcnt;
        return uint64_t(unix_message_receive_user(handle, message, NULL, 0));
    }

    size_t iov_bytes = 0;
    if (!checked_mul_size(iovcnt, sizeof(struct iovec), &iov_bytes)) return SYSCALL_FAULT_(EFAULT);
    struct iovec *kiov = (struct iovec *)malloc(iov_bytes);
    if (kiov == NULL) return SYSCALL_FAULT_(ENOMEM);
    if (!copy_from_user_pagedir(current_user_pagedir(), kiov, iov, iov_bytes))
    {
        free(kiov);
        return SYSCALL_FAULT_(EFAULT);
    }

    size_t total = 0;
    for (size_t i = 0; i < iovcnt; i++)
    {
        if (kiov[i].iov_len == 0) continue;
        uint64_t ret = read_from_handle(handle, (uint8_t *)kiov[i].iov_base, kiov[i].iov_len);
        if ((int64_t)ret < 0)
        {
            free(kiov);
            return total > 0 ? total : ret;
        }
        if (!checked_add_size(total, (size_t)ret, &total))
        {
            free(kiov);
            return SYSCALL_FAULT_(EINVAL);
        }
        if ((size_t)ret < kiov[i].iov_len) break;
    }

    free(kiov);
    return total;
}
static bool mapped_page_intersects(page_directory_t *pagedir, uint64_t start, uint64_t length,
                                   uint64_t *occupied = NULL)
{
    if (pagedir == NULL || length == 0) return true;
    if (length > uint64_t(-1) - start) return true;
    uint64_t mapped = 0;
    return page_table_next_mapped(pagedir, start, start + length, occupied ? occupied : &mapped);
}

static bool map_zero_user_range(page_directory_t *pagedir, uint64_t start, uint64_t length, uint64_t flags)
{
    if (pagedir == NULL) return false;

    for (uint64_t page = start; page < start + length; page += PAGE_SIZE) {
        uint64_t frame = alloc_frames(1);
        if (frame == 0) {
            unmap_page_range(pagedir, start, page - start);
            return false;
        }
        memset(phys_to_virt(frame), 0, PAGE_SIZE);
        page_map_to(pagedir, page, frame, flags | PTE_FRAME_ALLOCATED);
    }
    return true;
}

static bool user_range_available(pcb_t process, uint64_t start, uint64_t length, uint64_t *occupied = NULL)
{
    if (process == NULL || process->pagedir == NULL) return false;
    if (check_user_overflow(start, length)) return false;
    if (vma_find_intersection(&process->vma_manager, start, start + length)) return false;
    if (mapped_page_intersects(process->pagedir, start, length, occupied)) return false;
    return true;
}

static uint64_t find_user_mmap_range(pcb_t process, uint64_t hint, uint64_t length)
{
    if (process == NULL || process->pagedir == NULL || length == 0) return 0;

    uint64_t start_addr = hint >= PAGE_SIZE ? (hint & PAGE_MASK) : USER_MMAP_START;
    if (start_addr >= USER_BRK_START || length > USER_BRK_START - start_addr) return 0;

    uint64_t limit = USER_BRK_START - length;
    while (start_addr <= limit)
    {
        // ELF segments are also VMAs. Skip an occupied interval as a whole;
        // V8 asks for a large code reservation near its executable image.
        vma_t *overlap = vma_find_intersection(&process->vma_manager, start_addr, start_addr + length);
        if (overlap)
        {
            if (!align_up_u64(overlap->vm_end, PAGE_SIZE, &start_addr)) return 0;
            continue;
        }
        uint64_t occupied = 0;
        if (user_range_available(process, start_addr, length, &occupied)) return start_addr;
        // Some native/loader pages have no VMA. Every candidate up to this
        // conflicting page still overlaps it; retry after the page rather
        // than scanning each preceding 4 KiB candidate of a TB-sized request.
        if (occupied < start_addr || occupied > uint64_t(-1) - PAGE_SIZE) return 0;
        start_addr = occupied + PAGE_SIZE;
    }

    return 0;
}

static uint64_t prot_to_pte_flags(uint64_t prot)
{
    uint64_t flags = PTE_USER;
    if (prot != PROT_NONE) {
        flags |= PTE_PRESENT;
        if (prot & PROT_WRITE) flags |= PTE_WRITEABLE;
        if (!(prot & PROT_EXEC)) flags |= PTE_NO_EXECUTE;
    }
    return flags;
}

static void update_lazy_pte_flags(pcb_t process, uint64_t start, uint64_t end, uint64_t pte_flags)
{
    if (process == NULL || process->virt_queue == NULL) return;

    while (true) {
        mm_virtual_page_t old;
        memset(&old, 0, sizeof(old));
        bool found = false;
        spin_lock(&process->virt_queue->lock);
        queue_foreach(process->virt_queue, node)
        {
            mm_virtual_page_t *candidate = (mm_virtual_page_t *)node->data;
            if (candidate == NULL) continue;

            uint64_t vpage_start = candidate->start;
            uint64_t vpage_end   = candidate->start + candidate->count * PAGE_SIZE;
            if (vpage_end > start && vpage_start < end && candidate->pte_flags != pte_flags) {
                old = *candidate;
                found = true;
                break;
            }
        }
        spin_unlock(&process->virt_queue->lock);

        if (!found) break;

        uint64_t vpage_start = old.start;
        uint64_t vpage_end   = old.start + old.count * PAGE_SIZE;

        uint64_t overlap_start = max(vpage_start, start);
        uint64_t overlap_end   = min(vpage_end, end);
        if (overlap_start == vpage_start && overlap_end == vpage_end) {
            mm_virtual_page_t *removed = (mm_virtual_page_t *)queue_remove_at(process->virt_queue, old.index);
            if (removed == NULL) continue;
            removed->pte_flags = pte_flags;
            removed->index = queue_enqueue(process->virt_queue, removed);
            continue;
        }

        mm_virtual_page_t *removed = (mm_virtual_page_t *)queue_remove_at(process->virt_queue, old.index);
        if (removed == NULL) continue;
        free(removed);

        if (vpage_start < overlap_start) {
            mm_virtual_page_t *left = (mm_virtual_page_t *)malloc(sizeof(mm_virtual_page_t));
            if (left != NULL) {
                *left = old;
                left->start = vpage_start;
                left->count = (overlap_start - vpage_start) / PAGE_SIZE;
                left->index = queue_enqueue(process->virt_queue, left);
            }
        }

        mm_virtual_page_t *middle = (mm_virtual_page_t *)malloc(sizeof(mm_virtual_page_t));
        if (middle != NULL) {
            *middle = old;
            middle->start = overlap_start;
            middle->count = (overlap_end - overlap_start) / PAGE_SIZE;
            middle->pte_flags = pte_flags;
            middle->index = queue_enqueue(process->virt_queue, middle);
        }

        if (overlap_end < vpage_end) {
            mm_virtual_page_t *right = (mm_virtual_page_t *)malloc(sizeof(mm_virtual_page_t));
            if (right != NULL) {
                *right = old;
                right->start = overlap_end;
                right->count = (vpage_end - overlap_end) / PAGE_SIZE;
                right->index = queue_enqueue(process->virt_queue, right);
            }
        }
    }
}

static bool heap_growth_range_available(pcb_t process, uint64_t start, uint64_t end)
{
    if (process == NULL || start >= end) return true;

    vma_t *vma = process->vma_manager.vma_list;
    while (vma != NULL)
    {
        if (!(end <= vma->vm_start || start >= vma->vm_end)) return false;
        vma = vma->vm_next;
    }
    return !mapped_page_intersects(process->pagedir, start, end - start);
}

static vma_t *heap_vma_at_end(pcb_t process, uint64_t end)
{
    if (process == NULL) return NULL;

    vma_t *vma = process->vma_manager.vma_list;
    while (vma != NULL)
    {
        if (vma->vm_end == end && vma->vm_type == VMA_TYPE_ANON &&
            vma->vm_name != NULL && strcmp(vma->vm_name, "[heap]") == 0 &&
            (vma->vm_flags & (VMA_READ | VMA_WRITE | VMA_ANON)) == (VMA_READ | VMA_WRITE | VMA_ANON))
        {
            return vma;
        }
        vma = vma->vm_next;
    }

    return NULL;
}

static bool heap_insert_range(pcb_t process, uint64_t start, uint64_t end)
{
    if (process == NULL || start >= end) return true;

    vma_t *tail = heap_vma_at_end(process, start);
    if (tail != NULL)
    {
        tail->vm_end = end;
        process->vma_manager.vm_used += end - start;
        return true;
    }

    vma_t *heap_vma = vma_alloc();
    if (heap_vma == NULL) return false;

    heap_vma->vm_start = start;
    heap_vma->vm_end = end;
    heap_vma->vm_flags = VMA_READ | VMA_WRITE | VMA_ANON;
    heap_vma->vm_type = VMA_TYPE_ANON;
    heap_vma->vm_name = strdup("[heap]");
    if (heap_vma->vm_name == NULL || vma_insert(&process->vma_manager, heap_vma) != 0) {
        vma_free(heap_vma);
        return false;
    }
    return true;
}

static uint64_t linux_data_bytes_in_range(pcb_t process, uint64_t start, uint64_t end)
{
    if (process == NULL || end <= start) return 0;

    uint64_t total = 0;
    for (vma_t *vma = process->vma_manager.vma_list; vma != NULL; vma = vma->vm_next)
    {
        if (!(vma->vm_flags & VMA_WRITE) || (vma->vm_flags & (VMA_SHARED | VMA_FILE_SHARED | VMA_INITIAL_STACK)))
            continue;
        uint64_t overlap_start = vma->vm_start > start ? vma->vm_start : start;
        uint64_t overlap_end = vma->vm_end < end ? vma->vm_end : end;
        if (overlap_end <= overlap_start) continue;
        uint64_t bytes = overlap_end - overlap_start;
        if (bytes > UINT64_MAX - total) return UINT64_MAX;
        total += bytes;
    }
    return total;
}

static bool linux_data_limit_allows(pcb_t process, uint64_t addition, uint64_t removal)
{
    if (process == NULL || !process->linux_rlimit_data_initialized ||
        process->linux_rlimit_data_current == UINT64_MAX) return true;
    if (addition <= removal) return true;

    uint64_t used = linux_data_bytes_in_range(process, 0, UINT64_MAX);
    if (removal > used) return false;
    uint64_t retained = used - removal;
    if (retained > process->linux_rlimit_data_current) return false;
    return addition - removal <= process->linux_rlimit_data_current - retained;
}

static struct rlimit linux_data_limit_current(pcb_t process)
{
    if (process == NULL || !process->linux_rlimit_data_initialized)
        return {UINT64_MAX, UINT64_MAX};
    return {process->linux_rlimit_data_current, process->linux_rlimit_data_max};
}

static void linux_mprotect_diagnostic(pcb_t process, const char *reason, uint64_t start, uint64_t end,
                                      uint64_t cursor, uint64_t previous_end, uint64_t next_start,
                                      uint64_t data_addition, uint64_t data_used)
{
    if (process == NULL || !process->linux_abi) return;
    uint64_t data_limit = process->linux_rlimit_data_initialized ? process->linux_rlimit_data_current : UINT64_MAX;
    write_serial_fmt("[linux-mprotect] pid=%d reason=%s range=[0x%llx,0x%llx) cursor=0x%llx "
                     "previous_end=0x%llx next_start=0x%llx data_addition=0x%llx data_used=0x%llx "
                     "data_limit=0x%llx\n",
                     process->pid, reason, (unsigned long long)start, (unsigned long long)end,
                     (unsigned long long)cursor, (unsigned long long)previous_end,
                     (unsigned long long)next_start, (unsigned long long)data_addition,
                     (unsigned long long)data_used,
                     (unsigned long long)data_limit);
}

uint64_t sys_brk(uint64_t brk) {
    pcb_t process = get_current_task()->parent_group;
    MmOperationScope operation;

    // Linux 语义里 brk(0) 用来查询当前 program break，不能返回堆起点。
    if (!brk) {
        return process->brk_current;
    }

    // 用户堆只能在装载器预留的 brk 区间里伸缩，越界时保持原 break 不变。
    if (brk < process->brk_start || brk > process->brk_end) {
        return process->brk_current;
    }

    if (brk == process->brk_current) {
        return process->brk_current;
    }

    uint64_t old_map_end = process->brk_start;
    uint64_t new_map_end = process->brk_start;
    if (process->brk_current > process->brk_start &&
        !align_up_u64(process->brk_current, PAGE_SIZE, &old_map_end))
        return process->brk_current;
    if (brk > process->brk_start && !align_up_u64(brk, PAGE_SIZE, &new_map_end)) return process->brk_current;

    if (new_map_end > old_map_end) {
        if (!heap_growth_range_available(process, old_map_end, new_map_end)) {
            return process->brk_current;
        }
        if (!linux_data_limit_allows(process, new_map_end - old_map_end, 0))
            return process->brk_current;

        if (!heap_insert_range(process, old_map_end, new_map_end)) {
            return process->brk_current;
        }

        if (!lazy_infoalloc(process, old_map_end, new_map_end - old_map_end,
                            PTE_USER | PTE_PRESENT | PTE_WRITEABLE | PTE_NO_EXECUTE, 0))
        {
            vma_unmap_range(&process->vma_manager, old_map_end, new_map_end);
            return process->brk_current;
        }
    }
    else if (new_map_end < old_map_end) {
        vma_unmap_range(&process->vma_manager, new_map_end, old_map_end);
        unmap_virtual_page(process, new_map_end, old_map_end - new_map_end);
        unmap_page_range(get_current_directory(), new_map_end, old_map_end - new_map_end);
    }

    process->brk_current = brk;

    return process->brk_current;
}

sys_(mmap, uint64_t addr, size_t length, uint64_t prot, uint64_t flags, int fd,
         uint64_t offset) {

    constexpr uint64_t linux_map_fixed_noreplace = 0x100000;
    const bool no_replace = flags & linux_map_fixed_noreplace;
    const bool fixed = no_replace || (flags & MAP_FIXED);
    if (fixed && (addr & (PAGE_SIZE - 1))) return SYSCALL_FAULT_(EINVAL);
    addr = addr & (~(PAGE_SIZE - 1));

    uint64_t aligned_len = 0;
    if (!align_up_u64(length, PAGE_SIZE, &aligned_len)) { return SYSCALL_FAULT_(EINVAL); }

    if (aligned_len == 0) { return SYSCALL_FAULT_(EINVAL); }
    pcb_t process = get_current_task()->parent_group;

    page_directory_t *pagedir = process->pagedir;
    vma_manager_t *mgr        = &process->vma_manager;
    uint64_t       start_addr = 0;
    uint64_t       end_addr   = 0;
    if (fixed) {
        if (!addr) return SYSCALL_FAULT_(EINVAL);

        // Four-level x86-64 Linux leaves the last page below the canonical
        // boundary unmapped. Exact addresses may be above the mmap search window.
        constexpr uint64_t user_limit = (1ULL << 47) - PAGE_SIZE;
        if (addr >= user_limit || aligned_len > user_limit - addr) return SYSCALL_FAULT_(ENOMEM);
        start_addr = addr;
        end_addr = start_addr + aligned_len;
    } else if (addr) {
        // A non-fixed address is a placement hint, not a mandatory range.
        // Low executable-adjacent hints are valid; unusable hints fall back.
        if (addr >= USER_BRK_START || aligned_len > USER_BRK_START - addr ||
            check_user_overflow(addr, aligned_len)) addr = 0;
    }

    FdOperation mapping_descriptor;
    fd_file_handle *file_handle = NULL;
    if (!(flags & MAP_ANONYMOUS)) {
        int descriptor_error = mapping_descriptor.acquire(fd);
        if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
        file_handle = mapping_descriptor.get();
        if (file_handle == NULL || file_handle->node == NULL) return SYSCALL_FAULT_(EBADF);
        if (file_handle->node->type == file_dir) return SYSCALL_FAULT_(EACCES);
        if (memfile_is_node(file_handle->node) || tmpfs_is_memory_file(file_handle->node) ||
            (file_handle->node->type & ~(file_delete | file_unlinked)) == file_none)
        {
            if (file_handle->flags & O_PATH) return SYSCALL_FAULT_(EBADF);
            if ((file_handle->flags & O_ACCMODE) == O_WRONLY ||
                ((flags & MAP_SHARED) && (prot & PROT_WRITE) &&
                 (file_handle->flags & O_ACCMODE) != O_RDWR)) return SYSCALL_FAULT_(EACCES);
        }
    }

    mm_op_lock_acquire();

    // Choosing an address reads the mutable VMA list and mmap cursor. Keep
    // selection and publication in one preemptible memory-operation scope.
    if (no_replace)
    {
        // Check both lazy reservations and loader pages without VMAs. Hold
        // the same mutex through insertion so exactly one concurrent caller wins.
        if (!user_range_available(process, start_addr, aligned_len))
        {
            mm_op_lock_release();
            return SYSCALL_FAULT_(EEXIST);
        }
        // NOREPLACE takes precedence even when MAP_FIXED was also supplied.
        flags &= ~(linux_map_fixed_noreplace | MAP_FIXED);
    }
    else if (!fixed) {
        if (process->mmap_start < USER_MMAP_START || process->mmap_start >= USER_BRK_START)
            process->mmap_start = USER_MMAP_START;
        uint64_t search_start = addr ? addr : process->mmap_start;
        start_addr = find_user_mmap_range(process, search_start, aligned_len);
        if (!start_addr && search_start != USER_MMAP_START)
            start_addr = find_user_mmap_range(process, USER_MMAP_START, aligned_len);
        if (!start_addr) {
            mm_op_lock_release();
            return SYSCALL_FAULT_(ENOMEM);
        }
        end_addr = start_addr + aligned_len;
    }

    uint64_t data_addition = (prot & PROT_WRITE) && !(flags & MAP_SHARED) ? aligned_len : 0;
    uint64_t data_removal = (flags & MAP_FIXED) ?
        linux_data_bytes_in_range(process, start_addr, end_addr) : 0;
    if (!linux_data_limit_allows(process, data_addition, data_removal))
    {
        mm_op_lock_release();
        return SYSCALL_FAULT_(ENOMEM);
    }

    vma_t *vma = vma_alloc();
    if (!vma) {
        mm_op_lock_release();
        return SYSCALL_FAULT_(ENOMEM);
    }

    vma->vm_start = start_addr;
    vma->vm_end   = end_addr;
    vma->vm_flags = 0;

    if (prot & PROT_READ) vma->vm_flags |= VMA_READ;
    if (prot & PROT_WRITE) vma->vm_flags |= VMA_WRITE;
    if (prot & PROT_EXEC) vma->vm_flags |= VMA_EXEC;
    if (flags & MAP_SHARED) vma->vm_flags |= VMA_SHARED;
    if (file_handle && gfx_render_is_file(file_handle->node))
        vma->vm_flags |= VMA_MEMFILE | VMA_RENDER;
    else if (file_handle && (memfile_is_node(file_handle->node) || tmpfs_is_memory_file(file_handle->node)))
        vma->vm_flags |= VMA_MEMFILE;
    else if (file_handle && (file_handle->node->type & ~(file_delete | file_unlinked)) == file_none &&
             (flags & MAP_SHARED))
    {
        vma->vm_flags |= VMA_FILE_SHARED;
        if ((file_handle->flags & O_ACCMODE) == O_RDWR && !vfs_is_readonly(file_handle->node))
            vma->vm_flags |= VMA_FILE_MAYWRITE;
    }

    if (flags & MAP_ANONYMOUS) {
        vma->vm_type   = VMA_TYPE_ANON;
        vma->vm_flags |= VMA_ANON;
        vma->vm_fd     = -1;
    } else {
        vma->vm_type   = VMA_TYPE_FILE;
        vma->vm_fd     = fd;
        vma->vm_offset = (int64_t)offset;
    }
    // Even eager private copies must retain the inode while mapped. glibc
    // identifies already loaded DSOs by device/inode after closing their FD;
    // reusing an unlinked JNA inode can otherwise alias a later jemalloc load.
    if (file_handle && !(vma->vm_flags & VMA_MEMFILE) &&
        (file_handle->node->type & ~(file_delete | file_unlinked)) == file_none &&
        !vma_pin_file(vma, file_handle->node))
    {
        vma_free(vma);
        mm_op_lock_release();
        return SYSCALL_FAULT_(ENOMEM);
    }

    if (flags & MAP_FIXED) {
        if (vma_unmap_range(mgr, start_addr, end_addr) != 0) {
            vma_free(vma);
            mm_op_lock_release();
            return SYSCALL_FAULT_(ENOMEM);
        }
        unmap_virtual_page(process, start_addr, aligned_len);
        unmap_page_range(pagedir, start_addr, aligned_len);
    }

    if (vma_insert(mgr, vma) != 0) {
        vma_free(vma);
        mm_op_lock_release();
        return SYSCALL_FAULT_(ENOMEM);
    }

    if (!fixed && process->mmap_start < end_addr) process->mmap_start = end_addr;

    if (!(flags & MAP_ANONYMOUS)) {
        uint64_t ret = (uint64_t)vfs_map(file_handle->node, start_addr, aligned_len, prot, flags, offset);
        if (ret == 0 || ret >= (uint64_t)-4095)
        {
            // Failed file/device mappings must not leave a VMA reservation,
            // nor make an address-zero denial look like a successful mapping.
            vma_remove(mgr, vma);
            vma_free(vma);
            mm_op_lock_release();
            if (ret) return ret;
            return SYSCALL_FAULT_((file_handle->node->type & file_fbdev) ? EACCES : ENOMEM);
        }
        mm_op_lock_release();
        return ret;
    }

    uint64_t pt_flags = prot_to_pte_flags(prot);

    // MAP_FIXED replacement was already removed above. Keep anonymous
    // reservations lazy, including PROT_NONE code/guard reservations.
    if (!lazy_infoalloc(process, start_addr, aligned_len, pt_flags, flags & ~MAP_FIXED)) {
        vma_unmap_range(mgr, start_addr, end_addr);
        mm_op_lock_release();
        return SYSCALL_FAULT_(ENOMEM);
    }
    mm_op_lock_release();

    return start_addr;

    return addr;
}

sys_(madvise, uint64_t addr, size_t length, int advice)//掩饰一下啦
{
    if (length == 0) return 0;
    if ((addr & (PAGE_SIZE - 1)) != 0) return SYSCALL_FAULT_(EINVAL);

    uint64_t aligned_len = 0;
    if (!align_up_u64(length, PAGE_SIZE, &aligned_len)) return SYSCALL_FAULT_(EINVAL);
    if (check_user_overflow(addr, aligned_len)) return SYSCALL_FAULT_(EINVAL);

    constexpr int MADV_DONTNEED = 4;
    if (advice != MADV_DONTNEED) return 0;

    tcb_t task = get_current_task();
    pcb_t process = task != NULL ? task->parent_group : NULL;
    if (process == NULL || process->pagedir == NULL) return SYSCALL_FAULT_(EINVAL);

    uint64_t end = addr + aligned_len;
    vma_manager_t *mgr = &process->vma_manager;

    mm_op_lock_acquire();

    // Validate the whole request before changing page tables. File, shared,
    // and shared-memory mappings need their own backing-store semantics.
    uint64_t cursor = addr;
    while (cursor < end)
    {
        vma_t *vma = vma_find(mgr, cursor);
        if (vma == NULL)
        {
            mm_op_lock_release();
            return SYSCALL_FAULT_(ENOMEM);
        }
        if (vma->vm_type != VMA_TYPE_ANON || !(vma->vm_flags & VMA_ANON) ||
            (vma->vm_flags & VMA_SHARED))
        {
            mm_op_lock_release();
            return SYSCALL_FAULT_(EINVAL);
        }

        uint64_t next = MIN((uint64_t)vma->vm_end, end);
        if (next <= cursor)
        {
            mm_op_lock_release();
            return SYSCALL_FAULT_(EINVAL);
        }
        cursor = next;
    }

    // unmap_page_range owns and frees only PTE_FRAME_ALLOCATED frames. Refuse
    // unusual shared/huge entries instead of clearing someone else's mapping.
    uint64_t page = addr;
    while (page_table_next_mapped(process->pagedir, page, end, &page))
    {
        uint64_t page_flags = 0;
        if (page_table_get_flags(process->pagedir, page, &page_flags) &&
            ((page_flags & (PTE_USER | PTE_FRAME_ALLOCATED)) != (PTE_USER | PTE_FRAME_ALLOCATED) ||
             (page_flags & PTE_HUGE)))
        {
            mm_op_lock_release();
            return SYSCALL_FAULT_(EINVAL);
        }
        page += PAGE_SIZE;
    }

    // Recreate lazy reservations for resident pages before dropping their
    // frames. This preserves the VMA's current protection and makes the next
    // fault allocate a fresh zero-filled page. Unfaulted pages keep their
    // existing reservation and are not added again.
    cursor = addr;
    while (cursor < end)
    {
        vma_t *vma = vma_find(mgr, cursor);
        uint64_t vma_end = MIN((uint64_t)vma->vm_end, end);
        uint64_t prot = 0;
        if (vma->vm_flags & VMA_READ) prot |= PROT_READ;
        if (vma->vm_flags & VMA_WRITE) prot |= PROT_WRITE;
        if (vma->vm_flags & VMA_EXEC) prot |= PROT_EXEC;
        uint64_t lazy_flags = prot_to_pte_flags(prot);
        uint64_t run_start = 0;
        uint64_t run_end = 0;
        bool in_run = false;

        page = cursor;
        while (page_table_next_mapped(process->pagedir, page, vma_end, &page))
        {
            if (in_run && page != run_end)
            {
                if (!lazy_infoalloc(process, run_start, run_end - run_start, lazy_flags, 0))
                {
                    mm_op_lock_release();
                    return SYSCALL_FAULT_(ENOMEM);
                }
                in_run = false;
            }
            if (!in_run)
            {
                run_start = page;
                in_run = true;
            }
            run_end = page + PAGE_SIZE;
            page += PAGE_SIZE;
        }

        if (in_run && !lazy_infoalloc(process, run_start, run_end - run_start, lazy_flags, 0))
        {
            mm_op_lock_release();
            return SYSCALL_FAULT_(ENOMEM);
        }
        cursor = vma_end;
    }

    unmap_page_range(process->pagedir, addr, aligned_len);
    mm_op_lock_release();
    return 0;
}

sys_(msync, uint64_t addr, size_t length, int flags)
{
    constexpr int MS_ASYNC = 1, MS_INVALIDATE = 2, MS_SYNC = 4;
    if ((addr & (PAGE_SIZE - 1)) || (flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) ||
        ((flags & MS_ASYNC) && (flags & MS_SYNC))) return SYSCALL_FAULT_(EINVAL);
    // No background dirty-page flusher or invalidation protocol is promised.
    // Reject those modes explicitly instead of acknowledging unscheduled I/O.
    if (flags != MS_SYNC) return SYSCALL_FAULT_(EOPNOTSUPP);
    if (!length) return 0;
    uint64_t aligned_len = 0;
    if (!align_up_u64(length, PAGE_SIZE, &aligned_len) || check_user_overflow(addr, aligned_len))
        return SYSCALL_FAULT_(ENOMEM);
    pcb_t process = get_current_task()->parent_group;
    vma_manager_t *mgr = &process->vma_manager;
    uint64_t end = addr + aligned_len;
    mm_op_lock_acquire();
    // Validate complete VMA coverage before performing any storage operation.
    uint64_t cursor = addr;
    while (cursor < end)
    {
        vma_t *vma = vma_find(mgr, cursor);
        if (!vma || vma->vm_end <= cursor)
        {
            mm_op_lock_release();
            return SYSCALL_FAULT_(ENOMEM);
        }
        cursor = MIN(uint64_t(vma->vm_end), end);
    }
    cursor = addr;
    while (cursor < end)
    {
        vma_t *vma = vma_find(mgr, cursor);
        uint64_t next = MIN(uint64_t(vma->vm_end), end);
        if (vma->vm_flags & VMA_FILE_SHARED)
        {
            for (uint64_t page = cursor; page < next; page += PAGE_SIZE)
            {
                uint64_t pte_flags = 0;
                if (!page_table_get_flags(process->pagedir, page, &pte_flags) ||
                    (pte_flags & (PTE_PRESENT | PTE_SHARED_FRAME)) != (PTE_PRESENT | PTE_SHARED_FRAME) ||
                    (pte_flags & PTE_HUGE))
                {
                    mm_op_lock_release();
                    return SYSCALL_FAULT_(EOPNOTSUPP);
                }
                // The VM mutex retains the PTE's frame while the callback
                // takes the sleeping filesystem guard; no registry spin lock
                // is held during VFS/block I/O, and no FD is consulted here.
                uint64_t physical = translate_address(process->pagedir, page) & ~(PAGE_SIZE - 1);
                int error = shared_frame_writeback(physical);
                if (error)
                {
                    mm_op_lock_release();
                    return SYSCALL_FAULT_(-error);
                }
            }
        }
        cursor = next;
    }
    mm_op_lock_release();
    return 0;
}

sys_(mprotect, uint64_t addr, size_t length, uint64_t prot)
{
    if ((addr & (PAGE_SIZE - 1)) || (prot & ~uint64_t(7))) return SYSCALL_FAULT_(EINVAL);
    if (length == 0) return 0;

    addr = addr & (~(PAGE_SIZE - 1));
    uint64_t aligned_len = 0;
    if (!align_up_u64(length, PAGE_SIZE, &aligned_len)) return SYSCALL_FAULT_(EINVAL);
    if (check_user_overflow(addr, aligned_len)) return SYSCALL_FAULT_(EFAULT);

    uint64_t start = addr;
    uint64_t end   = addr + aligned_len;
    pcb_t process = get_current_task()->parent_group;
    vma_manager_t *mgr = &process->vma_manager;
    uint64_t pte_flags = prot_to_pte_flags(prot);

    mm_op_lock_acquire();

    uint64_t cursor = start;
    uint64_t data_addition = 0;
    while (cursor < end) {
        vma_t *vma = vma_find(mgr, cursor);
        if (vma == NULL) {
            uint64_t previous_end = 0;
            uint64_t next_start = UINT64_MAX;
            for (vma_t *candidate = mgr->vma_list; candidate != NULL; candidate = candidate->vm_next)
            {
                if (candidate->vm_end <= cursor) previous_end = candidate->vm_end;
                else
                {
                    next_start = candidate->vm_start;
                    break;
                }
            }
            mm_op_lock_release();
            linux_mprotect_diagnostic(process, "unmapped", start, end, cursor,
                                      previous_end, next_start, data_addition, 0);
            return SYSCALL_FAULT_(ENOMEM);
        }
        if ((vma->vm_flags & VMA_RENDER) && (prot & PROT_EXEC))
        {
            mm_op_lock_release();
            return SYSCALL_FAULT_(EACCES);
        }
        if ((vma->vm_flags & VMA_FILE_SHARED) &&
            (!prot || ((prot & PROT_WRITE) && !(vma->vm_flags & VMA_FILE_MAYWRITE))))
        {
            mm_op_lock_release();
            return SYSCALL_FAULT_(!prot ? EOPNOTSUPP : EACCES);
        }
        if ((prot & PROT_WRITE) &&
            !(vma->vm_flags & (VMA_SHARED | VMA_FILE_SHARED | VMA_INITIAL_STACK)) &&
            !(vma->vm_flags & VMA_WRITE))
        {
            uint64_t segment_end = vma->vm_end < end ? vma->vm_end : end;
            uint64_t bytes = segment_end - cursor;
            if (bytes > UINT64_MAX - data_addition) data_addition = UINT64_MAX;
            else data_addition += bytes;
        }
        cursor = vma->vm_end < end ? vma->vm_end : end;
    }
    if (!linux_data_limit_allows(process, data_addition, 0))
    {
        uint64_t data_used = linux_data_bytes_in_range(process, 0, UINT64_MAX);
        uint64_t data_limit = process->linux_rlimit_data_initialized ? process->linux_rlimit_data_current : UINT64_MAX;
        mm_op_lock_release();
        linux_mprotect_diagnostic(process, "data-limit", start, end, cursor,
                                  data_limit, UINT64_MAX, data_addition, data_used);
        return SYSCALL_FAULT_(ENOMEM);
    }

    // A boundary split can fail to allocate metadata or retain the file.
    // Prepare both boundaries before making any protection changes.
    vma_t *first = vma_find(mgr, start);
    if (first->vm_start < start && vma_split(first, start) != 0)
    {
        const uint64_t vma_start = first->vm_start;
        const uint64_t vma_end = first->vm_end;
        mm_op_lock_release();
        linux_mprotect_diagnostic(process, "split-start", start, end, start,
                                  vma_start, vma_end, data_addition, 0);
        return SYSCALL_FAULT_(ENOMEM);
    }
    vma_t *last = vma_find(mgr, end - 1);
    if (last->vm_end > end && vma_split(last, end) != 0)
    {
        const uint64_t vma_start = last->vm_start;
        const uint64_t vma_end = last->vm_end;
        mm_op_lock_release();
        linux_mprotect_diagnostic(process, "split-end", start, end, vma_start,
                                  vma_start, vma_end, data_addition, 0);
        return SYSCALL_FAULT_(ENOMEM);
    }

    // Detaching private executable pages can fail. Keep VMA and lazy
    // permissions unchanged until all retained pages can be updated.
    if (!page_table_update_flags_range(process->pagedir, start, end, pte_flags))
    {
        mm_op_lock_release();
        return SYSCALL_FAULT_(ENOMEM);
    }
    cursor = start;
    while (cursor < end) {
        vma_t *vma = vma_find(mgr, cursor);
        vma->vm_flags &= ~(VMA_READ | VMA_WRITE | VMA_EXEC);
        if (prot & PROT_READ) vma->vm_flags |= VMA_READ;
        if (prot & PROT_WRITE) vma->vm_flags |= VMA_WRITE;
        if (prot & PROT_EXEC) vma->vm_flags |= VMA_EXEC;
        cursor = vma->vm_end;
    }

    update_lazy_pte_flags(process, start, end, pte_flags);

    mm_op_lock_release();
    return 0;
}

sys_(munmap, uint64_t addr, size_t size) {
    if (size == 0) return 0;

    addr = addr & (~(PAGE_SIZE - 1));
    uint64_t aligned_size = 0;
    if (!align_up_u64(size, PAGE_SIZE, &aligned_size)) return SYSCALL_FAULT_(EINVAL);
    size = (size_t)aligned_size;

    if (check_user_overflow(addr, size)) { return -EFAULT; }

    uint64_t start = addr;
    uint64_t end   = addr + size;

    vma_manager_t *mgr = &get_current_task()->parent_group->vma_manager;
    // munmap must share mmap/mprotect/brk's gate: worker TLS teardown can
    // remove/free list nodes while another CPU selects or publishes a VMA.
    mm_op_lock_acquire();
    if (vma_unmap_range(mgr, start, end) != 0) {
        mm_op_lock_release();
        return SYSCALL_FAULT_(ENOMEM);
    }

    unmap_virtual_page(get_current_task()->parent_group, addr, size);
    unmap_page_range(get_current_directory(), addr, size);
    mm_op_lock_release();
    return 0;
}

sys_(mremap, uint64_t old_addr, uint64_t old_size, uint64_t new_size, uint64_t flags,
         uint64_t new_addr) {
    // Serialize source lookup and every resize/move with mmap, unmap and the
    // fork snapshot. Retaining a raw VMA pointer before this gate is unsafe.
    MmOperationScope operation;
    old_addr = old_addr & (~(PAGE_SIZE - 1));
    new_addr = new_addr & (~(PAGE_SIZE - 1));
    if (!align_up_u64(old_size, PAGE_SIZE, &old_size) ||
        !align_up_u64(new_size, PAGE_SIZE, &new_size))
    {
        return SYSCALL_FAULT_(EINVAL);
    }
    if (check_user_overflow(old_addr, old_size) || check_user_overflow(new_addr, new_size))
        return SYSCALL_FAULT_(EFAULT);

    vma_manager_t *mgr = &get_current_task()->parent_group->vma_manager;

    vma_t *vma = vma_find(mgr, (unsigned long)old_addr);
    if (!vma || vma->vm_start != (unsigned long)old_addr) { return SYSCALL_FAULT_(EINVAL); }
    if ((vma->vm_flags & VMA_RENDER) && (flags & MREMAP_FIXED))
        return SYSCALL_FAULT_(EINVAL);
    // mremap cannot grow the fixed stack reservation beyond its stack limit.
    if ((vma->vm_flags & (VMA_MEMFILE | VMA_FILE_SHARED_READ | VMA_INITIAL_STACK)) &&
        new_size > vma->vm_end - vma->vm_start)
        return SYSCALL_FAULT_(EOPNOTSUPP);

    // 如果新大小更小，直接截断
    if (new_size <= vma->vm_end - vma->vm_start) {
        uint64_t new_end = vma->vm_start + new_size;
        if (new_end < vma->vm_end)
            unmap_page_range(get_current_directory(), new_end, vma->vm_end - new_end);
        vma->vm_end = vma->vm_start + new_size;
        return old_addr;
    }

    // 如果需要扩大，检查是否有足够空间
    if (check_user_overflow(vma->vm_start, new_size)) return SYSCALL_FAULT_(ENOMEM);
    uint64_t new_end = vma->vm_start + new_size;
    if (!vma_find_intersection(mgr, vma->vm_end, new_end)) {
        uint64_t old_end = vma->vm_end;
        bool private_writable = (vma->vm_flags & VMA_WRITE) &&
                                !(vma->vm_flags & (VMA_SHARED | VMA_FILE_SHARED));
        if (private_writable && !linux_data_limit_allows(get_current_task()->parent_group,
                                                         new_end - old_end, 0))
            return SYSCALL_FAULT_(ENOMEM);
        uint64_t pt_flags = prot_to_pte_flags(vma->vm_flags & (VMA_READ | VMA_WRITE | VMA_EXEC));
        for (uint64_t page = old_end; page < new_end; page += PAGE_SIZE) {
            uint64_t frame = alloc_frames(1);
            if (frame == 0) {
                unmap_page_range(get_current_directory(), old_end, page - old_end);
                return SYSCALL_FAULT_(ENOMEM);
            }
            memset(phys_to_virt(frame), 0, PAGE_SIZE);
            page_map_to(get_current_directory(), page, frame, pt_flags | PTE_FRAME_ALLOCATED);
        }

        vma->vm_end = new_end;
        mgr->vm_used += new_end - old_end;
        return old_addr;
    }

    if (flags & MREMAP_MAYMOVE) {
        if (flags & MREMAP_FIXED) {
            if (new_addr == 0 || check_user_overflow(new_addr, new_size)) return SYSCALL_FAULT_(EINVAL);
        }

        // 简单的地址分配策略：从高地址开始
        uint64_t start_addr = (flags & MREMAP_FIXED) ? new_addr : 0;
        if (flags & MREMAP_FIXED) {
            if (start_addr < USER_MMAP_START || start_addr >= USER_BRK_START ||
                new_size > USER_BRK_START - start_addr) {
                return SYSCALL_FAULT_(ENOMEM);
            }
            if (vma_find_intersection(mgr, start_addr, start_addr + new_size))
                return SYSCALL_FAULT_(ENOMEM);
        } else {
            start_addr = find_user_mmap_range(get_current_task()->parent_group, USER_MMAP_START, new_size);
            if (start_addr == 0) return SYSCALL_FAULT_(ENOMEM);
        }

        vma_t *new_vma = vma_alloc();
        if (!new_vma) return SYSCALL_FAULT_(ENOMEM);

        new_vma->vm_flags = vma->vm_flags;
        new_vma->vm_type = vma->vm_type;
        new_vma->vm_fd = vma->vm_fd;
        new_vma->vm_offset = vma->vm_offset;
        new_vma->shm_id = vma->shm_id;
        if (vma->vm_file && !vma_pin_file(new_vma, vma->vm_file))
        {
            vma_free(new_vma);
            return SYSCALL_FAULT_(ENOMEM);
        }
        new_vma->vm_name = vma->vm_name ? strdup(vma->vm_name) : NULL;
        if (vma->vm_name != NULL && new_vma->vm_name == NULL) {
            vma_free(new_vma);
            return SYSCALL_FAULT_(ENOMEM);
        }
        new_vma->vm_start = start_addr;
        new_vma->vm_end   = start_addr + new_size;

        bool private_writable = (new_vma->vm_flags & VMA_WRITE) &&
                                !(new_vma->vm_flags & (VMA_SHARED | VMA_FILE_SHARED));
        uint64_t data_addition = private_writable ? new_size : 0;
        uint64_t data_removal = linux_data_bytes_in_range(get_current_task()->parent_group,
                                                          old_addr, old_addr + old_size);
        if (!linux_data_limit_allows(get_current_task()->parent_group, data_addition, data_removal))
        {
            vma_free(new_vma);
            return SYSCALL_FAULT_(ENOMEM);
        }

        if (vma_insert(mgr, new_vma) != 0) {
            vma_free(new_vma);
            return SYSCALL_FAULT_(ENOMEM);
        }

        uint64_t pt_flags = prot_to_pte_flags(new_vma->vm_flags & (VMA_READ | VMA_WRITE | VMA_EXEC));

        uint64_t copy_size = MIN(old_size, new_size);
        for (uint64_t offset = 0; offset < new_size; offset += PAGE_SIZE) {
            uint64_t frame = alloc_frames(1);
            if (frame == 0) {
                vma_remove(mgr, new_vma);
                vma_free(new_vma);
                unmap_page_range(get_current_directory(), start_addr, offset);
                return SYSCALL_FAULT_(ENOMEM);
            }
            memset(phys_to_virt(frame), 0, PAGE_SIZE);

            if (offset < copy_size) {
                uint64_t old_phys = translate_address(get_current_directory(), old_addr + offset);
                if (old_phys != 0) {
                    size_t bytes = (size_t)MIN(PAGE_SIZE, copy_size - offset);
                    memcpy(phys_to_virt(frame), phys_to_virt(old_phys & PTE_ADDR_MASK), bytes);
                }
            }
            page_map_to(get_current_directory(), start_addr + offset, frame, pt_flags | PTE_FRAME_ALLOCATED);
        }

        sys_munmap(old_addr, old_size, 0, 0, 0, 0, regs);
        return start_addr;
    }

    return (uint64_t)-ENOMEM;
}

sys_(getcwd, char *buffer, size_t length)
{
    tcb_t task = get_current_task();
    const bool linux_abi = task->parent_group && task->parent_group->linux_abi;
    if (!buffer && !linux_abi) return SYSCALL_FAULT_(EINVAL);
    if (!length) return linux_abi ? SYSCALL_FAULT_(ERANGE) : 0;
    if (!buffer || (!linux_abi && !user_range_mapped(current_user_pagedir(), buffer, length)))
        return SYSCALL_FAULT_(EFAULT);

    char *cwd = task_fs_cwd_path(task);
    if (!cwd) return SYSCALL_FAULT_(vfs_last_error());

    size_t copy_len = strlen(cwd);
    if (copy_len >= length)
    {
        if (linux_abi)
        {
            free(cwd);
            return SYSCALL_FAULT_(ERANGE);
        }
        copy_len = length - 1;
    }
    if (!copy_to_user_pagedir(current_user_pagedir(), buffer, cwd, copy_len) ||
        !copy_to_user_pagedir(current_user_pagedir(), buffer + copy_len, "", 1))
    {
        free(cwd);
        return SYSCALL_FAULT_(EFAULT);
    }
    free(cwd);
    return linux_abi ? copy_len + 1 : copy_len;
}

static int check_scoped_anchor(const FsPathSnapshot &paths, vfs_node_t node)
{
    if (!paths.restricted()) return 0;
    vfs_child_lock();
    int error = vfs_check_ancestry_locked(paths.root(), node);
    vfs_child_unlock();
    return error;
}

static int check_directory_view(vfs_node_t node)
{
    tcb_t task = get_current_task();
    if (!task_fs_is_restricted(task)) return 0;
    FsPathSnapshot paths;
    int error = paths.acquire(task);
    if (error) return error;
    error = check_scoped_anchor(paths, node);
    return error == -EXDEV && procfs_is_self_descriptor_directory(node) ? 0 : error;
}

static uint64_t set_current_cwd(vfs_node_t node, vfs_node_t expected_root = nullptr)
{
    if (!vfs_check_access(node, NULL, IME_FILE_LIST)) return SYSCALL_FAULT_(vfs_last_error());
    int result = task_fs_set_cwd(get_current_task(), node, expected_root);
    return result ? SYSCALL_FAULT_(-result) : 0;
}

sys_(chdir, char *s)
{
    if (unlikely(s == NULL)) return SYSCALL_FAULT_(EINVAL);
    char *user_path = NULL;
    int copy_ret = copy_string_from_user(&user_path, s, USER_PATH_MAX);
    if (copy_ret < 0) return SYSCALL_FAULT_((int)-copy_ret);
    if (!*user_path)
    {
        free(user_path);
        return SYSCALL_FAULT_(ENOENT);
    }

    tcb_t task = get_current_task();
    FsPathSnapshot paths;
    vfs_node_t node = nullptr;
    if (task_fs_is_restricted(task))
    {
        int error = paths.acquire(task);
        if (error)
        {
            free(user_path);
            return SYSCALL_FAULT_(-error);
        }
        node = open_scoped_at(paths, AT_FDCWD, user_path, true);
    }
    else
    {
        char *path = vfs_cwd_path_build(user_path);
        if (path)
        {
            node = vfs_open(path);
            free(path);
        }
    }
    free(user_path);
    if (!node) return SYSCALL_FAULT_(permissions_file_error() ? vfs_last_error() : ENOENT);

    uint64_t ret = set_current_cwd(node, paths.root());
    vfs_close(node);
    return ret;
}

sys_(fchdir, int fd)
{
    if (unlikely(fd < 0)) return SYSCALL_FAULT_(EBADF);

    pcb_t process = get_current_task()->parent_group;
    if (process == NULL || process->file_open == NULL) return SYSCALL_FAULT_(EBADF);

    FdOperation descriptor_pin;
    int descriptor_error = descriptor_pin.acquire(fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *handle = descriptor_pin.get();
    if (handle == NULL || handle->node == NULL) return SYSCALL_FAULT_(EBADF);
    if (!(handle->node->type & file_dir)) return SYSCALL_FAULT_(ENOTDIR);

    tcb_t task = get_current_task();
    FsPathSnapshot paths;
    if (task_fs_is_restricted(task))
    {
        int error = paths.acquire(task);
        if (!error) error = check_scoped_anchor(paths, handle->node);
        if (error) return SYSCALL_FAULT_(-error);
    }
    return set_current_cwd(handle->node, paths.root());
}

sys_(exit_group, int exit_code)
{
    pcb_t exit_process = get_current_task()->parent_group;
    write_serial_fmt("task: Process %s exit with code %d.\n", exit_process->name, exit_code);
    close_interrupt;//applets 已经走到这个
    kill_proc(exit_process, exit_process->linux_abi ? exit_code & 0xff : exit_code,
              true); // 子进程调用，is_zombie = true，不能在child_pcb中删除当前进程
    kernel_boundary_leave(get_current_task());
    return 0;
}

static int epoll_poll_node(vfs_node_t node, uint32_t events, uint32_t *revents, bool *notifying, uint64_t *wait_until);

static bool poll_node_notifies(vfs_node_t node)
{
    extern int pipefs_id;
    return eventfd_is_node(node) || inotify_is_node(node) ||
           (pipefs_id && int(node->fsid) == pipefs_id && (node->type & file_pipe)) ||
           socket_poll_notifications_supported(node) || gfx_render_is_file(node) || gfx_prime_is_file(node);
}

static uint64_t poll_kernel_fds(struct pollfd *fds_user, size_t nfds, size_t timeout, bool nanoseconds = false)
{
    int      ready      = 0;
    uint64_t start_time = bootNanoTime();
    uint64_t timeout_ns = timeout == size_t(-1) ? uint64_t(-1) : nanoseconds ? timeout :
        timeout > (uint64_t(-1) - 1) / 1000000ULL ? uint64_t(-1) - 1 : timeout * 1000000ULL;
    uint64_t deadline = timeout_ns > ~0ULL - start_time ? ~0ULL : start_time + timeout_ns;
    bool     sigexit    = false;

    extern vfs_callback_t fs_callbacks[256];

    while (true)
    {
        uint32_t observed = poll_readiness_snapshot();
        uint64_t wait_until = deadline;
        bool notifying = true;
        bool watch_pipes = false;
        ready = 0;
        for (size_t i = 0; i < nfds; i++)
        {
            fds_user[i].revents = 0;
            if (fds_user[i].fd < 0) continue;
            FdOperation descriptor_pin;
            int descriptor_error = descriptor_pin.acquire(fds_user[i].fd);
            if (descriptor_error == -ENOMEM) return SYSCALL_FAULT_(ENOMEM);
            fd_file_handle *handle = descriptor_pin.get();
            if (handle == NULL)
            {
                fds_user[i].revents = POLLNVAL;
                ready++;
                continue;
            }
            vfs_node_t      node   = handle->node;
            // A nested epoll can contain pipes at any depth.
            if (node->type & (file_pipe | file_epoll)) watch_pipes = true;
            if (node->type & file_epoll)
            {
                uint32_t revents = 0;
                int error = epoll_poll_node(node, poll_to_epoll_comp(fds_user[i].events), &revents, &notifying,
                                            &wait_until);
                if (error) return SYSCALL_FAULT_(-error);
                fds_user[i].revents = (short)epoll_to_poll_comp(revents);
                if (fds_user[i].revents) ++ready;
                continue;
            }
            if (timerfd_is_node(node))
            {
                fds_user[i].revents = (short)epoll_to_poll_comp(
                    timerfd_poll_events(node, poll_to_epoll_comp(fds_user[i].events), wait_until));
                if (fds_user[i].revents) ++ready;
                continue;
            }
            if (fs_callbacks[node->fsid]->poll == (void *)empty)
            {
                if (fds_user[i].events & POLLIN || fds_user[i].events & POLLOUT)
                {
                    fds_user[i].revents = fds_user[i].events & POLLIN ? POLLIN : POLLOUT;
                    ready++;
                }
                continue;
            }
            if (!poll_node_notifies(node)) notifying = false;
            int revents = (int)epoll_to_poll_comp(vfs_poll(node, poll_to_epoll_comp(fds_user[i].events)));
            if (revents > 0)
            {
                fds_user[i].revents = (short)revents;
                ready++;
            }
        }

        sigexit = signals_pending_quick(get_current_task());

        if (ready > 0 || sigexit || timeout == 0) break;

        uint64_t elapsed = bootNanoTime() - start_time;
        if (timeout != (size_t)-1 && elapsed >= timeout_ns) break;
        // No borrowed FD/VFS pointer survives the wait. A notification racing
        // this scan changes observed, so registration cannot sleep past it.
        open_interrupt;
        poll_wait_readiness(observed, wait_until, notifying, watch_pipes);
    }

    close_interrupt;

    if (!ready && sigexit) return (size_t)-EINTR;
    return ready;
}

static epoll_file_t *epoll_from_handle(fd_file_handle *handle)
{
    if (!handle || !handle->node || !(handle->node->type & file_epoll)) return NULL;
    return (epoll_file_t *)handle->node->handle;
}



static int epoll_snapshot(epoll_file_t *ep, epoll_watch_t **output, size_t *count, bool rotate = false)
{
    *output = NULL;
    *count = 0;
    spin_lock(&ep->watches->lock);
    size_t capacity = ep->watches->size;
    spin_unlock(&ep->watches->lock);
    if (capacity > (size_t)-1 / sizeof(epoll_watch_t)) return -ENOMEM;
    auto *snapshot = capacity ? (epoll_watch_t *)malloc(capacity * sizeof(epoll_watch_t)) : NULL;
    if (capacity && !snapshot) return -ENOMEM;
    spin_lock(&ep->watches->lock);
    lock_node *entry = rotate && ep->watches->rr_cursor ? ep->watches->rr_cursor : ep->watches->head;
    for (size_t visited = 0; entry && *count < capacity && visited < ep->watches->size; ++visited)
    {
        auto *watch = (epoll_watch_t *)entry->data;
        if (watch)
        {
            snapshot[*count] = *watch;
            fd_watch_retain(watch->target);
            ++*count;
        }
        entry = entry->next;
        if (!entry && rotate) entry = ep->watches->head;
    }
    spin_unlock(&ep->watches->lock);
    *output = snapshot;
    return 0;
}

static void epoll_release_snapshot(epoll_watch_t *snapshot, size_t count)
{
    for (size_t index = 0; index < count; ++index) fd_watch_release(snapshot[index].target);
    free(snapshot);
}

static void epoll_advance_cursor(epoll_file_t *ep, const epoll_watch_t &delivered)
{
    // The snapshot pins the target, not a mutable list node. Re-find the watch
    // after callbacks/user copies; DEL may already have repaired the cursor.
    spin_lock(&ep->watches->lock);
    queue_foreach(ep->watches, entry)
    {
        auto *watch = (epoll_watch_t *)entry->data;
        if (watch && watch->fd == delivered.fd && fd_watch_same(watch->target, delivered.target))
        {
            ep->watches->rr_cursor = entry->next ? entry->next : ep->watches->head;
            break;
        }
    }
    spin_unlock(&ep->watches->lock);
}

static int epoll_poll_tree(vfs_node_t node, uint32_t events, uint32_t *revents,
                           epoll_file_t **ancestors, size_t depth, bool *notifying, uint64_t &wait_until)
{
    *revents = 0;
    if (node->type & file_epoll)
    {
        if (!(events & (EPOLLIN | EPOLLRDNORM))) return 0;
        auto *ep = (epoll_file_t *)node->handle;
        if (!ep || depth == 64) return -ELOOP;
        for (size_t i = 0; i < depth; ++i) if (ancestors[i] == ep) return -ELOOP;
        ancestors[depth] = ep;
        epoll_watch_t *snapshot;
        size_t count;
        int error = epoll_snapshot(ep, &snapshot, &count);
        if (error) return error;
        for (size_t i = 0; i < count && !*revents; ++i)
        {
            FdOperation observed;
            error = observed.acquire_watch(snapshot[i].target);
            if (error == -EBADF) { error = 0; continue; }
            if (error) break;
            uint32_t ready = 0;
            error = epoll_poll_tree(observed.get()->node, snapshot[i].event.events, &ready,
                                    ancestors, depth + 1, notifying, wait_until);
            if (error) break;
            ready &= snapshot[i].event.events | EPOLLERR | EPOLLHUP;
            if (ready) *revents = EPOLLIN;
        }
        epoll_release_snapshot(snapshot, count);
        return error;
    }
    if (timerfd_is_node(node))
    {
        *revents = timerfd_poll_events(node, events, wait_until);
        return 0;
    }
    extern vfs_callback_t fs_callbacks[256];
    if (fs_callbacks[node->fsid]->poll == (void *)empty)
    {
        if (events & (EPOLLIN | EPOLLOUT | EPOLLRDNORM | EPOLLWRNORM))
        {
            if (events & (EPOLLIN | EPOLLRDNORM)) *revents |= EPOLLIN;
            if (events & (EPOLLOUT | EPOLLWRNORM)) *revents |= EPOLLOUT;
        }
        return 0;
    }

    if (notifying && !poll_node_notifies(node)) *notifying = false;
    uint32_t wanted = events;
    if (events & EPOLLRDNORM) wanted |= EPOLLIN;
    if (events & EPOLLWRNORM) wanted |= EPOLLOUT;
    *revents = vfs_poll(node, wanted);
    return 0;
}

static int epoll_poll_node(vfs_node_t node, uint32_t events, uint32_t *revents, bool *notifying = NULL,
                           uint64_t *wait_until = NULL)
{
    epoll_file_t *ancestors[64];
    uint64_t ignored = ~0ULL;
    return epoll_poll_tree(node, events, revents, ancestors, 0, notifying, wait_until ? *wait_until : ignored);
}

// Only graph mutations are serialized. Provider callbacks and user memory
// copies never execute under a watch-list spin lock. The short graph walk
// retains each child with an independent operation pin across recursion.
static mutex_t epoll_graph_mutex = {SPIN_INIT, MUTEX_UNLOCKED, NULL, NULL, 0, false};

static int epoll_graph_check(epoll_file_t *from, epoll_file_t *destination, size_t depth)
{
    if (from == destination || depth == 64) return -ELOOP;
    epoll_watch_t *snapshot;
    size_t count;
    int error = epoll_snapshot(from, &snapshot, &count);
    if (error) return error;
    for (size_t i = 0; i < count; ++i)
    {
        FdOperation observed;
        error = observed.acquire_watch(snapshot[i].target);
        if (error == -EBADF) { error = 0; continue; }
        if (error) break;
        epoll_file_t *child = epoll_from_handle(observed.get());
        if (child) error = epoll_graph_check(child, destination, depth + 1);
        if (error) break;
    }
    epoll_release_snapshot(snapshot, count);
    return error;
}

static void epoll_free_file(epoll_file_t *ep)
{
    if (ep == NULL) return;
    if (ep->watches != NULL)
    {
        while (true)
        {
            epoll_watch_t *watch = (epoll_watch_t *)queue_dequeue(ep->watches);
            if (watch == NULL) break;
            fd_watch_release(watch->target);
            free(watch);
        }
        queue_destroy(ep->watches);
    }
    free(ep);
}

static void epoll_close_node(vfs_node_t node)
{
    if (node == NULL || !(node->type & file_epoll)) return;
    epoll_free_file((epoll_file_t *)node->handle);
    node->handle = NULL;
}

static uint64_t epoll_create_common(int flags)
{
    if ((flags & ~EPOLL_CLOEXEC) != 0) return SYSCALL_FAULT_(EINVAL);

    epoll_file_t *ep = (epoll_file_t *)calloc(1, sizeof(epoll_file_t));
    if (ep == NULL) return SYSCALL_FAULT_(ENOMEM);
    ep->watches = queue_init();
    if (ep->watches == NULL)
    {
        free(ep);
        return SYSCALL_FAULT_(ENOMEM);
    }

    vfs_node_t node = vfs_node_alloc(NULL, "anon_epoll");
    if (node == NULL)
    {
        epoll_free_file(ep);
        return SYSCALL_FAULT_(ENOMEM);
    }
    node->type = file_epoll;
    node->handle = ep;
    node->fsid = 0;
    node->size = 0;

    fd_file_handle *fd_handle = (fd_file_handle *)calloc(1, sizeof(fd_file_handle));
    if (fd_handle == NULL)
    {
        epoll_close_node(node);
        free(node->name);
        free(node);
        return SYSCALL_FAULT_(ENOMEM);
    }
    fd_handle->node = node;
    fd_handle->flags = flags & EPOLL_CLOEXEC ? O_CLOEXEC : 0;
    node->flags = fd_handle->flags;

    int fd = fd_install_handle(get_current_task()->parent_group, fd_handle, 0, false);
    if (fd < 0)
    {
        epoll_close_node(node);
        free(node->name);
        free(node);
        free(fd_handle);
        return SYSCALL_FAULT_(EMFILE);
    }

    return fd;
}

sys_(epoll_create, int size)
{
    if (size <= 0) return SYSCALL_FAULT_(EINVAL);
    return epoll_create_common(0);
}

sys_(inotify_init)
{
    return inotify_create(0);
}

sys_(inotify_init1, int flags)
{
    return inotify_create(flags);
}

sys_(inotify_add_watch, int fd, char *pathname, uint32_t mask)
{
    FdOperation operation;
    int error = operation.acquire(fd);
    if (error) return SYSCALL_FAULT_(-error);
    if (!inotify_is_node(operation.get()->node)) return SYSCALL_FAULT_(EINVAL);
    char *path = NULL;
    error = resolve_user_path_at(AT_FDCWD, pathname, &path);
    if (error) return SYSCALL_FAULT_(-error);
    vfs_node_t node = mask & IN_DONT_FOLLOW ? vfs_open_no_follow(path) : vfs_open(path);
    free(path);
    if (!node) return SYSCALL_FAULT_(vfs_last_error());
    int result = inotify_add(operation.get(), node, mask);
    vfs_close(node);
    return result;
}

sys_(inotify_rm_watch, int fd, int wd)
{
    FdOperation operation;
    int error = operation.acquire(fd);
    if (error) return SYSCALL_FAULT_(-error);
    return inotify_remove(operation.get(), wd);
}

sys_(eventfd, uint32_t initial)
{
    return eventfd_create(initial, 0);
}

sys_(eventfd2, uint32_t initial, int flags)
{
    return eventfd_create(initial, flags);
}

sys_(timerfd_create, int clock, int flags)
{
    return timerfd_create(clock, flags);
}

sys_(timerfd_settime, int fd, int flags, const LinuxTimerFdSpec *value, LinuxTimerFdSpec *old_value)
{
    FdOperation operation;
    const int error = operation.acquire(fd);
    if (error) return SYSCALL_FAULT_(-error);
    return timerfd_set_time(operation.get(), flags, value, old_value);
}

sys_(timerfd_gettime, int fd, LinuxTimerFdSpec *value)
{
    FdOperation operation;
    const int error = operation.acquire(fd);
    if (error) return SYSCALL_FAULT_(-error);
    return timerfd_get_time(operation.get(), value);
}

sys_(epoll_create1, int flags)
{
    return epoll_create_common(flags);
}

sys_(epoll_ctl, int epfd, int op, int fd, struct epoll_event *event)
{
    FdOperation operation;
    int error = operation.acquire(epfd);
    if (error) return SYSCALL_FAULT_(-error);
    epoll_file_t *ep = epoll_from_handle(operation.get());
    if (!ep) return SYSCALL_FAULT_(EINVAL);
    if (fd < 0 || fd == epfd) return SYSCALL_FAULT_(EINVAL);
    if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_MOD && op != EPOLL_CTL_DEL) return SYSCALL_FAULT_(EINVAL);
    FdOperation target;
    error = target.acquire(fd);
    if (error) return SYSCALL_FAULT_(-error);
    struct epoll_event requested = {};
    if (op != EPOLL_CTL_DEL &&
        (!event || !copy_from_user_pagedir(current_user_pagedir(), &requested, event, sizeof(requested))))
        return SYSCALL_FAULT_(EFAULT);

    epoll_file_t *target_ep = epoll_from_handle(target.get());
    if (target_ep == ep) return SYSCALL_FAULT_(EINVAL);
    FdWatchTarget *observed = NULL;
    error = target.watch(&observed);
    if (error) return SYSCALL_FAULT_(-error);

    auto *prepared = op == EPOLL_CTL_ADD ? (epoll_watch_t *)calloc(1, sizeof(epoll_watch_t)) : NULL;
    auto *entry = op == EPOLL_CTL_ADD ? (lock_node *)calloc(1, sizeof(lock_node)) : NULL;
    if (op == EPOLL_CTL_ADD && (!prepared || !entry))
    {
        free(prepared);
        free(entry);
        fd_watch_release(observed);
        return SYSCALL_FAULT_(ENOMEM);
    }
    error = mutex_lock(&epoll_graph_mutex);
    bool graph_locked = !error;
    if (!error && op == EPOLL_CTL_ADD && target_ep) error = epoll_graph_check(target_ep, ep, 0);
    if (error)
    {
        if (graph_locked) mutex_unlock(&epoll_graph_mutex);
        free(prepared);
        free(entry);
        fd_watch_release(observed);
        return SYSCALL_FAULT_(-error);
    }
    lock_queue *queue = ep->watches;
    lock_node *removed = NULL;
    spin_lock(&queue->lock);
    lock_node *found = NULL;
    for (lock_node *node = queue->head; node; node = node->next)
    {
        auto *watch = (epoll_watch_t *)node->data;
        if (watch && watch->fd == fd && fd_watch_same(watch->target, observed)) { found = node; break; }
    }
    error = 0;
    if (op == EPOLL_CTL_ADD)
    {
        if (found) error = EEXIST;
        else if (queue->next_index == (size_t)-1) error = ENOMEM;
        else
        {
            prepared->fd = fd;
            prepared->event = requested;
            prepared->target = observed;
            observed = NULL;
            entry->data = prepared;
            entry->index = queue->next_index++;
            entry->prev = queue->tail;
            if (queue->tail) queue->tail->next = entry;
            else queue->head = entry;
            queue->tail = entry;
            if (!queue->rr_cursor) queue->rr_cursor = entry;
            ++queue->size;
            entry = NULL;
            prepared = NULL;
        }
    }
    else if (!found) error = ENOENT;
    else if (op == EPOLL_CTL_MOD) ((epoll_watch_t *)found->data)->event = requested;
    else
    {
        if (found->prev) found->prev->next = found->next;
        else queue->head = found->next;
        if (found->next) found->next->prev = found->prev;
        else queue->tail = found->prev;
        if (queue->rr_cursor == found) queue->rr_cursor = found->next ? found->next : queue->head;
        --queue->size;
        removed = found;
    }
    spin_unlock(&queue->lock);
    mutex_unlock(&epoll_graph_mutex);
    if (removed)
    {
        fd_watch_release(((epoll_watch_t *)removed->data)->target);
        free(removed->data);
        free(removed);
    }
    free(prepared);
    free(entry);
    fd_watch_release(observed);
    if (!error) poll_notify_readiness();
    return error ? SYSCALL_FAULT_(error) : 0;
}

sys_(epoll_wait, int epfd, struct epoll_event *events, int maxevents, int timeout)
{
    FdOperation operation;
    int error = operation.acquire(epfd);
    if (error) return SYSCALL_FAULT_(-error);
    epoll_file_t *ep = epoll_from_handle(operation.get());
    if (!ep) return SYSCALL_FAULT_(EINVAL);
    if (!events) return SYSCALL_FAULT_(EFAULT);
    if (maxevents <= 0 || maxevents > 0x7fffffff / (int)sizeof(struct epoll_event)) return SYSCALL_FAULT_(EINVAL);
    uint64_t start = bootNanoTime();
    uint64_t duration = timeout < 0 ? (uint64_t)-1 : (uint64_t)timeout * 1000000ULL;
    uint64_t deadline = duration > ~0ULL - start ? ~0ULL : start + duration;
    while (true)
    {
        uint32_t observed_generation = poll_readiness_snapshot();
        uint64_t wait_until = deadline;
        bool notifying = true;
        bool watch_pipes = false;
        epoll_watch_t *snapshot;
        size_t count;
        error = epoll_snapshot(ep, &snapshot, &count, true);
        if (error) return SYSCALL_FAULT_(-error);
        int ready = 0;
        size_t last_ready = 0;
        auto finish_snapshot = [&]()
        {
            // Only successful deliveries consume positions. Nested readiness
            // scans and a failed first user copy leave round-robin order alone.
            if (ready) epoll_advance_cursor(ep, snapshot[last_ready]);
            epoll_release_snapshot(snapshot, count);
        };
        for (size_t index = 0; index < count && ready < maxevents; ++index)
        {
            uint32_t revents = 0;
            epoll_watch_t &watch = snapshot[index];
            FdOperation observed;
            int result = observed.acquire_watch(watch.target);
            if (result == -EBADF) continue;
            if (!result)
            {
                vfs_node_t node = observed.get()->node;
                if (node->type & (file_pipe | file_epoll)) watch_pipes = true;
                result = epoll_poll_node(node, watch.event.events, &revents, &notifying, &wait_until);
            }
            if (result < 0)
            {
                finish_snapshot();
                return ready ? (uint64_t)ready : SYSCALL_FAULT_(-result);
            }
            revents &= watch.event.events | EPOLLERR | EPOLLHUP | EPOLLRDHUP;
            if (!revents) continue;
            struct epoll_event out = watch.event;
            out.events = revents;
            if (!copy_to_user_pagedir(current_user_pagedir(), &events[ready], &out, sizeof(out)))
            {
                finish_snapshot();
                return ready ? (uint64_t)ready : SYSCALL_FAULT_(EFAULT);
            }
            last_ready = index;
            ++ready;
        }
        finish_snapshot();
        if (ready || timeout == 0) return ready;
        if (signals_pending_quick(get_current_task())) return SYSCALL_FAULT_(EINTR);
        uint64_t elapsed = bootNanoTime() - start;
        if (timeout >= 0 && elapsed >= duration) return 0;
        poll_wait_readiness(observed_generation, wait_until, notifying, watch_pipes);
    }
}

sys_(epoll_pwait, int epfd, struct epoll_event *events, int maxevents, int timeout, sigset_t *sigmask, size_t sigsetsize)
{
    (void)sigmask;
    (void)sigsetsize;
    return sys_epoll_wait(epfd, events, maxevents, timeout, 0, 0, regs);
}

static uint64_t poll_user_fds(struct pollfd *fds_user, size_t nfds, size_t wait, bool nanoseconds = false)
{
    if (nfds == 0) return poll_kernel_fds(NULL, 0, wait, nanoseconds);
    if (fds_user == NULL) return SYSCALL_FAULT_(EINVAL);
    if (nfds > USER_POLL_MAX) return SYSCALL_FAULT_(EINVAL);

    size_t fds_bytes = 0;
    if (!checked_mul_size(nfds, sizeof(struct pollfd), &fds_bytes)) return SYSCALL_FAULT_(EFAULT);
    struct pollfd *fds = (struct pollfd *)malloc(fds_bytes);
    if (fds == NULL) return SYSCALL_FAULT_(ENOMEM);
    if (!copy_from_user_pagedir(current_user_pagedir(), fds, fds_user, fds_bytes))
    {
        free(fds);
        return SYSCALL_FAULT_(EFAULT);
    }

    uint64_t ret = poll_kernel_fds(fds, nfds, wait, nanoseconds);
    if ((int64_t)ret >= 0 && !copy_to_user_pagedir(current_user_pagedir(), fds_user, fds, fds_bytes))
    {
        free(fds);
        return SYSCALL_FAULT_(EFAULT);
    }

    free(fds);
    return ret;
}

sys_(poll, struct pollfd *fds_user, size_t nfds, size_t timeout)
{
    // Linux poll takes a signed 32-bit millisecond timeout.
    size_t wait = int32_t(timeout) < 0 ? size_t(-1) : size_t(uint32_t(timeout));
    return poll_user_fds(fds_user, nfds, wait);
}

sys_(ppoll, struct pollfd *fds_user, size_t nfds, struct timespec *timeout, sigset_t *mask, size_t mask_bytes)
{
    timespec requested = {};
    uint64_t duration = uint64_t(-1);
    if (timeout)
    {
        if (!copy_from_user_pagedir(current_user_pagedir(), &requested, timeout, sizeof(requested)))
            return SYSCALL_FAULT_(EFAULT);
        if (requested.tv_sec < 0 || requested.tv_nsec < 0 || requested.tv_nsec >= 1000000000)
            return SYSCALL_FAULT_(EINVAL);
        duration = uint64_t(requested.tv_sec) > (uint64_t(-1) - 1 - requested.tv_nsec) / 1000000000 ?
            uint64_t(-1) - 1 : uint64_t(requested.tv_sec) * 1000000000 + requested.tv_nsec;
    }
    sigset_t original_mask = 0, requested_mask = 0;
    if (mask)
    {
        if (mask_bytes != sizeof(sigset_t)) return SYSCALL_FAULT_(EINVAL);
        if (!copy_from_user_pagedir(current_user_pagedir(), &requested_mask, mask, sizeof(requested_mask)))
            return SYSCALL_FAULT_(EFAULT);
        int status = signal_setmask(SIG_SETMASK, &requested_mask, &original_mask);
        if (status) return uint64_t(status);
    }
    uint64_t started = nanoTime();
    uint64_t result = poll_user_fds(fds_user, nfds, duration, true);
    if (timeout && (int64_t(result) >= 0 || int64_t(result) == -EINTR))
    {
        uint64_t elapsed = nanoTime() - started;
        uint64_t remaining = elapsed < duration ? duration - elapsed : 0;
        timespec left = {int64_t(remaining / 1000000000), int64_t(remaining % 1000000000)};
        if (!copy_to_user_pagedir(current_user_pagedir(), timeout, &left, sizeof(left)))
            result = SYSCALL_FAULT_(EFAULT);
    }
    if (mask) signal_finish_wait(original_mask, int64_t(result) == -EINTR);
    return result;
}

static bool scheduler_affinity_target_exists(int tid)
{
    if (pcb_group_queue == NULL) return false;

    // The group lock keeps each PCB live while found_thread checks its thread list.
    bool found = false;
    spin_lock(&pcb_group_queue->lock);
    queue_foreach(pcb_group_queue, node)
    {
        auto *process = static_cast<pcb_t>(node->data);
        if (process && (process->pid == static_cast<size_t>(tid) || found_thread(process, tid)))
        {
            found = true;
            break;
        }
    }
    spin_unlock(&pcb_group_queue->lock);
    return found;
}

sys_(sched_getaffinity, int pid, size_t cpusetsize, void *mask)
{
    if (cpusetsize == 0 || mask == NULL) return SYSCALL_FAULT_(EINVAL);
    tcb_t task = get_current_task();
    if (pid < 0 || !task || !task->parent_group) return SYSCALL_FAULT_(ESRCH);

    // glibc queries the current worker's affinity while obtaining its stack
    // bounds. A filesystem-restricted task may only query its own identity.
    if (!scheduler_query_is_current(pid))
    {
        if (task_fs_is_restricted(task) || linux_process_scope(task->parent_group) ||
            !scheduler_affinity_target_exists(pid))
            return SYSCALL_FAULT_(ESRCH);
    }

    size_t processors = get_cpu_num();
    size_t bytes = ((processors + 63) / 64) * sizeof(uint64_t);
    if (!bytes || cpusetsize < bytes) return SYSCALL_FAULT_(EINVAL);
    uint8_t *kbuf = (uint8_t *)calloc(1, bytes);
    if (kbuf == NULL) return SYSCALL_FAULT_(ENOMEM);
    for (size_t cpu = 0; cpu < processors; ++cpu) kbuf[cpu / 8] |= 1U << (cpu % 8);
    bool ok = copy_to_user_pagedir(current_user_pagedir(), mask, kbuf, bytes);
    free(kbuf);
    return ok ? bytes : SYSCALL_FAULT_(EFAULT);
}

sys_(sched_setaffinity, int pid, size_t cpusetsize, const void *mask)
{
    if (pid < 0) return SYSCALL_FAULT_(EINVAL);
    tcb_t task = get_current_task();
    if (!task || !task->parent_group) return SYSCALL_FAULT_(ESRCH);

    if (!scheduler_query_is_current(pid))
    {
        if (task_fs_is_restricted(task) || linux_process_scope(task->parent_group) ||
            !scheduler_affinity_target_exists(pid))
            return SYSCALL_FAULT_(ESRCH);
        return SYSCALL_FAULT_(EPERM);
    }

    size_t processors = get_cpu_num();
    if (!processors) return SYSCALL_FAULT_(EINVAL);
    size_t bytes = ((processors + 63) / 64) * sizeof(uint64_t);
    if (cpusetsize < bytes) return SYSCALL_FAULT_(EINVAL);
    if (!mask) return SYSCALL_FAULT_(EFAULT);

    uint8_t *requested = (uint8_t *)calloc(1, bytes);
    if (!requested) return SYSCALL_FAULT_(ENOMEM);
    if (!copy_from_user_pagedir(current_user_pagedir(), requested, mask, bytes))
    {
        free(requested);
        return SYSCALL_FAULT_(EFAULT);
    }

    bool any_cpu = false;
    bool current_cpu = false;
    for (size_t cpu = 0; cpu < processors; ++cpu)
    {
        if (!(requested[cpu / 8] & (1U << (cpu % 8)))) continue;
        any_cpu = true;
        current_cpu |= cpu == task->cpu_id;
    }
    free(requested);

    if (!any_cpu) return SYSCALL_FAULT_(EINVAL);
    // Published threads stay on their assigned scheduler queue. Their current
    // CPU is therefore already a stable affinity when the requested mask
    // contains it; changing queues requires a separate migration protocol.
    return current_cpu ? 0 : SYSCALL_FAULT_(EOPNOTSUPP);
}

sys_(mlock, const void *address, size_t length)
{
    if (!length) return 0;
    if (!user_range_mapped(current_user_pagedir(), address, length)) return SYSCALL_FAULT_(EFAULT);
    // XJ380 has no swap or pageable reclaim. Validated user pages are already
    // resident, so Linux's lock request needs no additional pin state.
    return 0;
}

sys_(munlock, const void *address, size_t length)
{
    if (!length) return 0;
    if (!user_range_mapped(current_user_pagedir(), address, length)) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(getcpu, uint32_t *cpu, uint32_t *node, void *cache)
{
    (void)cache;
    tcb_t task = get_current_task();
    if (!task || !task->parent_group) return SYSCALL_FAULT_(ESRCH);
    page_directory_t *directory = task->parent_group->pagedir;
    uint32_t processor = task->cpu_id;
    uint32_t numa_node = 0;
    if ((cpu && !user_range_mapped(directory, cpu, sizeof(*cpu), true)) ||
        (node && !user_range_mapped(directory, node, sizeof(*node), true))) return SYSCALL_FAULT_(EFAULT);
    if (cpu && !copy_to_user_pagedir(directory, cpu, &processor, sizeof(processor))) return SYSCALL_FAULT_(EFAULT);
    if (node && !copy_to_user_pagedir(directory, node, &numa_node, sizeof(numa_node))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(rt_sigprocmask, int how, sigset_t *set, sigset_t *oldset)
{
    return syscall_ssetmask(how, set, oldset);
}

struct LinuxRtSiginfo
{
    int32_t number, error, code;
    uint8_t payload[116];
};
static_assert(sizeof(LinuxRtSiginfo) == 128, "Linux siginfo ABI size");

sys_(rt_sigtimedwait, sigset_t *set_user, void *info_user, const struct timespec *timeout_user, size_t sigsetsize)
{
    tcb_t task = get_current_task();
    if (!task || !task->parent_group || !task->parent_group->linux_abi) return SYSCALL_FAULT_(EINVAL);
    if (!set_user || sigsetsize != sizeof(sigset_t)) return SYSCALL_FAULT_(EINVAL);

    page_directory_t *pagedir = task->parent_group->pagedir;
    sigset_t wait_set = 0;
    if (!copy_from_user_pagedir(pagedir, &wait_set, set_user, sizeof(wait_set))) return SYSCALL_FAULT_(EFAULT);
    wait_set &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));

    bool finite = timeout_user != nullptr;
    uint64_t timeout_ns = 0;
    if (finite)
    {
        struct timespec timeout = {};
        if (!copy_from_user_pagedir(pagedir, &timeout, timeout_user, sizeof(timeout))) return SYSCALL_FAULT_(EFAULT);
        bool valid = false;
        timeout_ns = timespec_to_ns_checked(&timeout, &valid);
        if (!valid) return SYSCALL_FAULT_(EINVAL);
    }
    const uint64_t started = nanoTime();
    for (;;)
    {
        uint64_t pending = __atomic_load_n(&task->signal, __ATOMIC_ACQUIRE);
        uint64_t matching = pending & wait_set;
        for (int signal_number = 1; signal_number <= 64; ++signal_number)
        {
            const uint64_t bit = 1ULL << (signal_number - 1);
            if (!(matching & bit)) continue;

            __atomic_fetch_and(&task->signal, ~bit, __ATOMIC_ACQ_REL);
            if (info_user)
            {
                LinuxRtSiginfo info = {};
                info.number = signal_number;
                if (!copy_to_user_pagedir(pagedir, info_user, &info, sizeof(info)))
                {
                    __atomic_fetch_or(&task->signal, bit, __ATOMIC_RELEASE);
                    return SYSCALL_FAULT_(EFAULT);
                }
            }
            return signal_number;
        }

        if (signals_pending_quick(task)) return SYSCALL_FAULT_(EINTR);
        uint64_t sleep_ns = 10000000ULL;
        if (finite)
        {
            const uint64_t now = nanoTime();
            const uint64_t elapsed = now >= started ? now - started : UINT64_MAX;
            if (elapsed >= timeout_ns) return SYSCALL_FAULT_(EAGAIN);
            if (timeout_ns - elapsed < sleep_ns) sleep_ns = timeout_ns - elapsed;
        }
        scheduler_sleep_ns(sleep_ns);
    }
}

sys_(rt_sigsuspend, const sigset_t *mask, size_t sigsetsize)
{
    if (sigsetsize != sizeof(sigset_t)) return SYSCALL_FAULT_(EINVAL);
    tcb_t task = get_current_task();
    if (!task || !task->parent_group) return SYSCALL_FAULT_(ESRCH);
    sigset_t requested = 0, saved = 0;
    if (!copy_from_user_pagedir(current_user_pagedir(), &requested, mask, sizeof(requested)))
        return SYSCALL_FAULT_(EFAULT);
    int error = signal_setmask(SIG_SETMASK, &requested, &saved);
    if (error) return uint64_t(error);

    // The run-queue wait rechecks pending signals under the waker's lock;
    // a signal between this check and WAIT publication cannot be lost.
    const uint32_t event = 0;
    while (!signals_pending_quick(task)) scheduler_wait_event(&event, UINT64_MAX);
    // Keep the temporary mask until return-to-user publishes the handler.
    // Its signal frame carries the original mask for rt_sigreturn.
    signal_finish_wait(saved, true);
    return SYSCALL_FAULT_(EINTR);
}

static uint64_t alarm_deadline(uint64_t now, uint64_t duration)
{
    if (!duration) return 0;
    return duration > UINT64_MAX - now ? UINT64_MAX : now + duration;
}

static bool alarm_timeval_ns(const timeval &value, uint64_t &ns)
{
    if (value.tv_sec < 0 || value.tv_usec < 0 || value.tv_usec >= 1000000) return false;
    const uint64_t fraction = uint64_t(value.tv_usec) * 1000;
    const uint64_t seconds = uint64_t(value.tv_sec);
    ns = seconds > (UINT64_MAX - fraction) / 1000000000ULL
        ? UINT64_MAX : seconds * 1000000000ULL + fraction;
    return true;
}

static timeval alarm_ns_timeval(uint64_t ns)
{
    return {long(ns / 1000000000ULL), long(ns % 1000000000ULL / 1000)};
}

// Caller holds alarm_lock. A due but still armed timer has a nonzero remainder.
static LinuxItimerval alarm_snapshot(pcb_t process, uint64_t now)
{
    const uint64_t deadline = process->alarm_deadline_ns;
    const uint64_t remaining = !deadline ? 0 : deadline > now ? deadline - now : 1;
    return {alarm_ns_timeval(process->alarm_interval_ns), alarm_ns_timeval(remaining && remaining < 1000 ? 1000 : remaining)};
}

void syscall_alarm_tick()
{
    if (!pcb_group_queue) return;
    const uint64_t now = bootNanoTime();
    // Pin every PCB through expiry publication and its thread-queue wake.
    // This IRQ path only takes spin locks; it never allocates or runs handlers.
    spin_lock(&pcb_group_queue->lock);
    queue_foreach(pcb_group_queue, node)
    {
        pcb_t process = static_cast<pcb_t>(node->data);
        if (!process || process->status == DEATH || process->status == OUT || process->status == ZOMBIE)
            continue;
        spin_lock(&process->alarm_lock);
        bool expired = process->alarm_deadline_ns && now >= process->alarm_deadline_ns;
        if (expired)
        {
            const uint64_t interval = process->alarm_interval_ns;
            // Advance to the next future period in constant time, even if
            // many periods elapsed before the scheduler serviced this timer.
            process->alarm_deadline_ns = interval && now != UINT64_MAX
                ? alarm_deadline(now, interval - (now - process->alarm_deadline_ns) % interval) : 0;
        }
        spin_unlock(&process->alarm_lock);
        if (expired) signal_send_process(process, SIGALRM);
    }
    spin_unlock(&pcb_group_queue->lock);
}

sys_(alarm, uint32_t seconds)
{
    tcb_t task = get_current_task();
    pcb_t process = task ? task->parent_group : NULL;
    if (!process) return SYSCALL_FAULT_(ESRCH);
    const uint64_t now = bootNanoTime();
    const uint64_t duration = uint64_t(seconds) * 1000000000ULL;
    spin_lock(&process->alarm_lock);
    const uint64_t remaining = process->alarm_deadline_ns > now ? process->alarm_deadline_ns - now : 0;
    process->alarm_deadline_ns = alarm_deadline(now, duration);
    process->alarm_interval_ns = 0;
    spin_unlock(&process->alarm_lock);
    // Linux rounds to the nearest second but never reports zero for a
    // nonzero remainder. Divide first so large deadlines cannot overflow.
    uint64_t rounded = remaining / 1000000000ULL + (remaining % 1000000000ULL >= 500000000ULL);
    return remaining && !rounded ? 1 : rounded;
}

sys_(getitimer, int which, LinuxItimerval *value)
{
    if (which < 0 || which > 2) return SYSCALL_FAULT_(EINVAL);
    if (which != 0) return SYSCALL_FAULT_(ENOSYS); // CPU-time interval timers need a separate accounting path.
    tcb_t task = get_current_task();
    pcb_t process = task ? task->parent_group : nullptr;
    if (!process) return SYSCALL_FAULT_(ESRCH);
    const uint64_t now = bootNanoTime();
    spin_lock(&process->alarm_lock);
    const LinuxItimerval current = alarm_snapshot(process, now);
    spin_unlock(&process->alarm_lock);
    return copy_to_user_pagedir(current_user_pagedir(), value, &current, sizeof(current)) ? 0 : SYSCALL_FAULT_(EFAULT);
}

sys_(setitimer, int which, const LinuxItimerval *value, LinuxItimerval *old_value)
{
    if (which < 0 || which > 2) return SYSCALL_FAULT_(EINVAL);
    if (which != 0) return SYSCALL_FAULT_(ENOSYS);
    tcb_t task = get_current_task();
    pcb_t process = task ? task->parent_group : nullptr;
    if (!process) return SYSCALL_FAULT_(ESRCH);
    auto *directory = current_user_pagedir();
    LinuxItimerval requested{};
    // Linux treats NULL as a zeroed itimerval (disarm).
    if (value && !copy_from_user_pagedir(directory, &requested, value, sizeof(requested))) return SYSCALL_FAULT_(EFAULT);
    uint64_t duration, interval;
    if (!alarm_timeval_ns(requested.value, duration) || !alarm_timeval_ns(requested.interval, interval))
        return SYSCALL_FAULT_(EINVAL);

    const uint64_t now = bootNanoTime();
    spin_lock(&process->alarm_lock);
    const LinuxItimerval previous = alarm_snapshot(process, now);
    process->alarm_deadline_ns = alarm_deadline(now, duration);
    process->alarm_interval_ns = duration ? interval : 0;
    spin_unlock(&process->alarm_lock);
    if (old_value && !copy_to_user_pagedir(directory, old_value, &previous, sizeof(previous))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(rt_sigaction, int sig, sigaction_t *action, sigaction_t *oldaction, size_t sigsetsize)
{
    if (sigsetsize < sizeof(sigset_t)) return SYSCALL_FAULT_(EINVAL);
    int ret = syscall_sig_action(sig, action, oldaction);
    return ret < 0 ? (uint64_t)ret : (uint64_t)ret;
}

sys_(kill, int pid, int sig)
{
    return signal_kill(get_current_task()->parent_group, pid, sig);
}

sys_(tgkill, int tgid, int tid, int sig)
{
    return signal_linux_tgkill(get_current_task()->parent_group, tgid, tid, sig);
}

sys_(rt_tgsigqueueinfo, int tgid, int tid, int sig, const void *info_user)
{
    tcb_t task = get_current_task();
    if (!task || !task->parent_group || !task->parent_group->linux_abi) return SYSCALL_FAULT_(EINVAL);
    if (sig <= 0 || sig > 64) return SYSCALL_FAULT_(EINVAL);
    if (!info_user) return SYSCALL_FAULT_(EFAULT);

    LinuxRtSiginfo info = {};
    if (!copy_from_user_pagedir(task->parent_group->pagedir, &info, info_user, sizeof(info)))
        return SYSCALL_FAULT_(EFAULT);
    if (info.number != sig) return SYSCALL_FAULT_(EINVAL);
    if (info.code > 0) return SYSCALL_FAULT_(EPERM);

    // The current pending-signal ABI is a coalescing bitmap. Retain the
    // thread-targeting and permission checks while preserving the supplied
    // siginfo layout for validation at this boundary.
    return signal_linux_tgkill(task->parent_group, tgid, tid, sig);
}

extern fd_file_handle *fd_dup(fd_file_handle *src);

static int duplicate_descriptor(int fd, int newfd, bool exact, bool cloexec)
{
    if (fd < 0 || newfd < 0) return -EBADF;
    FdOperation operation;
    int error = operation.acquire(fd);
    if (error) return error;
    if (exact && fd == newfd) return newfd;
    fd_file_handle *copy = fd_dup(operation.get());
    if (!copy) return -ENOMEM;
    if (cloexec) __atomic_fetch_or(&copy->flags, uint64_t(O_CLOEXEC), __ATOMIC_RELEASE);
    else __atomic_fetch_and(&copy->flags, ~uint64_t(O_CLOEXEC), __ATOMIC_RELEASE);
    int result = fd_install_handle(get_current_task()->parent_group, copy, newfd, exact);
    if (result < 0) fd_retire_handle(copy);
    return result;
}

sys_(dup2, int fd, int newfd)
{
    return duplicate_descriptor(fd, newfd, true, false);
}

sys_(dup3, int fd, int newfd, int flags)
{
    if (fd == newfd) return SYSCALL_FAULT_(EINVAL);
    if (flags & ~O_CLOEXEC) return SYSCALL_FAULT_(EINVAL);
    return duplicate_descriptor(fd, newfd, true, (flags & O_CLOEXEC) != 0);
}

sys_(dup, int fd)
{
    return duplicate_descriptor(fd, 0, false, false);
}

static int fd_dup_from(fd_file_handle *handle, int minfd, bool cloexec)
{
    if (!handle || minfd < 0) return -EINVAL;
    fd_file_handle *copy = fd_dup(handle);
    if (!copy) return -ENOMEM;
    if (cloexec) __atomic_fetch_or(&copy->flags, uint64_t(O_CLOEXEC), __ATOMIC_RELEASE);
    else __atomic_fetch_and(&copy->flags, ~uint64_t(O_CLOEXEC), __ATOMIC_RELEASE);
    int result = fd_install_handle(get_current_task()->parent_group, copy, minfd, false);
    if (result < 0) fd_retire_handle(copy);
    return result;
}

sys_(fcntl, int fd, int cmd, uint64_t arg)
{
    if (fd < 0) return SYSCALL_FAULT_(EBADF);
    if (cmd < 0) return SYSCALL_FAULT_(EINVAL);
    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (handle == NULL) return SYSCALL_FAULT_(EBADF);

    switch (cmd)
    {
    case 1033: // Linux F_ADD_SEALS.
        if ((handle->flags & O_ACCMODE) != O_RDWR) return SYSCALL_FAULT_(EPERM);
        return memfile_seals(handle->node, cmd, arg);
    case 1034: // Linux F_GET_SEALS.
        return memfile_seals(handle->node, cmd, arg);
    case F_GETFD: return (__atomic_load_n(&handle->flags, __ATOMIC_ACQUIRE) & O_CLOEXEC) ? FD_CLOEXEC : 0;
    case F_SETFD:
        if (arg & FD_CLOEXEC) __atomic_fetch_or(&handle->flags, uint64_t(O_CLOEXEC), __ATOMIC_RELEASE);
        else __atomic_fetch_and(&handle->flags, ~uint64_t(O_CLOEXEC), __ATOMIC_RELEASE);
        return 0;
    case F_DUPFD_CLOEXEC:
        return fd_dup_from(handle, (int)arg, true);
    case F_DUPFD:
        return fd_dup_from(handle, (int)arg, false);
    case F_GETFL:
    {
        uint64_t flags;
        int error = operation.status_flags(flags);
        return error ? SYSCALL_FAULT_(-error) : flags;
    }
    case F_SETFL:
    {
        if (socket_check_scope(handle->node) < 0) return SYSCALL_FAULT_(EACCES);
        uint64_t valid_flags = O_APPEND | O_DIRECT | O_NOATIME | O_NONBLOCK;
        int error = operation.set_status_flags(valid_flags, arg);
        if (error) return SYSCALL_FAULT_(-error);
        if (handle->node->type & file_socket)
        {
            uint64_t flags;
            error = operation.status_flags(flags);
            if (error) return SYSCALL_FAULT_(-error);
            handle->node->flags = (handle->node->flags & ~valid_flags) | (flags & valid_flags);
            int ret = socket_apply_flags(handle->node, handle->node->flags);
            if (ret < 0) return SYSCALL_FAULT_(-ret);
        }
    }
        return 0;
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
    {
        LinuxFileLock request = {};
        void *user = reinterpret_cast<void *>(arg);
        if (!copy_from_user_pagedir(current_user_pagedir(), &request, user, sizeof(request)))
            return SYSCALL_FAULT_(EFAULT);
        uint64_t base = 0;
        if (request.whence == SEEK_CUR)
        {
            FdPositionScope position;
            int error = position.acquire(operation, NULL, false);
            if (error) return SYSCALL_FAULT_(-error);
            base = handle->offset;
        }
        else if (request.whence == SEEK_END)
        {
            vfs_update(handle->node);
            base = handle->node->size;
        }
        int error = operation.record_lock(cmd, request, base);
        if (error) return SYSCALL_FAULT_(-error);
        if (cmd == F_GETLK && !copy_to_user_pagedir(current_user_pagedir(), user, &request, sizeof(request)))
            return SYSCALL_FAULT_(EFAULT);
        return 0;
    }
    default: break;
    }
    return SYSCALL_FAULT_(EINVAL);
}

sys_(fork)
{
    return process_fork(regs, false, 0);
}

sys_(clone, uint64_t flags, uint64_t stack, int *parent_tid, int *child_tid, uint64_t tls)
{
    return linux_desktop_sandbox_clone(flags, stack, parent_tid, child_tid, tls, regs);
}

sys_(clone3, struct clone_args *cl_args, size_t size)
{
    if (size < 64) return SYSCALL_FAULT_(EINVAL);
    if (size > sizeof(struct clone_args)) size = sizeof(struct clone_args);

    struct clone_args args;
    page_directory_t *pagedir = current_user_pagedir();
    if (pagedir == NULL) return SYSCALL_FAULT_(EFAULT);
    memset(&args, 0, sizeof(args));
    if (!copy_from_user_pagedir(pagedir, &args, cl_args, size)) return SYSCALL_FAULT_(EFAULT);

    // pidfd is unused without CLONE_PIDFD; glibc also supplies parent_tid in
    // this field for clone fallback. Do not reject that otherwise valid call.
    // CLONE_NEWTIME uses the high bit of the legacy signal byte, but
    // clone3 supplies exit_signal separately. Leave TIME and PIDFD disabled.
    if (args.flags & (0x80ULL | 0x00001000ULL | 0x200000000ULL)) return SYSCALL_FAULT_(ENOSYS);
    if (args.set_tid_size) return SYSCALL_FAULT_(ENOSYS);
    if ((args.flags & 0xff) || args.exit_signal > 64) return SYSCALL_FAULT_(EINVAL);
    uint64_t flags = args.flags | args.exit_signal;

    uint64_t stack = args.stack;
    if (stack)
    {
        if (!args.stack_size || check_user_overflow(stack, args.stack_size)) return SYSCALL_FAULT_(EINVAL);
        stack += args.stack_size; // x86 stacks grow down from the upper bound.
    }
    else if (args.stack_size || (flags & 0x100)) return SYSCALL_FAULT_(EINVAL);
    int     *parent_tid = (args.parent_tid != 0) ? (int *)(uintptr_t)args.parent_tid : NULL;
    int     *child_tid  = (args.child_tid != 0)  ? (int *)(uintptr_t)args.child_tid  : NULL;
    uint64_t tls        = args.tls;

    return linux_desktop_sandbox_clone(flags, stack, parent_tid, child_tid, tls, regs);
}

sys_(unshare, uint64_t flags)
{
    uint64_t result = process_unshare_user_namespace(flags);
    tcb_t task = get_current_task();
    if (linux_desktop_sandbox_trace(task))
        try_write_serial_fmt("[codex-sandbox] unshare pid=%llu flags=%llx result=%lld\n",
                             (unsigned long long)task->parent_group->pid,
                             (unsigned long long)flags, (long long)result);
    return result;
}

sys_(get_tid)
{
    tcb_t task = get_current_task();
    return linux_thread_tid(task, linux_process_scope(task->parent_group));
}

sys_(set_tid_address, int *tidptr)
{
    tcb_t task = get_current_task();
    if (task == NULL) return SYSCALL_FAULT_(ESRCH);

    task->clear_child_tid = (uint64_t)tidptr;
    task->tid_directory   = task->parent_group != NULL ? task->parent_group->pagedir : NULL;
    return linux_thread_tid(task, linux_process_scope(task->parent_group));
}

sys_(futex, uint32_t *uaddr, int op, uint32_t val, const struct timespec *timeout, uint32_t *uaddr2, uint32_t val3)
{
    (void)uaddr2;
    int cmd = op & 0x7f;
    bool private_key = (op & 128) != 0;
    if (cmd == FUTEX_WAKE || cmd == 10 /* FUTEX_WAKE_BITSET */)
    {
        if ((int32_t)val < 0) return SYSCALL_FAULT_(EINVAL);
        return futex_wake_user(current_user_pagedir(), uaddr, private_key, val,
                               cmd == FUTEX_WAKE ? ~0U : val3);
    }
    if (cmd != FUTEX_WAIT && cmd != FUTEX_WAIT_BITSET) return SYSCALL_FAULT_(ENOSYS);
    uint64_t deadline = ~0ULL;
    if (timeout)
    {
        struct timespec requested;
        if (!copy_from_user_pagedir(current_user_pagedir(), &requested, timeout, sizeof(requested)))
            return SYSCALL_FAULT_(EFAULT);
        if (requested.tv_sec < 0 || requested.tv_nsec < 0 || requested.tv_nsec >= 1000000000)
            return SYSCALL_FAULT_(EINVAL);
        uint64_t ns = (uint64_t)requested.tv_sec > (~0ULL - requested.tv_nsec) / 1000000000 ? ~0ULL :
                       (uint64_t)requested.tv_sec * 1000000000 + requested.tv_nsec;
        uint64_t now = bootNanoTime();
        if (cmd == FUTEX_WAIT_BITSET)
        {
            uint64_t clock_now = (op & 256) ? realtime_ns() : now;
            ns = ns > clock_now ? ns - clock_now : 0;
        }
        deadline = ns > ~0ULL - now ? ~0ULL : now + ns;
    }
    return futex_wait_user(current_user_pagedir(), uaddr, val, private_key,
                           cmd == FUTEX_WAIT ? ~0U : val3, deadline);
}

sys_(vfork)
{
    return process_fork(regs, true, 0);
}

sys_(execve, char *path, char **argv, char **envp)
{
    if (unlikely(path == NULL)) return SYSCALL_FAULT_(EINVAL);
    return process_execve(path, argv, envp);
}

sys_(fstat, int fd, struct stat *buf)
{
    if (unlikely(buf == NULL)) return SYSCALL_FAULT_(EINVAL);

    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (unlikely(handle == NULL)) return SYSCALL_FAULT_(EBADF);
    struct stat kstat;
    uint64_t ret = fill_stat_from_node(handle->node, &kstat);
    if ((int64_t)ret < 0) return ret;
    return copy_stat_to_user(buf, &kstat);
}

sys_(time, int64_t *timer)
{
    int64_t timestamp = (int64_t)(realtime_ns() / 1000000000ULL);
    if (timer != NULL && !copy_to_user_pagedir(current_user_pagedir(), timer, &timestamp, sizeof(timestamp)))
        return SYSCALL_FAULT_(EFAULT);
    return (uint64_t)timestamp;
}

sys_(gettimeofday, struct timeval *tv, void *tz)
{
    (void)tz;
    if (tv == NULL) return SYSCALL_FAULT_(EINVAL);

    struct timeval ktv;
    uint64_t now_ns = realtime_ns();
    ktv.tv_sec = (long)(now_ns / 1000000000ULL);
    ktv.tv_usec = (long)((now_ns % 1000000000ULL) / 1000ULL);
    if (!copy_to_user_pagedir(current_user_pagedir(), tv, &ktv, sizeof(ktv))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(getrusage, int who, struct rusage *usage)
{
    // Linux uses 0 for the calling process, 1 for the calling thread and
    // -1 for children. The latter is currently empty because retired child
    // CPU totals are not retained after wait4 collection.
    if (usage == NULL) return SYSCALL_FAULT_(EFAULT);
    if (who != 0 && who != 1 && who != -1) return SYSCALL_FAULT_(EINVAL);

    uint64_t runtime_ns = 0;
    if (who != -1) runtime_ns = scheduler_cpu_time_ns(who == 0);
    struct rusage result;
    memset(&result, 0, sizeof(result));
    result.ru_utime.tv_sec = (long)(runtime_ns / 1000000000ULL);
    result.ru_utime.tv_usec = (long)((runtime_ns % 1000000000ULL) / 1000ULL);
    if (!copy_to_user_pagedir(current_user_pagedir(), usage, &result, sizeof(result)))
        return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(clock_gettime, uint64_t arg0, struct timespec *ts)
{
    uint64_t nano;
    switch (arg0)
    {
    case 1:
    case 6:
    case 4:
    case 7: nano = bootNanoTime(); break;
    case 0:
    case 5: nano = realtime_ns(); break;
    case 2:
    case 3: nano = scheduler_cpu_time_ns(arg0 == 2); break;
    default: return SYSCALL_FAULT_(EINVAL);
    }
    struct timespec kts;
    kts.tv_sec = nano / 1000000000ULL;
    kts.tv_nsec = nano % 1000000000ULL;
    if (!ts || !copy_to_user_pagedir(current_user_pagedir(), ts, &kts, sizeof(kts)))
        return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(clock_getres)
{
    if (arg0 > 7) return SYSCALL_FAULT_(EINVAL);
    struct timespec *ts = (struct timespec *)arg1;
    if (ts == NULL) return 0;
    struct timespec kts;
    memset(&kts, 0, sizeof(kts));
    kts.tv_nsec = arg0 == 2 || arg0 == 3 ? 1 : 1000000;
    if (!copy_to_user_pagedir(current_user_pagedir(), ts, &kts, sizeof(kts))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(shutdown, int fd, int how)
{
    int ret = socket_shutdown(fd, how);
    if (ret < 0) return SYSCALL_FAULT_(-ret);
    return ret;
}


static bool linux_mkdir_path_exists(const char *path)
{
    tcb_t task = get_current_task();
    if (!task || !task->parent_group || !task->parent_group->linux_abi) return false;
    // Linux mkdir reports an existing entry without requiring write access to
    // that entry. In particular, mkdir -p must traverse an existing root/home.
    // Keep the recursive native VFS mkdir API and its write checks unchanged.
    vfs_node_t existing = vfs_open_no_follow(path);
    if (!existing) return false;
    vfs_close(existing);
    return true;
}

sys_(mkdir, char *name, uint64_t mode)
{
    if (name == NULL) return SYSCALL_FAULT_(EINVAL);
    char *user_path = NULL;
    int copy_ret = copy_string_from_user(&user_path, name, USER_PATH_MAX);
    if (copy_ret < 0) return SYSCALL_FAULT_((int)-copy_ret);

    char  *npath = vfs_cwd_path_build(user_path);
    free(user_path);
    if (npath == NULL) return SYSCALL_FAULT_(ENOMEM);
    if (linux_mkdir_path_exists(npath))
    {
        free(npath);
        return SYSCALL_FAULT_(EEXIST);
    }
    tcb_t task = get_current_task();
    pcb_t process = task->parent_group;
    uint16_t create_mode = (uint16_t)(mode & 07777 & ~task_fs_umask(task));
    errno_t created = process && process->linux_abi ?
                      vfs_mkdir_leaf_mode(npath, create_mode, current_uid(), current_gid()) :
                      vfs_mkdir_mode(npath, create_mode, current_uid(), current_gid());
    size_t ret = created != 0 ?
                 SYSCALL_FAULT_(vfs_last_error()) : 0;
    if (ret == 0)
    {
        vfs_node_t node = vfs_open(npath);
        if (node != NULL)
        {
            if (!ext4fs_owns_node(node))
            {
                stamp_node_owner(node);
                if (create_mode) node->mode = create_mode;
            }
            vfs_close(node);
        }
    }
    free(npath);
    return ret;
}

sys_(bind, int fd, const struct sockaddr *addr, socklen_t addrlen)
{
    if (addr == NULL) return SYSCALL_FAULT_(EINVAL);
    if (addrlen < sizeof(sa_family_t) || addrlen > sizeof(struct sockaddr_storage)) return SYSCALL_FAULT_(EINVAL);
    struct sockaddr_storage kaddr;
    memset(&kaddr, 0, sizeof(kaddr));
    if (!copy_from_user_pagedir(current_user_pagedir(), &kaddr, addr, addrlen)) return SYSCALL_FAULT_(EFAULT);
    if (!socket_address_length_valid((const struct sockaddr *)&kaddr, addrlen)) return SYSCALL_FAULT_(EINVAL);
    int ret = socket_bind(fd, (const struct sockaddr *)&kaddr, addrlen);
    if (ret < 0) return SYSCALL_FAULT_(-ret);
    return ret;
}

sys_(listen, int fd, int backlog)
{
    int ret = socket_listen(fd, backlog);
    if (ret < 0) return SYSCALL_FAULT_(-ret);
    return ret;
}

sys_(lseek, int fd, int64_t offset, size_t whence)
{
    FdOperation descriptor_pin;
    int descriptor_error = descriptor_pin.acquire(fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    if (gfx_prime_is_file(descriptor_pin.get()->node))
        return gfx_prime_seek(descriptor_pin.get()->node, offset, whence);
    FdPositionScope position;
    descriptor_error = position.acquire(descriptor_pin);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *handle = descriptor_pin.get();
    if (unlikely(handle == NULL)) return SYSCALL_FAULT_(EBADF);
    if (int error = vfs_check_caller_view(handle->node)) return SYSCALL_FAULT_(-error);
    if (handle->node->type & (file_socket | file_pipe)) return SYSCALL_FAULT_(ESPIPE);
    if (whence != SEEK_SET && whence != SEEK_CUR && procfs_file_has_dynamic_size(handle->node))
        return SYSCALL_FAULT_(EINVAL);

    uint64_t new_offset = 0;
    switch (whence)
    {
    case SEEK_SET:
        if (offset < 0) return SYSCALL_FAULT_(EINVAL);
        new_offset = (uint64_t)offset;
        break;
    case SEEK_CUR:
        if (!add_u64_i64(handle->offset, offset, &new_offset)) return SYSCALL_FAULT_(EINVAL);
        break;
    case SEEK_END:
        if (!add_u64_i64(handle->node->size, offset, &new_offset)) return SYSCALL_FAULT_(EINVAL);
        break;
    case SEEK_DATA:
        if (offset < 0) return SYSCALL_FAULT_(EINVAL);
        if (uint64_t(offset) >= handle->node->size) return SYSCALL_FAULT_(ENXIO);
        new_offset = (uint64_t)offset;
        break;
    case SEEK_HOLE:
        if (offset < 0) return SYSCALL_FAULT_(EINVAL);
        if (uint64_t(offset) >= handle->node->size) return SYSCALL_FAULT_(ENXIO);
        return handle->node->size;
    default: return SYSCALL_FAULT_(EINVAL);
    }

    handle->offset = (size_t)new_offset;
    return handle->offset;
}

sys_(umask, uint64_t mask)
{
    return task_fs_exchange_umask(get_current_task(), (uint16_t)mask);
}

static uint64_t select_common(int nfds, uint8_t *read, uint8_t *write, uint8_t *except,
                              const struct timeval *ktimeout)
{
    if (nfds < 0) return SYSCALL_FAULT_(EINVAL);
    size_t bitmap_bytes = 0;
    if (!user_bitmap_bytes((uint64_t)nfds, &bitmap_bytes)) return SYSCALL_FAULT_(EINVAL);

    page_directory_t *pagedir = current_user_pagedir();
    uint8_t *kread = NULL;
    uint8_t *kwrite = NULL;
    uint8_t *kexcept = NULL;
    if (bitmap_bytes > 0)
    {
        if (read)
        {
            kread = (uint8_t *)malloc(bitmap_bytes);
            if (kread == NULL) return SYSCALL_FAULT_(ENOMEM);
            if (!copy_from_user_pagedir(pagedir, kread, read, bitmap_bytes)) { free(kread); return SYSCALL_FAULT_(EFAULT); }
        }
        if (write)
        {
            kwrite = (uint8_t *)malloc(bitmap_bytes);
            if (kwrite == NULL) { free(kread); return SYSCALL_FAULT_(ENOMEM); }
            if (!copy_from_user_pagedir(pagedir, kwrite, write, bitmap_bytes)) { free(kread); free(kwrite); return SYSCALL_FAULT_(EFAULT); }
        }
        if (except)
        {
            kexcept = (uint8_t *)malloc(bitmap_bytes);
            if (kexcept == NULL) { free(kread); free(kwrite); return SYSCALL_FAULT_(ENOMEM); }
            if (!copy_from_user_pagedir(pagedir, kexcept, except, bitmap_bytes)) { free(kread); free(kwrite); free(kexcept); return SYSCALL_FAULT_(EFAULT); }
        }
    }

    size_t         complength = sizeof(struct pollfd);
    struct pollfd *comp       = (struct pollfd *)malloc(complength);
    if (comp == NULL) { free(kread); free(kwrite); free(kexcept); return SYSCALL_FAULT_(ENOMEM); }
    memset(comp, 0, complength);
    size_t compIndex = 0;
    if (kread)
    {
        for (int i = 0; i < nfds; i++)
        {
            if (select_bitmap(kread, i)) select_add(&comp, &compIndex, &complength, i, POLLIN);
        }
    }
    if (kwrite)
    {
        for (int i = 0; i < nfds; i++)
        {
            if (select_bitmap(kwrite, i)) select_add(&comp, &compIndex, &complength, i, POLLOUT);
        }
    }
    if (kexcept)
    {
        for (int i = 0; i < nfds; i++)
        {
            if (select_bitmap(kexcept, i)) select_add(&comp, &compIndex, &complength, i, POLLPRI | POLLERR);
        }
    }

    if (kread) memset(kread, 0, bitmap_bytes);
    if (kwrite) memset(kwrite, 0, bitmap_bytes);
    if (kexcept) memset(kexcept, 0, bitmap_bytes);

    size_t time = 0;
    if (ktimeout == NULL) { time = -1; }
    else if (ktimeout->tv_sec == -1 || ktimeout->tv_usec == -1) { time = -1; }
    else
    {
        if (ktimeout->tv_sec < 0 || ktimeout->tv_usec < 0 || ktimeout->tv_usec >= 1000000)
        {
            free(kread); free(kwrite); free(kexcept); free(comp);
            return SYSCALL_FAULT_(EINVAL);
        }
        size_t sec_ms = 0;
        size_t usec_with_rounding = 0;
        size_t usec_ms = 0;
        if (!checked_mul_size((size_t)ktimeout->tv_sec, 1000, &sec_ms) ||
            !checked_add_size((size_t)ktimeout->tv_usec, 999, &usec_with_rounding) ||
            !checked_add_size(sec_ms, usec_with_rounding / 1000, &usec_ms))
        {
            free(kread); free(kwrite); free(kexcept); free(comp);
            return SYSCALL_FAULT_(EINVAL);
        }
        time = usec_ms;
    }

    size_t res = poll_kernel_fds(comp, compIndex, time);

    if ((int64_t)res < 0)
    {
        free(kread); free(kwrite); free(kexcept); free(comp);
        return res;
    }

    size_t verify = 0;
    for (size_t i = 0; i < compIndex; i++)
    {
        if (!comp[i].revents) continue;
        if (comp[i].events & POLLIN && comp[i].revents & POLLIN)
        {
            if (kread) select_bitmap_set(kread, comp[i].fd);
            verify++;
        }
        if (comp[i].events & POLLOUT && comp[i].revents & POLLOUT)
        {
            if (kwrite) select_bitmap_set(kwrite, comp[i].fd);
            verify++;
        }
        if ((comp[i].events & POLLPRI && comp[i].revents & POLLPRI))
        {
            if (kexcept) select_bitmap_set(kexcept, comp[i].fd);
            verify++;
        }
    }

    if (kread && !copy_to_user_pagedir(pagedir, read, kread, bitmap_bytes))
    {
        free(kread); free(kwrite); free(kexcept); free(comp);
        return SYSCALL_FAULT_(EFAULT);
    }
    if (kwrite && !copy_to_user_pagedir(pagedir, write, kwrite, bitmap_bytes))
    {
        free(kread); free(kwrite); free(kexcept); free(comp);
        return SYSCALL_FAULT_(EFAULT);
    }
    if (kexcept && !copy_to_user_pagedir(pagedir, except, kexcept, bitmap_bytes))
    {
        free(kread); free(kwrite); free(kexcept); free(comp);
        return SYSCALL_FAULT_(EFAULT);
    }

    free(kread);
    free(kwrite);
    free(kexcept);
    free(comp);
    return verify;
}

sys_(select, int nfds, uint8_t *read, uint8_t *write, uint8_t *except, struct timeval *timeout)
{
    struct timeval ktimeout;
    const struct timeval *ktimeout_ptr = NULL;
    if (timeout != NULL)
    {
        if (!copy_from_user_pagedir(current_user_pagedir(), &ktimeout, timeout, sizeof(ktimeout)))
            return SYSCALL_FAULT_(EFAULT);
        ktimeout_ptr = &ktimeout;
    }

    return select_common(nfds, read, write, except, ktimeout_ptr);
}

sys_(pselect6, uint64_t nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timespec *timeout,
     WeirdPselect6 *weirdPselect6)
{
    size_t bitmap_bytes = 0;
    if (!user_bitmap_bytes(nfds, &bitmap_bytes)) return SYSCALL_FAULT_(EINVAL);
    page_directory_t *pagedir = current_user_pagedir();
    if (readfds && !user_range_mapped(pagedir, readfds, bitmap_bytes)) { return SYSCALL_FAULT_(EFAULT); }
    if (writefds && !user_range_mapped(pagedir, writefds, bitmap_bytes)) { return SYSCALL_FAULT_(EFAULT); }
    if (exceptfds && !user_range_mapped(pagedir, exceptfds, bitmap_bytes)) { return SYSCALL_FAULT_(EFAULT); }

    WeirdPselect6 kweird;
    memset(&kweird, 0, sizeof(kweird));
    if (weirdPselect6 != NULL &&
        !copy_from_user_pagedir(pagedir, &kweird, weirdPselect6, sizeof(kweird)))
    {
        return SYSCALL_FAULT_(EFAULT);
    }
    size_t    sigsetsize = kweird.ss_len;
    sigset_t *sigmask    = kweird.ss;
    if (sigmask != NULL && sigsetsize < sizeof(sigset_t)) { return SYSCALL_FAULT_(EINVAL); }
    sigset_t origmask = 0;
    if (sigmask)
    {
        sigset_t requested_mask = 0;
        if (!copy_from_user_pagedir(pagedir, &requested_mask, sigmask, sizeof(requested_mask)))
        {
            return SYSCALL_FAULT_(EFAULT);
        }
        signal_setmask(SIG_SETMASK, &requested_mask, &origmask);
    }
    struct timeval timeoutConv;
    const struct timeval *timeoutPtr = NULL;
    if (timeout)
    {
        struct timespec ktimeout;
        if (!copy_from_user_pagedir(pagedir, &ktimeout, timeout, sizeof(ktimeout)))
        {
            if (sigmask) { signal_setmask(SIG_SETMASK, &origmask, NULL); }
            return SYSCALL_FAULT_(EFAULT);
        }
        if (ktimeout.tv_sec < 0 || ktimeout.tv_nsec < 0 || ktimeout.tv_nsec >= 1000000000L)
        {
            if (sigmask) { signal_setmask(SIG_SETMASK, &origmask, NULL); }
            return SYSCALL_FAULT_(EINVAL);
        }
        timeoutConv =
            (struct timeval){.tv_sec = (long)ktimeout.tv_sec, .tv_usec = (long)(ktimeout.tv_nsec / 1000)};
        timeoutPtr = &timeoutConv;
    }

    size_t ret = select_common((int)nfds, (uint8_t *)readfds, (uint8_t *)writefds, (uint8_t *)exceptfds,
                               timeoutPtr);
    if (sigmask) { signal_setmask(SIG_SETMASK, &origmask, NULL); }
    return ret;
}


struct linux_dirent64 {
    uint64_t       d_ino;
    int64_t        d_off;
    unsigned short d_reclen;
    unsigned char  d_type;
    char           d_name[1];
} __attribute__((packed));

static uint64_t procfs_read_numeric_directory(fd_file_handle *handle, void *dents, size_t size,
                                             bool native, bool &handled)
{
    ProcfsDirectoryEntry *entries = NULL;
    size_t count = 0;
    int result = procfs_numeric_directory_snapshot(handle->node, &entries, &count);
    handled = result != 0;
    if (result <= 0) return uint64_t(result);
    size_t written = 0;
    uint64_t returned = 0;
    for (size_t index = 0; index < count; ++index)
    {
        const ProcfsDirectoryEntry &entry = entries[index];
        if (entry.cookie <= handle->offset) continue;
        size_t length = strlen(entry.name);
        size_t reclen = native ? sizeof(struct dirent) : (offsetof(linux_dirent64, d_name) + length + 8) & ~size_t(7);
        if (reclen > size - written)
        {
            returned = written ? written : SYSCALL_FAULT_(EINVAL);
            break;
        }
        char record[sizeof(struct dirent)];
        memset(record, 0, sizeof(record));
        if (native)
        {
            auto *output = reinterpret_cast<struct dirent *>(record);
            output->d_ino = entry.inode;
            output->d_off = entry.cookie;
            output->d_reclen = reclen;
            output->d_type = entry.type;
            strncpy(output->d_name, entry.name, sizeof(output->d_name) - 1);
        }
        else
        {
            auto *output = reinterpret_cast<linux_dirent64 *>(record);
            output->d_ino = entry.inode;
            output->d_off = entry.cookie;
            output->d_reclen = reclen;
            output->d_type = entry.type;
            strncpy(output->d_name, entry.name, length);
        }
        // Snapshotting, allocation and copying user pages all occur outside
        // the directory spin lock; only complete records advance the cookie.
        if (!copy_to_user_pagedir(current_user_pagedir(), static_cast<uint8_t *>(dents) + written, record, reclen))
        {
            returned = written ? written : SYSCALL_FAULT_(EFAULT);
            break;
        }
        written += reclen;
        returned = written;
        handle->offset = entry.cookie;
    }
    free(entries);
    return returned;
}

sys_(getdents, int fd, struct dirent *dents, size_t size)
{
    if (size == 0) return 0;
    if (dents == NULL) return SYSCALL_FAULT_(EINVAL);
    page_directory_t *pagedir = current_user_pagedir();
    if (!user_range_mapped(pagedir, dents, size)) return SYSCALL_FAULT_(EFAULT);

    FdOperation descriptor_pin;
    int descriptor_error = descriptor_pin.acquire(fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    FdPositionScope position;
    descriptor_error = position.acquire(descriptor_pin);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *handle = descriptor_pin.get();
    if (unlikely(handle == NULL)) { return SYSCALL_FAULT_(EBADF); }
    if (handle->node->type != file_dir) { return SYSCALL_FAULT_(ENOTDIR); }
    if (int error = check_directory_view(handle->node)) return SYSCALL_FAULT_(-error);
    if (!vfs_check_access(handle->node, NULL, IME_FILE_LIST)) return SYSCALL_FAULT_(vfs_last_error());
    // Dynamic directories are opened before their new descriptor is installed.
    // Refresh before consuming the cursor so /proc/self/fd includes this fd,
    // and an intervening stat cannot insert it behind an existing read cursor.
    // The position scope is preemptible; refresh may allocate and take VFS locks.
    vfs_update(handle->node);
    if (permissions_file_error()) return SYSCALL_FAULT_(permissions_file_error());
    bool numeric_directory;
    uint64_t numeric_result = procfs_read_numeric_directory(handle, dents, size, true, numeric_directory);
    if (numeric_directory) return numeric_result;
    size_t   max_dents_num = size / sizeof(struct dirent);
    size_t   read_count    = 0;
    uint64_t offset        = 0;
    vfs_node_t child_node;
    vfs_child_lock();
    // Count and enumerate the same protected directory list. File syscalls
    // may be preempted; a cached count must not traverse detached child nodes.
    size_t child_count = (uint64_t)list_length(handle->node->child);
    list_foreach(handle->node->child, i)
    {
        if (offset < handle->offset) { goto next; }
        if (handle->offset >= (child_count * sizeof(struct dirent))) { break; }
        if (read_count >= max_dents_num) { break; }
        child_node = (vfs_node_t)i->data;
        struct dirent kd;
        memset(&kd, 0, sizeof(kd));
        kd.d_ino    = (long)child_node->inode;
        kd.d_off    = (long)handle->offset;
        kd.d_reclen = sizeof(struct dirent);
        kd.d_type = dirent_type_from_node(child_node);
        strncpy(kd.d_name, child_node->name, sizeof(kd.d_name) - 1);
        if (!copy_to_user_pagedir(pagedir, &dents[read_count], &kd, sizeof(kd)))
        {
            vfs_child_unlock();
            return read_count > 0 ? read_count * sizeof(struct dirent) : SYSCALL_FAULT_(EFAULT);
        }
        handle->offset += sizeof(struct dirent);
        read_count++;
    next:
        offset += sizeof(struct dirent);
    }
    vfs_child_unlock();
    return read_count * sizeof(struct dirent);
}

sys_(getdents64, int fd, void *dents, size_t size)
{
    if (size == 0) return 0;
    if (dents == NULL) return SYSCALL_FAULT_(EINVAL);
    page_directory_t *pagedir = current_user_pagedir();
    if (!user_range_mapped(pagedir, dents, size)) return SYSCALL_FAULT_(EFAULT);

    FdOperation descriptor_pin;
    int descriptor_error = descriptor_pin.acquire(fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    FdPositionScope position;
    descriptor_error = position.acquire(descriptor_pin);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *handle = descriptor_pin.get();
    if (unlikely(handle == NULL)) { return SYSCALL_FAULT_(EBADF); }
    if (handle->node->type != file_dir) { return SYSCALL_FAULT_(ENOTDIR); }
    if (int error = check_directory_view(handle->node)) return SYSCALL_FAULT_(-error);
    if (!vfs_check_access(handle->node, NULL, IME_FILE_LIST)) return SYSCALL_FAULT_(vfs_last_error());

    // Match getdents: publish current dynamic children before reading offsets.
    vfs_update(handle->node);
    if (permissions_file_error()) return SYSCALL_FAULT_(permissions_file_error());
    bool numeric_directory;
    uint64_t numeric_result = procfs_read_numeric_directory(handle, dents, size, false, numeric_directory);
    if (numeric_directory) return numeric_result;
    size_t written = 0;
    size_t offset = 0;
    vfs_child_lock();
    list_foreach(handle->node->child, i)
    {
        vfs_node_t child_node = (vfs_node_t)i->data;
        size_t name_len = strlen(child_node->name);
        if (name_len > 255) name_len = 255;
        size_t reclen = offsetof(struct linux_dirent64, d_name) + name_len + 1;
        uint64_t aligned_reclen = 0;
        if (!align_up_u64(reclen, 8, &aligned_reclen) || aligned_reclen > sizeof(struct dirent))
        {
            vfs_child_unlock();
            return written > 0 ? written : SYSCALL_FAULT_(EINVAL);
        }
        reclen = (size_t)aligned_reclen;

        if (offset < handle->offset)
        {
            offset += reclen;
            continue;
        }
        if (written + reclen > size)
        {
            vfs_child_unlock();
            return written > 0 ? written : SYSCALL_FAULT_(EINVAL);
        }

        char record[sizeof(struct dirent)];
        memset(record, 0, sizeof(record));
        struct linux_dirent64 *kd = (struct linux_dirent64 *)record;
        kd->d_ino = (uint64_t)child_node->inode;
        kd->d_off = (int64_t)(offset + reclen);
        kd->d_reclen = (unsigned short)reclen;
        kd->d_type = dirent_type_from_node(child_node);
        strncpy(kd->d_name, child_node->name, name_len);

        if (!copy_to_user_pagedir(pagedir, (uint8_t *)dents + written, record, reclen))
        {
            vfs_child_unlock();
            return written > 0 ? written : SYSCALL_FAULT_(EFAULT);
        }
        written += reclen;
        offset += reclen;
        handle->offset = offset;
    }
    vfs_child_unlock();
    return written;
}

sys_(newfstatat, int dirfd, char *pathname, struct stat *buf, uint64_t flags)
{
    // glibc 2.35 implements fstat using newfstatat(fd, "", ..., AT_EMPTY_PATH).
    // Such an fd may name a regular file or an O_PATH handle, not a directory.
    constexpr uint64_t no_automount = 0x800;
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | no_automount)) return SYSCALL_FAULT_(EINVAL);
    if (buf == NULL) return SYSCALL_FAULT_(EFAULT);

    char *kpath = NULL;
    if (pathname != NULL)
    {
        int path_ret = copy_string_from_user(&kpath, pathname, USER_PATH_MAX);
        if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);
    }
    else if (!(flags & AT_EMPTY_PATH))
        return SYSCALL_FAULT_(EFAULT);

    if (kpath == NULL || kpath[0] == '\0')
    {
        if (!(flags & AT_EMPTY_PATH))
        {
            free(kpath);
            return SYSCALL_FAULT_(ENOENT);
        }
        if (dirfd != AT_FDCWD)
        {
            free(kpath);
            // Reuse fstat's operation pin and paged user copy, including O_PATH
            // and unlinked files. Do not reconstruct a pathname from the fd.
            return sys_fstat(dirfd, buf, 0, 0, 0, 0, regs);
        }
    }

    struct stat kstat;
    uint64_t ret = stat_path_at(dirfd, kpath, !(flags & AT_SYMLINK_NOFOLLOW), &kstat);
    free(kpath);
    if ((int64_t)ret < 0) return ret;
    return copy_stat_to_user(buf, &kstat);
}

sys_(statx, int dirfd, char *pathname, uint64_t flags, uint64_t mask, struct statx *buff)
{
    constexpr uint64_t no_automount = 0x800, sync_type = 0x6000;
    if ((flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | no_automount | sync_type)) ||
        (flags & sync_type) == sync_type || (mask & 0x80000000)) return SYSCALL_FAULT_(EINVAL);
    if (buff == NULL || (pathname == NULL && !(flags & AT_EMPTY_PATH))) return SYSCALL_FAULT_(EFAULT);

    struct stat simple;
    char *path = NULL;
    if (pathname)
    {
        int error = copy_string_from_user(&path, pathname, USER_PATH_MAX);
        if (error < 0) return SYSCALL_FAULT_(-error);
    }
    bool empty = path == NULL || path[0] == '\0';
    if (empty && !(flags & AT_EMPTY_PATH))
    {
        free(path);
        return SYSCALL_FAULT_(ENOENT);
    }

    uint64_t ret;
    if (empty && dirfd != AT_FDCWD)
    {
        free(path);
        FdOperation descriptor;
        int error = descriptor.acquire(dirfd);
        if (error) return SYSCALL_FAULT_(-error);
        fd_file_handle *handle = descriptor.get();
        if (!handle || !handle->node) return SYSCALL_FAULT_(EBADF);
        // libuv implements fstat with statx(fd, "", AT_EMPTY_PATH). An open
        // descriptor remains authoritative after unlink or rename.
        ret = fill_stat_from_node(handle->node, &simple);
    }
    else
    {
        ret = stat_path_at(dirfd, path, !(flags & AT_SYMLINK_NOFOLLOW), &simple);
        free(path);
    }
    if ((int64_t)ret < 0) return ret;

    struct statx kstatx;
    memset(&kstatx, 0, sizeof(kstatx));
    kstatx.stx_mask            = 0x7ff; // STATX_BASIC_STATS; no synthetic birth time.
    kstatx.stx_blksize         = simple.st_blksize;
    kstatx.stx_attributes      = 0;
    kstatx.stx_nlink           = simple.st_nlink;
    kstatx.stx_uid             = simple.st_uid;
    kstatx.stx_gid             = simple.st_gid;
    kstatx.stx_mode            = simple.st_mode;
    kstatx.stx_ino             = simple.st_ino;
    kstatx.stx_size            = simple.st_size;
    kstatx.stx_blocks          = simple.st_blocks;
    kstatx.stx_attributes_mask = 0;

    kstatx.stx_atime.tv_sec  = (long)simple.st_atim.tv_sec;
    kstatx.stx_atime.tv_nsec = simple.st_atim.tv_nsec;

    kstatx.stx_ctime.tv_sec  = (long)simple.st_ctim.tv_sec;
    kstatx.stx_ctime.tv_nsec = simple.st_ctim.tv_nsec;

    kstatx.stx_mtime.tv_sec  = (long)simple.st_mtim.tv_sec;
    kstatx.stx_mtime.tv_nsec = simple.st_mtim.tv_nsec;

    if (!copy_to_user_pagedir(current_user_pagedir(), buff, &kstatx, sizeof(kstatx))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(pipe2, int *pipefd, uint64_t flags)
{
    if ((flags & ~(O_CLOEXEC | O_NONBLOCK)) != 0) return SYSCALL_FAULT_(EINVAL);
    if (pipefd == NULL) return SYSCALL_FAULT_(EINVAL);
    bool kernel_pipefd = regs == NULL;
    if (!kernel_pipefd && !user_range_mapped(current_user_pagedir(), pipefd, sizeof(int) * 2))
        return SYSCALL_FAULT_(EFAULT);

    vfs_node_t node_input, node_output;
    int ret = pipefs_create_pair(&node_input, &node_output);
    if (ret < 0) return SYSCALL_FAULT_(-ret);

    pcb_t process = get_current_task()->parent_group;
    fd_file_handle *handle_in = (fd_file_handle *)calloc(1, sizeof(fd_file_handle));
    fd_file_handle *handle_out = (fd_file_handle *)calloc(1, sizeof(fd_file_handle));
    if (!handle_in || !handle_out)
    {
        free(handle_in); free(handle_out);
        vfs_close(node_input); vfs_close(node_output);
        return SYSCALL_FAULT_(ENOMEM);
    }
    handle_in->node = node_input;
    handle_in->flags = (flags & ~O_ACCMODE) | O_RDONLY;
    node_input->flags = handle_in->flags;
    handle_out->node = node_output;
    handle_out->flags = (flags & ~O_ACCMODE) | O_WRONLY;
    node_output->flags = handle_out->flags;
    FdOperation input, output;
    int input_fd = input.install(process, handle_in, 0, false);
    if (input_fd < 0)
    {
        fd_retire_handle(handle_in); fd_retire_handle(handle_out);
        return SYSCALL_FAULT_(-input_fd);
    }
    int output_fd = output.install(process, handle_out, 0, false);
    if (output_fd < 0)
    {
        if (fd_file_handle *removed = fd_detach_descriptor_if(process, size_t(input_fd), handle_in))
            fd_retire_handle(removed);
        fd_retire_handle(handle_out);
        return SYSCALL_FAULT_(-output_fd);
    }
    int kpipefd[2] = {input_fd, output_fd};
    if (kernel_pipefd) memcpy(pipefd, kpipefd, sizeof(kpipefd));
    else if (!copy_to_user_pagedir(current_user_pagedir(), pipefd, kpipefd, sizeof(kpipefd)))
    {
        if (fd_file_handle *removed = fd_detach_descriptor_if(process, size_t(input_fd), handle_in))
            fd_retire_handle(removed);
        if (fd_file_handle *removed = fd_detach_descriptor_if(process, size_t(output_fd), handle_out))
            fd_retire_handle(removed);
        return SYSCALL_FAULT_(EFAULT);
    }

    return 0;
}

sys_(pipe, int *pipefd)
{
    return sys_pipe2(pipefd, 0, 0, 0, 0, 0, regs);
}

sys_(unlink)
{
    char *name = (char *)arg0;
    if (name == NULL) return SYSCALL_FAULT_(EINVAL);
    char *user_path = NULL;
    int copy_ret = copy_string_from_user(&user_path, name, USER_PATH_MAX);
    if (copy_ret < 0) return SYSCALL_FAULT_((int)-copy_ret);

    char      *npath = vfs_cwd_path_build(user_path);
    free(user_path);
    if (npath == NULL) return SYSCALL_FAULT_(ENOMEM);
    vfs_node_t node  = vfs_open_no_follow(npath);
    if (node == NULL) { free(npath); return SYSCALL_FAULT_(ENOENT); }
    if (node->type == file_dir)
    {
        vfs_close(node);
        free(npath);
        // Linux reports EISDIR so libc remove() can retry with rmdir().
        return SYSCALL_FAULT_(EISDIR);
    }
    size_t ret = vfs_delete_owned(node) == VFS_STATUS_SUCCESS ? 0 : SYSCALL_FAULT_(vfs_last_error());
    free(npath);
    return ret;
}

sys_(rmdir)
{
    char *name = (char *)arg0;
    if (name == NULL) return SYSCALL_FAULT_(EINVAL);
    char *user_path = NULL;
    int copy_ret = copy_string_from_user(&user_path, name, USER_PATH_MAX);
    if (copy_ret < 0) return SYSCALL_FAULT_((int)-copy_ret);

    char      *n_name = vfs_cwd_path_build(user_path);
    free(user_path);
    if (n_name == NULL) return SYSCALL_FAULT_(ENOMEM);
    vfs_node_t node   = vfs_open_no_follow(n_name);
    if (node == NULL) { free(n_name); return SYSCALL_FAULT_(ENOENT); }
    if (node->type != file_dir)
    {
        vfs_close(node);
        free(n_name);
        return SYSCALL_FAULT_(ENOTDIR);
    }
    size_t ret = vfs_delete_owned(node) == VFS_STATUS_SUCCESS ? 0 : SYSCALL_FAULT_(vfs_last_error());
    free(n_name);
    return ret;
}

sys_(unlinkat)
{
    constexpr int at_removedir = 0x200;
    int   dirfd = (int)arg0;
    char *name  = (char *)arg1;
    int   flags = (int)arg2;
    if (flags & ~at_removedir) return SYSCALL_FAULT_(EINVAL);
    if (name == NULL) return SYSCALL_FAULT_(EINVAL);
    char *path = NULL;
    int path_ret = resolve_user_path_at(dirfd, name, &path);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);
    if (!path) return -ENOENT;

    vfs_node_t node = vfs_open_no_follow(path);
    if (node == NULL)
    {
        free(path);
        return SYSCALL_FAULT_(ENOENT);
    }
    bool remove_directory = (flags & at_removedir) != 0;
    if (remove_directory ? node->type != file_dir : node->type == file_dir)
    {
        vfs_close(node);
        free(path);
        return SYSCALL_FAULT_(remove_directory ? ENOTDIR : EISDIR);
    }

    uint64_t ret = vfs_delete_owned(node) == VFS_STATUS_SUCCESS ? 0 : SYSCALL_FAULT_(vfs_last_error());
    free(path);
    return ret;
}

static uint64_t access_kernel_path(const char *path, uint64_t mode, bool no_follow = false)
{
    if (mode & ~7ULL) return SYSCALL_FAULT_(EINVAL);
    vfs_node_t node = no_follow ? vfs_open_no_follow(path) : vfs_open(path);
    if (!node) return SYSCALL_FAULT_(permissions_file_error() ? vfs_last_error() : ENOENT);
    // There is no separate execute bit in the seven-capability model. Checking
    // execute/search requires the ability to read the executable or list the directory.
    int operation = (mode & 2) ? ((mode & 5) ? IME_FILE_READ_WRITE : IME_FILE_WRITE) :
        (mode & 5) ? ((node->type & file_dir) ? IME_FILE_LIST : IME_FILE_READ) : IME_FILE_STAT;
    uint64_t result = vfs_check_access(node, NULL, operation) ? 0 : SYSCALL_FAULT_(vfs_last_error());
    vfs_close(node);
    return result;
}

sys_(access, char *filename)
{
    if (filename == NULL) return SYSCALL_FAULT_(EINVAL);
    char *user_path = NULL;
    int ret = copy_string_from_user(&user_path, filename, USER_PATH_MAX);
    if (ret < 0) return SYSCALL_FAULT_((int)-ret);

    char *path = vfs_cwd_path_build(user_path);
    free(user_path);
    if (path == NULL) return SYSCALL_FAULT_(ENOMEM);

    uint64_t stat_ret = access_kernel_path(path, arg1);
    if (busybox_debug_current_linux_abi())
    {
        write_serial_fmt("[busybox-debug] access path=%s ret=%lld\n", path, (long long)stat_ret);
    }
    if (!strncmp(path, "/proc/self/ns/", sizeof("/proc/self/ns/") - 1))
    {
        tcb_t task = get_current_task();
        if (linux_desktop_sandbox_trace(task))
            try_write_serial_fmt("[codex-sandbox] access-ns pid=%llu path=%s ret=%lld\n",
                                 task->parent_group->pid, path, (long long)stat_ret);
    }
    free(path);
    return stat_ret;
}

sys_(faccessat)
{
    int      dirfd    = arg0;
    char    *pathname = (char *)arg1;
    uint64_t mode     = arg2;
    if (pathname == NULL) return SYSCALL_FAULT_(EINVAL);

    char *resolved = NULL;
    int path_ret = resolve_user_path_at(dirfd, pathname, &resolved);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);

    uint64_t ret = access_kernel_path(resolved, mode);
    if (busybox_debug_current_linux_abi())
    {
        write_serial_fmt("[busybox-debug] faccessat dirfd=%d path=%s mode=0x%llx ret=%lld\n",
                         dirfd,
                         resolved,
                         (unsigned long long)mode,
                         (long long)ret);
    }

    free(resolved);

    return ret;
}

sys_(faccessat2)
{
    uint64_t dirfd    = arg0;
    char    *pathname = (char *)arg1;
    uint64_t mode     = arg2;
    uint64_t flag     = arg3;
    if (pathname == NULL) return SYSCALL_FAULT_(EINVAL);

    char *resolved = NULL;
    int path_ret = resolve_user_path_at(dirfd, pathname, &resolved);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);

    uint64_t ret = access_kernel_path(resolved, mode, flag & AT_SYMLINK_NOFOLLOW);
    if (busybox_debug_current_linux_abi())
    {
        write_serial_fmt("[busybox-debug] faccessat2 dirfd=%llu path=%s mode=0x%llx flags=0x%llx ret=%lld\n",
                         (unsigned long long)dirfd,
                         resolved,
                         (unsigned long long)mode,
                         (unsigned long long)flag,
                         (long long)ret);
    }

    free(resolved);

    return ret;
}

sys_(openat)
{
    return open_user_path_at(int(arg0), (char *)arg1, arg2, arg3);
}

sys_(mkdirat, int dirfd, char *pathname, uint64_t mode)
{
    if (pathname == NULL) return SYSCALL_FAULT_(EINVAL);

    char *resolved = NULL;
    int path_ret = resolve_user_path_at(dirfd, pathname, &resolved);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);

    if (linux_mkdir_path_exists(resolved))
    {
        free(resolved);
        return SYSCALL_FAULT_(EEXIST);
    }

    tcb_t task = get_current_task();
    pcb_t process = task->parent_group;
    uint16_t create_mode = (uint16_t)(mode & 07777 & ~task_fs_umask(task));
    errno_t ret = process && process->linux_abi ?
                  vfs_mkdir_leaf_mode(resolved, create_mode, current_uid(), current_gid()) : vfs_mkdir(resolved);
    free(resolved);
    return ret == VFS_STATUS_SUCCESS ? 0 : SYSCALL_FAULT_(vfs_last_error());
}

sys_(copy_file_range, int fd_in, uint64_t *off_in, int fd_out, uint64_t *off_out, size_t len, uint64_t flags)
{
    if (flags != 0) { return SYSCALL_FAULT_(EINVAL); }
    if (len == 0) return 0;

    pcb_t process = get_current_task()->parent_group;
    page_directory_t *pagedir = process->pagedir;
    FdOperation source_pin, destination_pin;
    int descriptor_error = source_pin.acquire(fd_in);
    if (!descriptor_error) descriptor_error = destination_pin.acquire(fd_out);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    FdPositionScope position;
    descriptor_error = position.acquire(source_pin, &destination_pin, off_in == NULL, off_out == NULL);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *src_handle = source_pin.get();
    fd_file_handle *dst_handle = destination_pin.get();
    if (src_handle == NULL || dst_handle == NULL) { return SYSCALL_FAULT_(EBADF); }
    if (src_handle->node == NULL || dst_handle->node == NULL) return SYSCALL_FAULT_(EBADF);
    if (src_handle->node->type & (file_socket | file_pipe) || dst_handle->node->type & (file_socket | file_pipe))
        return SYSCALL_FAULT_(EINVAL);


    uint64_t src_offset = src_handle->offset;
    uint64_t dst_offset = dst_handle->offset;
    if (off_in != NULL && !copy_from_user_pagedir(pagedir, &src_offset, off_in, sizeof(src_offset)))
        return SYSCALL_FAULT_(EFAULT);
    if (off_out != NULL && !copy_from_user_pagedir(pagedir, &dst_offset, off_out, sizeof(dst_offset)))
        return SYSCALL_FAULT_(EFAULT);

    if (src_handle->node->size != (uint64_t)-1 && src_offset >= src_handle->node->size) return 0;

    size_t remaining = len;
    if (src_handle->node->size != (uint64_t)-1)
    {
        uint64_t available = src_handle->node->size - src_offset;
        if ((uint64_t)remaining > available) remaining = (size_t)available;
    }

    uint8_t *buffer = (uint8_t *)malloc(SENDFILE_BUF_SIZE);
    if (buffer == NULL) return SYSCALL_FAULT_(ENOMEM);

    size_t copy_total = 0;
    int copy_error = 0;
    while (remaining > 0)
    {
        size_t chunk = remaining < SENDFILE_BUF_SIZE ? remaining : SENDFILE_BUF_SIZE;
        size_t got = vfs_read(src_handle->node, buffer, src_offset, chunk);
        if ((ssize_t)got < 0)
        {
            copy_error = got == (size_t)VFS_STATUS_FAILED ? vfs_last_error() : (int)-(ssize_t)got;
            break;
        }
        if (got == 0) break;

        size_t wrote = vfs_write(dst_handle->node, buffer, dst_offset, got);
        if ((ssize_t)wrote < 0)
        {
            copy_error = wrote == (size_t)VFS_STATUS_FAILED ? vfs_last_error() : (int)-(ssize_t)wrote;
            break;
        }
        if (wrote == 0) break;

        src_offset += wrote;
        dst_offset += wrote;
        copy_total += wrote;
        remaining -= wrote;
        if (wrote < got) break;
    }

    vfs_update(dst_handle->node);
    free(buffer);

    // Commit all successful bytes even if a later chunk or offset copy fails.
    // Explicit offsets must never change the shared description's cursor.
    if (off_in == NULL) src_handle->offset = (size_t)src_offset;
    if (off_out == NULL) dst_handle->offset = (size_t)dst_offset;
    if (off_in != NULL)
    {
        if (!copy_to_user_pagedir(pagedir, off_in, &src_offset, sizeof(src_offset)))
            return copy_total ? copy_total : SYSCALL_FAULT_(EFAULT);
    }

    if (off_out != NULL)
    {
        if (!copy_to_user_pagedir(pagedir, off_out, &dst_offset, sizeof(dst_offset)))
            return copy_total ? copy_total : SYSCALL_FAULT_(EFAULT);
    }

    return copy_total || !copy_error ? copy_total : SYSCALL_FAULT_(copy_error);
}

sys_(pread, int fd, uint8_t *buffer, size_t size, uint64_t offset)
{
    if (unlikely(fd < 0 || buffer == NULL)) return SYSCALL_FAULT_(EINVAL);
    if (unlikely(size == 0)) return 0;

    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    FdPositionScope position;
    operation_error = position.acquire(operation, NULL, false);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (handle == NULL || handle->node == NULL) return SYSCALL_FAULT_(EBADF);
    if (int error = vfs_check_caller_view(handle->node)) return SYSCALL_FAULT_(-error);
    if (handle->node->type & file_socket) return SYSCALL_FAULT_(ESPIPE);
    if (handle->node->type & file_pipe) return SYSCALL_FAULT_(ESPIPE);

    if (handle->node->size != (uint64_t)-1 && offset >= handle->node->size && !procfs_file_has_dynamic_size(handle->node))
        return 0;

    int64_t ret = read_to_user_buffer(handle, buffer, size, false, (size_t)offset, false);
    return ret < 0 ? SYSCALL_FAULT_((int)-ret) : (uint64_t)ret;
}

sys_(pwrite, int fd, uint8_t *buffer, size_t size, int64_t offset)
{
    if (unlikely(fd < 0 || buffer == NULL)) return SYSCALL_FAULT_(EINVAL);
    if (unlikely(size == 0)) return 0;
    if (unlikely(offset < 0)) return SYSCALL_FAULT_(EINVAL);

    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    FdPositionScope position;
    operation_error = position.acquire(operation, NULL, false);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (handle == NULL || handle->node == NULL) return SYSCALL_FAULT_(EBADF);
    if (handle->node->type & file_socket) return SYSCALL_FAULT_(ESPIPE);
    if (handle->node->type & file_pipe) return SYSCALL_FAULT_(ESPIPE);

    int64_t ret = write_from_user_buffer(handle, buffer, size, false, (size_t)offset, true);
    return ret < 0 ? SYSCALL_FAULT_((int)-ret) : (uint64_t)ret;
}

static bool linux_caller_in_user_namespace()
{
    tcb_t task = get_current_task();
    return task && linux_credential_user_namespace(task->linux_credential);
}

sys_(mount, char *dev_name, char *dir_name, char *type, uint64_t flags, void *data)
{
    // This entry mutates the global mount tree. User namespace capabilities
    // cannot authorize operations on it.
    if (linux_caller_in_user_namespace()) return SYSCALL_FAULT_(EPERM);
    // Namespace moves, bind mounts and remount flags need separate lifetime support.
    if (flags & ~uint64_t(MS_RDONLY)) return SYSCALL_FAULT_(EOPNOTSUPP);
    if (dir_name == NULL) return SYSCALL_FAULT_(EINVAL);

    char *udir_name = NULL;
    int copy_ret = copy_string_from_user(&udir_name, dir_name, USER_PATH_MAX);
    if (copy_ret < 0) return SYSCALL_FAULT_((int)-copy_ret);

    char      *ndir_name = vfs_cwd_path_build(udir_name);
    free(udir_name);
    if (ndir_name == NULL) return SYSCALL_FAULT_(ENOMEM);
    vfs_node_t dir       = vfs_open((const char *)ndir_name);
    if (!dir)
    {
        free(ndir_name);
        return SYSCALL_FAULT_(ENOENT);
    }

    struct MountPointReference
    {
        vfs_node_t node;
        ~MountPointReference()
        {
            vfs_close(node);
        }
    } mount_point_reference{dir};

    if (type == NULL) { free(ndir_name); return SYSCALL_FAULT_(EINVAL); }

    char            *ndev_name = NULL;
    char            *udev_name = NULL;
    char            *ktype = NULL;
    copy_ret = copy_string_from_user(&ktype, type, USER_PATH_MAX);
    if (copy_ret < 0) { free(ndir_name); return SYSCALL_FAULT_((int)-copy_ret); }
    bool iso_source = !strcmp(ktype, "iso9660");
    vfs_filesystem_t filesystem = get_filesystem(ktype);
    free(ktype);
    if (filesystem == NULL) { free(ndir_name); return SYSCALL_FAULT_(EINVAL); }
    if (filesystem->id != 0)
    {
        ndev_name = (char *)filesystem->id;
        goto mount;
    }

    if (dev_name == NULL) { free(ndir_name); return SYSCALL_FAULT_(EINVAL); }
    copy_ret = copy_string_from_user(&udev_name, dev_name, USER_PATH_MAX);
    if (copy_ret < 0) { free(ndir_name); return SYSCALL_FAULT_((int)-copy_ret); }
    ndev_name = vfs_cwd_path_build(udev_name);
    free(udev_name);
    if (ndev_name == NULL) { free(ndir_name); return SYSCALL_FAULT_(ENOMEM); }
    if (iso_source)
    {
        // The requested type must not fall through to a different backend.
        size_t length = strlen(ndev_name);
        char *explicit_source = (char *)malloc(length + 9);
        if (!explicit_source)
        {
            free(ndev_name);
            free(ndir_name);
            return SYSCALL_FAULT_(ENOMEM);
        }
        memcpy(explicit_source, "iso9660:", 8);
        memcpy(explicit_source + 8, ndev_name, length + 1);
        free(ndev_name);
        ndev_name = explicit_source;
    }
mount:
    if (vfs_mount((const char *)ndev_name, dir) == VFS_STATUS_FAILED)
    {
        int error = vfs_last_error();
        free(ndir_name);
        if (filesystem->id == 0) free(ndev_name);
        return SYSCALL_FAULT_(error ? error : EINVAL);
    }
    free(ndir_name);
    if (filesystem->id == 0) free(ndev_name);
    return 0;
}

sys_(setpgid, int pid, int pgid)
{
    return process_set_group(pid, pgid);
}

sys_(getpgid)
{
    return process_query_identity((int)arg0, false);
}

sys_(setsid)
{
    return process_new_session();
}

sys_(getsid, int pid)
{
    return process_query_identity(pid, true);
}


sys_(getgroups, int count, int *gid_list)
{
    if (count < 0) return SYSCALL_FAULT_(EINVAL);
    (void)gid_list;
    return 0;
}

sys_(setgroups, int count, const int *gid_list)
{
    if (count < 0) return SYSCALL_FAULT_(EINVAL);
    if (count > 65536) return SYSCALL_FAULT_(EINVAL);
    if (count > 0 && gid_list == NULL) return SYSCALL_FAULT_(EINVAL);
    if (count > 0 && !user_range_mapped(current_user_pagedir(), gid_list, sizeof(int) * (size_t)count))
        return SYSCALL_FAULT_(EFAULT);
    return current_uid() == 0 ? 0 : SYSCALL_FAULT_(EPERM);
}

sys_(flock, int fd, int operation)
{
    if ((operation & ~(1 | 2 | 4 | 8)) != 0) return SYSCALL_FAULT_(EINVAL);
    FdOperation descriptor_pin;
    int descriptor_error = descriptor_pin.acquire(fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *handle = descriptor_pin.get();
    if (handle == NULL || handle->node == NULL) return SYSCALL_FAULT_(EBADF);
    return 0;
}

sys_(chroot, char *path)
{
    tcb_t task = get_current_task();
    if (!task || !task->parent_group || !task->parent_group->linux_abi) return SYSCALL_FAULT_(ENOSYS);
    const bool sandbox_trace = linux_desktop_sandbox_trace(task);
    if (sandbox_trace)
    {
        const LinuxAbiIds ids = linux_task_abi_ids(*task->parent_group, task->linux_credential);
        try_write_serial_fmt("[codex-sandbox] chroot-attempt pid=%llu uid=%u restricted=%u\n",
                             (unsigned long long)task->parent_group->pid, ids.uid.effective,
                             task_fs_is_restricted(task) ? 1U : 0U);
    }
    if (!linux_task_can_chroot(*task->parent_group, task->linux_credential))
    {
        if (sandbox_trace)
            try_write_serial_fmt("[codex-sandbox] chroot-denied pid=%llu reason=capability\n",
                                 (unsigned long long)task->parent_group->pid);
        return SYSCALL_FAULT_(EPERM);
    }
    if (path == NULL) return SYSCALL_FAULT_(EINVAL);

    char *kpath = NULL;
    int error = copy_string_from_user(&kpath, path, USER_PATH_MAX);
    if (error) return SYSCALL_FAULT_(-error);
    FsPathSnapshot paths;
    error = paths.acquire(task);
    vfs_node_t node = nullptr;
    if (!error && !paths.restricted() && exact_directory_path(kpath, "/proc/self/fdinfo"))
    {
        // A short-lived helper can choose its own procfs fdinfo directory.
        // It is read-only and cannot contain a subdirectory. The ordinary
        // scoped walker still refuses dynamic links, including procfs/self.
        vfs_node_t proc = vfs_open_scoped(paths.root(), paths.root(), "/proc", true);
        int found = proc ? procfs_retain_self_directory(proc, ProcfsSelfDirectory::DescriptorInfo, node) :
                           -vfs_last_error();
        if (proc) vfs_close(proc);
        if (found < 0) error = found;
        else if (!found) error = -ENOENT;
    }
    else if (!error)
    {
        node = vfs_open_scoped(paths.root(), paths.cwd(), kpath, true);
        if (!node) error = -vfs_last_error();
    }
    if (error)
    {
        if (sandbox_trace)
            try_write_serial_fmt("[codex-sandbox] chroot-result pid=%llu path=%s result=%d\n",
                                 (unsigned long long)task->parent_group->pid, kpath, error);
        free(kpath);
        return SYSCALL_FAULT_(-error);
    }

    if (!(node->type & file_dir)) error = -ENOTDIR;
    else if (!vfs_check_access(node, NULL, IME_FILE_LIST)) error = -vfs_last_error();
    else error = task_fs_set_root(task, paths, node);
    if (sandbox_trace)
        try_write_serial_fmt("[codex-sandbox] chroot-result pid=%llu path=%s result=%d restricted=%u\n",
                             (unsigned long long)task->parent_group->pid, kpath, error,
                             task_fs_is_restricted(task) ? 1U : 0U);
    free(kpath);
    vfs_close(node);
    return error ? SYSCALL_FAULT_(-error) : 0;
}

char *get_parent_path(const char *path) {
    if (!path || !*path) return strdup(".");

    char *copy = strdup(path);
    if (!copy) return NULL;

    char *last_slash = strrchr(copy, '/');

    if (last_slash && last_slash != copy) {
        *last_slash = '\0';
    } else if (last_slash == copy) {
        copy[1] = '\0';
    } else {
        free(copy);
        return strdup(".");
    }

    return copy;
}


// Native ext4 owns replacement as one journal transaction. Legacy adapters keep
// their established path below; never unlink an ext4 target in preparation.
static int rename_ext4_path(vfs_node_t oldnode, vfs_node_t &newnode, const char *destination, bool &handled)
{
    bool source_ext4 = ext4fs_owns_node(oldnode);
    bool target_ext4 = newnode && ext4fs_owns_node(newnode);
    char *parent_path = get_parent_path(destination);
    vfs_node_t parent = parent_path ? vfs_open(parent_path) : NULL;
    int error = parent ? 0 : !parent_path ? ENOMEM : permissions_file_error() ? vfs_last_error() : ENOENT;
    free(parent_path);
    handled = source_ext4 || target_ext4 || (parent && ext4fs_owns_node(parent)) ||
              (!parent && permissions_file_error());
    if (!handled)
    {
        if (parent) vfs_close(parent);
        return 0;
    }
    if (!error && parent->type != file_dir) error = ENOTDIR;
    if (!error && (!source_ext4 || !ext4fs_owns_node(parent) || oldnode->root != parent->root)) error = EXDEV;
    const char *leaf = strrchr(destination, '/');
    if (!error && !vfs_check_child_creation(parent, leaf ? leaf + 1 : destination)) error = vfs_last_error();
    // Drop this lookup reference before replacement. The ext4 callback retains
    // an overwritten inode as an orphan while any existing FD still owns it.
    if (newnode) { vfs_close(newnode); newnode = NULL; }
    if (!error && vfs_rename(oldnode, destination) != VFS_STATUS_SUCCESS) error = vfs_last_error();
    if (parent) vfs_close(parent);
    if (error) permissions_set_file_error(error);
    return error ? -error : 0;
}

sys_(rename, char *oldpath, char *newpath)
{
    if (!oldpath || !newpath) return SYSCALL_FAULT_(EINVAL);
    char *uoldpath = NULL;
    char *unewpath = NULL;
    int copy_ret = copy_string_from_user(&uoldpath, oldpath, USER_PATH_MAX);
    if (copy_ret < 0) return SYSCALL_FAULT_((int)-copy_ret);
    copy_ret = copy_string_from_user(&unewpath, newpath, USER_PATH_MAX);
    if (copy_ret < 0) { free(uoldpath); return SYSCALL_FAULT_((int)-copy_ret); }

    char      *noldpath = vfs_cwd_path_build(uoldpath);
    char      *nnewpath = vfs_cwd_path_build(unewpath);
    free(uoldpath);
    free(unewpath);
    if (noldpath == NULL || nnewpath == NULL)
    {
        free(noldpath);
        free(nnewpath);
        return SYSCALL_FAULT_(ENOMEM);
    }
    if (!vfs_check_access(NULL, noldpath, IME_FILE_REMOVE) || !vfs_check_access(NULL, nnewpath, IME_FILE_WRITE))
    { free(noldpath); free(nnewpath); return SYSCALL_FAULT_(vfs_last_error()); }
    vfs_node_t oldnode  = vfs_open_no_follow(noldpath);
    if (!oldnode)
    {
        free(noldpath);
        free(nnewpath);
        return SYSCALL_FAULT_(ENOENT);
    }
    vfs_node_t newnode = vfs_open_no_follow(nnewpath);
    if (newnode == oldnode)
    {
        vfs_close(newnode);
        vfs_close(oldnode);
        free(noldpath);
        free(nnewpath);
        return 0;
    }
    if (!permissions_file_move(oldnode, nnewpath) ||
        !vfs_check_access(oldnode, NULL, IME_FILE_REMOVE) ||
        (newnode && !vfs_check_access(newnode, NULL, IME_FILE_REMOVE)))
    {
        if (newnode) vfs_close(newnode);
        vfs_close(oldnode);
        free(noldpath);
        free(nnewpath);
        return SYSCALL_FAULT_(vfs_last_error());
    }
    bool handled;
    int native_result = rename_ext4_path(oldnode, newnode, nnewpath, handled);
    if (handled)
    {
        vfs_close(oldnode);
        free(noldpath);
        free(nnewpath);
        return native_result ? SYSCALL_FAULT_(-native_result) : 0;
    }
    if (newnode && vfs_delete(newnode) != VFS_STATUS_SUCCESS)
    {
        vfs_close(oldnode);
        free(noldpath);
        free(nnewpath);
        return SYSCALL_FAULT_(vfs_last_error());
    }
    size_t     ret    = vfs_rename(oldnode, nnewpath) == VFS_STATUS_SUCCESS ? 0 : SYSCALL_FAULT_(vfs_last_error());
    char      *parent = get_parent_path(nnewpath);
    vfs_node_t parent_dir = vfs_open(parent);
    if (!parent_dir)
    {
        free(parent);
        ret = SYSCALL_FAULT_(ENOENT);
        goto end_rename;
    }
    vfs_close(parent_dir); // 更新父目录的信息
    free(parent);
end_rename:
    vfs_close(oldnode);
    free(noldpath);
    free(nnewpath);
    return ret;
}

sys_(renameat, int olddirfd, char *oldpath, int newdirfd, char *newpath)
{
    if (oldpath == NULL || newpath == NULL) return SYSCALL_FAULT_(EINVAL);

    char *resolved_old = NULL;
    char *resolved_new = NULL;
    int path_ret = resolve_user_path_at(olddirfd, oldpath, &resolved_old);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);
    path_ret = resolve_user_path_at(newdirfd, newpath, &resolved_new);
    if (path_ret < 0)
    {
        free(resolved_old);
        return SYSCALL_FAULT_((int)-path_ret);
    }

    if (!vfs_check_access(NULL, resolved_old, IME_FILE_REMOVE) ||
        !vfs_check_access(NULL, resolved_new, IME_FILE_WRITE))
    {
        free(resolved_old);
        free(resolved_new);
        return SYSCALL_FAULT_(vfs_last_error());
    }

    vfs_node_t oldnode = vfs_open_no_follow(resolved_old);
    if (!oldnode)
    {
        free(resolved_old);
        free(resolved_new);
        return SYSCALL_FAULT_(ENOENT);
    }

    vfs_node_t newnode = vfs_open_no_follow(resolved_new);
    if (newnode == oldnode)
    {
        vfs_close(newnode);
        vfs_close(oldnode);
        free(resolved_old);
        free(resolved_new);
        return 0;
    }
    if (!permissions_file_move(oldnode, resolved_new) ||
        !vfs_check_access(oldnode, NULL, IME_FILE_REMOVE) ||
        (newnode && !vfs_check_access(newnode, NULL, IME_FILE_REMOVE)))
    {
        if (newnode) vfs_close(newnode);
        vfs_close(oldnode);
        free(resolved_old);
        free(resolved_new);
        return SYSCALL_FAULT_(vfs_last_error());
    }
    bool handled;
    int native_result = rename_ext4_path(oldnode, newnode, resolved_new, handled);
    if (handled)
    {
        vfs_close(oldnode);
        free(resolved_old);
        free(resolved_new);
        return native_result ? SYSCALL_FAULT_(-native_result) : 0;
    }
    if (newnode && vfs_delete(newnode) != VFS_STATUS_SUCCESS)
    {
        vfs_close(oldnode);
        free(resolved_old);
        free(resolved_new);
        return SYSCALL_FAULT_(vfs_last_error());
    }

    uint64_t ret = vfs_rename(oldnode, resolved_new) == VFS_STATUS_SUCCESS ? 0 : SYSCALL_FAULT_(vfs_last_error());
    vfs_close(oldnode);
    free(resolved_old);
    free(resolved_new);
    return ret;
}

sys_(renameat2, int olddirfd, char *oldpath, int newdirfd, char *newpath, uint32_t flags)
{
    constexpr uint32_t no_replace = 1, exchange = 2, whiteout = 4;
    if ((flags & ~(no_replace | exchange | whiteout)) ||
        ((flags & exchange) && (flags & (no_replace | whiteout)))) return SYSCALL_FAULT_(EINVAL);
    // Reuse the retained VFS/native-ext4 rename path. Flagged operations need
    // atomic backend support; a lookup followed by rename cannot emulate it.
    if (flags) return SYSCALL_FAULT_(EOPNOTSUPP);
    return sys_renameat(olddirfd, oldpath, newdirfd, newpath, 0, 0, regs);
}

sys_(symlink, char *name, char *nw)
{
    if (name == NULL || nw == NULL) return SYSCALL_FAULT_(EINVAL);
    char *kname = NULL;
    int copy_ret = copy_string_from_user(&kname, name, USER_PATH_MAX);
    if (copy_ret < 0) return SYSCALL_FAULT_((int)-copy_ret);

    char *knw = NULL;
    int path_ret = resolve_user_path_at(AT_FDCWD, nw, &knw);
    if (path_ret < 0)
    {
        free(kname);
        return SYSCALL_FAULT_((int)-path_ret);
    }

    errno_t ret = vfs_symlink(knw, kname);
    free(kname);
    free(knw);
    return ret == VFS_STATUS_SUCCESS ? 0 : SYSCALL_FAULT_(vfs_last_error());
}

sys_(symlinkat, char *target, int newdirfd, char *linkpath)
{
    if (target == NULL || linkpath == NULL) return SYSCALL_FAULT_(EINVAL);

    char *ktarget = NULL;
    int copy_ret = copy_string_from_user(&ktarget, target, USER_PATH_MAX);
    if (copy_ret < 0) return SYSCALL_FAULT_((int)-copy_ret);

    char *klinkpath = NULL;
    int path_ret = resolve_user_path_at(newdirfd, linkpath, &klinkpath);
    if (path_ret < 0)
    {
        free(ktarget);
        return SYSCALL_FAULT_((int)-path_ret);
    }

    errno_t ret = vfs_symlink(klinkpath, ktarget);
    free(ktarget);
    free(klinkpath);
    return ret == VFS_STATUS_SUCCESS ? 0 : SYSCALL_FAULT_(vfs_last_error());
}

sys_(link, char *name, char *nw)
{
    if (name == NULL || nw == NULL) return SYSCALL_FAULT_(EINVAL);
    char *kname = NULL;
    char *knw = NULL;
    int path_ret = resolve_user_path_at(AT_FDCWD, name, &kname);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);
    path_ret = resolve_user_path_at(AT_FDCWD, nw, &knw);
    if (path_ret < 0) { free(kname); return SYSCALL_FAULT_((int)-path_ret); }
    errno_t ret = vfs_link(knw, kname);
    free(kname);
    free(knw);

    return ret == VFS_STATUS_SUCCESS ? 0 : SYSCALL_FAULT_(vfs_last_error());
}

sys_(linkat, int olddirfd, char *oldpath, int newdirfd, char *newpath, int flags)
{
    (void)flags;
    if (oldpath == NULL || newpath == NULL) return SYSCALL_FAULT_(EINVAL);

    char *resolved_old = NULL;
    char *resolved_new = NULL;
    int path_ret = resolve_user_path_at(olddirfd, oldpath, &resolved_old);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);
    path_ret = resolve_user_path_at(newdirfd, newpath, &resolved_new);
    if (path_ret < 0)
    {
        free(resolved_old);
        return SYSCALL_FAULT_((int)-path_ret);
    }

    errno_t ret = vfs_link(resolved_new, resolved_old);
    free(resolved_old);
    free(resolved_new);
    return ret == VFS_STATUS_SUCCESS ? 0 : SYSCALL_FAULT_(vfs_last_error());
}

sys_(umount2)
{
    if (linux_caller_in_user_namespace()) return SYSCALL_FAULT_(EPERM);
    char *user_path = NULL;
    int ret = copy_string_from_user(&user_path, (char *)arg0, USER_PATH_MAX);
    if (ret < 0) return SYSCALL_FAULT_((int)-ret);

    char *path = normalize_path(user_path);
    free(user_path);
    int flags = arg1;
    if (flags) { free(path); return SYSCALL_FAULT_(EOPNOTSUPP); }
    if (path == NULL) return SYSCALL_FAULT_(ENOMEM);

    uint64_t status = vfs_unmount(path);
    if (status == (uint64_t)VFS_STATUS_FAILED) status = SYSCALL_FAULT_(vfs_last_error());
    free(path);
    return status;
}

static uint64_t readlink_path_at(int dirfd, char *path, char *buf, size_t size)
{
    if (path == NULL || buf == NULL || size == 0) return SYSCALL_FAULT_(EINVAL);

    char *kpath = NULL;
    int error = copy_string_from_user(&kpath, path, USER_PATH_MAX);
    if (error) return SYSCALL_FAULT_(-error);

    tcb_t task = get_current_task();
    FsPathSnapshot paths;
    vfs_node_t node = nullptr;
    if (task_fs_is_restricted(task))
    {
        error = paths.acquire(task);
        if (!error)
        {
            node = open_scoped_at(paths, dirfd, kpath, false);
            if (!node) error = -vfs_last_error();
        }
    }
    else
    {
        char *resolved = at_resolve_pathname(dirfd, kpath);
        if (resolved)
        {
            node = vfs_open_no_follow(resolved);
            free(resolved);
        }
        if (!node) error = -ENOENT;
    }
    free(kpath);
    if (error) return SYSCALL_FAULT_(-error);
    if (!(node->type & file_symlink))
    {
        vfs_close(node);
        return SYSCALL_FAULT_(EINVAL);
    }

    size_t copy_size = MIN(size, USER_PATH_MAX);
    char *kbuf = (char *)malloc(copy_size);
    if (!kbuf)
    {
        vfs_close(node);
        return SYSCALL_FAULT_(ENOMEM);
    }

    ssize_t read;
    if (paths.restricted()) read = vfs_readlink_scoped(paths.root(), node, kbuf, copy_size);
    else
    {
        size_t bytes = vfs_readlink(node, kbuf, copy_size);
        read = bytes == size_t(VFS_STATUS_FAILED) ? -vfs_last_error() : ssize_t(bytes);
    }
    vfs_close(node);
    if (read >= 0 && !copy_to_user_pagedir(current_user_pagedir(), buf, kbuf, size_t(read))) read = -EFAULT;
    free(kbuf);
    return read;
}

sys_(readlink)
{
    return readlink_path_at(AT_FDCWD, (char *)arg0, (char *)arg1, arg2);
}

sys_(readlinkat, int dirfd, char *path, char *buf, size_t size)
{
    return readlink_path_at(dirfd, path, buf, size);
}

sys_(prlimit64, int pid, uint64_t resource, struct rlimit *new_limit, struct rlimit *old_limit)
{
    constexpr uint64_t linux_rlimit_data = 2;
    constexpr uint64_t linux_rlimit_stack = 3;
    pcb_t caller = get_current_task()->parent_group;
    auto *observer = linux_process_scope(caller);
    if (pid != 0 && pid != linux_process_pid(caller, observer))
    {
        if (process_query_identity(pid, false) < 0) return SYSCALL_FAULT_(ESRCH);
        return SYSCALL_FAULT_(EPERM);
    }

    struct rlimit requested;
    if (new_limit != NULL)
    {
        if (!copy_from_user_pagedir(current_user_pagedir(), &requested, new_limit, sizeof(requested)))
            return SYSCALL_FAULT_(EFAULT);
    }

    if (resource != linux_rlimit_data)
    {
        if (new_limit != NULL) return SYSCALL_FAULT_(EOPNOTSUPP);
        if (old_limit != NULL)
        {
            // Report the actual fixed stack reservation. libc uses the soft
            // stack limit at startup to size its default pthread stacks.
            uint64_t limit = resource == linux_rlimit_stack ? BIG_USER_STACK : 1024ULL * 1024ULL * 1024ULL;
            struct rlimit current = {limit, limit};
            if (!copy_to_user_pagedir(current_user_pagedir(), old_limit, &current, sizeof(current)))
                return SYSCALL_FAULT_(EFAULT);
        }
        return 0;
    }

    if (new_limit != NULL && requested.rlim_cur > requested.rlim_max)
        return SYSCALL_FAULT_(EINVAL);

    for (;;)
    {
        struct rlimit previous;
        {
            MmOperationScope operation;
            previous = linux_data_limit_current(caller);
        }
        if (new_limit != NULL && requested.rlim_max > previous.rlim_max)
            return SYSCALL_FAULT_(EPERM);
        if (old_limit != NULL &&
            !copy_to_user_pagedir(current_user_pagedir(), old_limit, &previous, sizeof(previous)))
            return SYSCALL_FAULT_(EFAULT);

        if (new_limit == NULL) return 0;

        bool retry = false;
        {
            MmOperationScope operation;
            struct rlimit current = linux_data_limit_current(caller);
            if (current.rlim_cur != previous.rlim_cur || current.rlim_max != previous.rlim_max)
            {
                retry = true;
            }
            else if (requested.rlim_max > current.rlim_max)
            {
                return SYSCALL_FAULT_(EPERM);
            }
            else
            {
                caller->linux_rlimit_data_current = requested.rlim_cur;
                caller->linux_rlimit_data_max = requested.rlim_max;
                caller->linux_rlimit_data_initialized = true;
            }
        }
        if (!retry) return 0;
    }
}

sys_(memfd_create, const char *name, unsigned flags)
{
    char *label = NULL;
    int result = copy_string_from_user(&label, name, 250);
    if (result < 0) return SYSCALL_FAULT_(result == -ENAMETOOLONG ? EINVAL : -result);
    result = memfile_create(label, flags, current_uid(), current_gid());
    free(label);
    return result;
}

sys_(ftruncate, int fd, uint64_t length)
{
    if (fd < 0) return SYSCALL_FAULT_(EBADF);
    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (handle == NULL || handle->node == NULL) return SYSCALL_FAULT_(EBADF);
    if ((handle->flags & O_PATH) || (handle->flags & O_ACCMODE) == O_RDONLY) return SYSCALL_FAULT_(EBADF);
    if (handle->node->type == file_dir) return SYSCALL_FAULT_(EISDIR);
    if (vfs_resize(handle->node, length) != VFS_STATUS_SUCCESS) return SYSCALL_FAULT_(vfs_last_error());
    return 0;
}

sys_(fallocate, int fd, int mode, int64_t offset, int64_t length)
{
    if (fd < 0) return SYSCALL_FAULT_(EBADF);
    if (offset < 0 || length <= 0) return SYSCALL_FAULT_(EINVAL);
    if (uint64_t(length) > uint64_t(INT64_MAX) - uint64_t(offset)) return SYSCALL_FAULT_(EFBIG);
    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (handle == NULL || handle->node == NULL) return SYSCALL_FAULT_(EBADF);
    uint64_t flags = __atomic_load_n(&handle->flags, __ATOMIC_ACQUIRE);
    if ((flags & O_PATH) || (flags & O_ACCMODE) == O_RDONLY) return SYSCALL_FAULT_(EBADF);
    if (handle->node->type & file_dir) return SYSCALL_FAULT_(EISDIR);
    if (!vfs_check_access(handle->node, NULL, IME_FILE_WRITE)) return SYSCALL_FAULT_(vfs_last_error());
    // Unimplemented allocation modes and filesystem backends remain explicit
    // errors. Success for memfd means the complete range owns physical frames.
    if (mode != 0) return SYSCALL_FAULT_(EOPNOTSUPP);
    return uint64_t(memfile_allocate(handle->node, uint64_t(offset), uint64_t(length)));
}

sys_(fsync, int fd)
{
    if (fd < 0) return SYSCALL_FAULT_(EBADF);
    FdOperation operation;
    int operation_error = operation.acquire(fd);
    if (operation_error) return SYSCALL_FAULT_(-operation_error);
    fd_file_handle *handle = operation.get();
    if (handle == NULL || handle->node == NULL) return SYSCALL_FAULT_(EBADF);
    if (handle->flags & O_PATH) return SYSCALL_FAULT_(EBADF);
    if (ext4fs_owns_node(handle->node))
    {
        int error = ext4fs_sync(handle->node);
        return error ? SYSCALL_FAULT_(-error) : 0;
    }
    vfs_update(handle->node);
    return 0;
}

sys_(fdatasync, int fd)
{
    return sys_fsync(fd, 0, 0, 0, 0, 0, regs);
}

sys_(fadvise64, int fd, uint64_t offset, uint64_t len, int advice)
{
    (void)offset;
    (void)len;

    if (fd < 0) return SYSCALL_FAULT_(EBADF);
    if (advice < 0 || advice > 5) return SYSCALL_FAULT_(EINVAL);

    FdOperation descriptor_pin;
    int descriptor_error = descriptor_pin.acquire(fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *handle = descriptor_pin.get();
    if (handle == NULL || handle->node == NULL) return SYSCALL_FAULT_(EBADF);
    return 0;
}

sys_(sync_file_range, int fd, int64_t offset, int64_t nbytes, uint64_t flags)
{
    (void)offset;
    (void)nbytes;
    (void)flags;
    return sys_fsync(fd, 0, 0, 0, 0, 0, regs);
}

sys_(sync)
{
    int error = ext4fs_sync_all();
    if (error) return SYSCALL_FAULT_(-error);
    if (rootdir != NULL) vfs_update(rootdir);
    return 0;
}

sys_(getrandom, void *buf, size_t buflen, uint64_t flags)
{
    // Linux flag values: NONBLOCK=1, RANDOM=2, INSECURE=4. Secure reads use
    // bounded device waits; lack of a seed is reported rather than fabricated.
    if ((flags & ~7ULL) || (flags & 6) == 6) return SYSCALL_FAULT_(EINVAL);
    if (buflen == 0) return 0;
    if (buf == NULL) return SYSCALL_FAULT_(EINVAL);
    if (!user_range_mapped(current_user_pagedir(), buf, buflen)) return SYSCALL_FAULT_(EFAULT);
    size_t bounce_len = MIN(buflen, USER_IO_BOUNCE_BYTES);
    uint8_t *bounce = (uint8_t *)malloc(bounce_len);
    if (!bounce) return SYSCALL_FAULT_(ENOMEM);
    size_t written = 0;
    while (written < buflen)
    {
        size_t chunk = MIN(buflen - written, bounce_len);
        if (flags & 4) get_random_bytes(bounce, chunk);
        else if (!get_secure_random_bytes(bounce, chunk, nullptr, (flags & 1) != 0))
        {
            memset(bounce, 0, bounce_len);
            free(bounce);
            return written ? written : SYSCALL_FAULT_((flags & 1) ? EAGAIN : ENODATA);
        }
        if (!copy_to_user_pagedir(current_user_pagedir(), (uint8_t *)buf + written, bounce, chunk))
        {
            memset(bounce, 0, bounce_len);
            free(bounce);
            return written ? written : SYSCALL_FAULT_(EFAULT);
        }
        written += chunk;
    }
    memset(bounce, 0, bounce_len);
    free(bounce);
    return written;
}


static LinuxLegacyIds linux_current_legacy_ids()
{
    tcb_t task = get_current_task();
    if (task && task->task_level == TASK_APPLICATION_LEVEL && task->parent_group)
        return permissions_linux_legacy_ids(*task->parent_group);
    UserInfo *user = task_effective_user();
    return {{user_uid(user)}, {user_gid(user)}};
}

// Translate only ABI-visible values. Native inode ownership still uses native IDs.
static LinuxAbiIds linux_current_abi_ids()
{
    tcb_t task = get_current_task();
    if (task && task->task_level == TASK_APPLICATION_LEVEL && task->parent_group)
        return linux_task_abi_ids(*task->parent_group, task->linux_credential);
    UserInfo *user = task_effective_user();
    return linux_initial_abi_ids(linux_legacy_kernel_ids({{user_uid(user)}, {user_gid(user)}}));
}

sys_(getuid)
{
    return linux_current_abi_ids().uid.real;
}

sys_(getgid)
{
    return linux_current_abi_ids().gid.real;
}

sys_(setuid, uint32_t uid)
{
    uint32_t euid = current_uid();
    if (uid == euid || euid == 0) return 0;
    return SYSCALL_FAULT_(EPERM);
}

sys_(setgid, uint32_t gid)
{
    uint32_t egid = current_gid();
    if (gid == egid || current_uid() == 0) return 0;
    return SYSCALL_FAULT_(EPERM);
}

static bool linux_id_arg_allowed(uint32_t id, uint32_t current)
{
    return id == (uint32_t)-1 || id == current || current_uid() == 0;
}

sys_(setresuid, uint32_t ruid, uint32_t euid, uint32_t suid)
{
    uint32_t uid = current_uid();
    if (linux_id_arg_allowed(ruid, uid) && linux_id_arg_allowed(euid, uid) && linux_id_arg_allowed(suid, uid))
        return 0;
    return SYSCALL_FAULT_(EPERM);
}

sys_(getresuid, uint32_t *ruid, uint32_t *euid, uint32_t *suid)
{
    const auto uid = linux_current_abi_ids().uid;
    page_directory_t *pagedir = current_user_pagedir();
    if (ruid != NULL && !copy_to_user_pagedir(pagedir, ruid, &uid.real, sizeof(uid.real))) return SYSCALL_FAULT_(EFAULT);
    if (euid != NULL && !copy_to_user_pagedir(pagedir, euid, &uid.effective, sizeof(uid.effective)))
        return SYSCALL_FAULT_(EFAULT);
    if (suid != NULL && !copy_to_user_pagedir(pagedir, suid, &uid.saved, sizeof(uid.saved))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(setresgid, uint32_t rgid, uint32_t egid, uint32_t sgid)
{
    uint32_t gid = current_gid();
    if (linux_id_arg_allowed(rgid, gid) && linux_id_arg_allowed(egid, gid) && linux_id_arg_allowed(sgid, gid))
        return 0;
    return SYSCALL_FAULT_(EPERM);
}

sys_(getresgid, uint32_t *rgid, uint32_t *egid, uint32_t *sgid)
{
    const auto gid = linux_current_abi_ids().gid;
    page_directory_t *pagedir = current_user_pagedir();
    if (rgid != NULL && !copy_to_user_pagedir(pagedir, rgid, &gid.real, sizeof(gid.real))) return SYSCALL_FAULT_(EFAULT);
    if (egid != NULL && !copy_to_user_pagedir(pagedir, egid, &gid.effective, sizeof(gid.effective)))
        return SYSCALL_FAULT_(EFAULT);
    if (sgid != NULL && !copy_to_user_pagedir(pagedir, sgid, &gid.saved, sizeof(gid.saved))) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(setfsuid, uint32_t uid)
{
    uint32_t old_uid = current_uid();
    if (linux_id_arg_allowed(uid, old_uid)) return old_uid;
    return old_uid;
}

sys_(setfsgid, uint32_t gid)
{
    uint32_t old_gid = current_gid();
    if (linux_id_arg_allowed(gid, old_gid)) return old_gid;
    return old_gid;
}

sys_(geteuid)
{
    return linux_current_abi_ids().uid.effective;
}

sys_(getegid)
{
    return linux_current_abi_ids().gid.effective;
}

#define LINUX_CAPABILITY_VERSION_1 0x19980330U
#define LINUX_CAPABILITY_VERSION_2 0x20071026U
#define LINUX_CAPABILITY_VERSION_3 0x20080522U

static int linux_capability_u32s(uint32_t version)
{
    switch (version)
    {
    case LINUX_CAPABILITY_VERSION_1: return 1;
    case LINUX_CAPABILITY_VERSION_2:
    case LINUX_CAPABILITY_VERSION_3: return 2;
    default: return 0;
    }
}

static void linux_legacy_capability_words(uint32_t uid, struct user_cap_data (&data)[2])
{
    // Preserve the fixed initial-namespace ABI projection. These bits do not
    // confer authority in a noninitial user namespace.
    if (uid == 0)
    {
        data[0].effective = 0xffffffffU;
        data[0].permitted = 0xffffffffU;
        data[1].effective = 0x000001ffU;
        data[1].permitted = 0x000001ffU;
    }
}

static bool linux_capability_targets_self(int pid, tcb_t task)
{
    return pid == 0 || (pid > 0 && task && linux_thread_tid(task, linux_process_scope(task->parent_group)) == pid);
}

static void linux_pack_capability_words(const LinuxCapabilitySets &sets, struct user_cap_data (&data)[2])
{
    data[0] = {uint32_t(sets.effective), uint32_t(sets.permitted), uint32_t(sets.inheritable)};
    data[1] = {uint32_t(sets.effective >> 32), uint32_t(sets.permitted >> 32), uint32_t(sets.inheritable >> 32)};
}

static LinuxCapabilitySets linux_unpack_capability_words(const struct user_cap_data (&data)[2])
{
    return {data[0].effective | (uint64_t(data[1].effective) << 32),
            data[0].permitted | (uint64_t(data[1].permitted) << 32),
            data[0].inheritable | (uint64_t(data[1].inheritable) << 32)};
}

sys_(capget, struct user_cap_header *header, struct user_cap_data *data)
{
    if (header == NULL) return SYSCALL_FAULT_(EINVAL);

    struct user_cap_header kheader;
    if (!copy_from_user_pagedir(current_user_pagedir(), &kheader, header, sizeof(kheader)))
        return SYSCALL_FAULT_(EFAULT);

    int u32s = linux_capability_u32s(kheader.version);
    if (u32s == 0)
    {
        kheader.version = LINUX_CAPABILITY_VERSION_3;
        if (!copy_to_user_pagedir(current_user_pagedir(), header, &kheader, sizeof(kheader)))
            return SYSCALL_FAULT_(EFAULT);
        return SYSCALL_FAULT_(EINVAL);
    }
    if (kheader.pid < 0) return SYSCALL_FAULT_(EINVAL);
    tcb_t task = get_current_task();
    LinuxCapabilitySets sets;
    bool scoped = task && linux_credential_capabilities(task->linux_credential, sets);
    if (scoped)
    {
        if (!linux_capability_targets_self(kheader.pid, task)) return SYSCALL_FAULT_(EPERM);
    }
    else if (task && linux_process_scope(task->parent_group))
    {
        if (!linux_capability_targets_self(kheader.pid, task)) return SYSCALL_FAULT_(ESRCH);
    }
    else if (kheader.pid > 0)
    {
        pcb_t process = found_pcb(kheader.pid);
        if (process == NULL || process->status == DEATH) return SYSCALL_FAULT_(ESRCH);
    }
    if (data == NULL) return 0;

    struct user_cap_data kdata[2] = {};
    if (scoped)
        linux_pack_capability_words(sets, kdata);
    else
        linux_legacy_capability_words(linux_current_legacy_ids().uid.value, kdata);

    if (!copy_to_user_pagedir(current_user_pagedir(), data, kdata, sizeof(struct user_cap_data) * (size_t)u32s))
        return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(capset, struct user_cap_header *header, struct user_cap_data *data)
{
    if (header == NULL) return SYSCALL_FAULT_(EFAULT);

    page_directory_t *pagedir = current_user_pagedir();
    struct user_cap_header kheader;
    if (!copy_from_user_pagedir(pagedir, &kheader, header, sizeof(kheader)))
        return SYSCALL_FAULT_(EFAULT);
    int u32s = linux_capability_u32s(kheader.version);
    if (u32s == 0)
    {
        kheader.version = LINUX_CAPABILITY_VERSION_3;
        if (!copy_to_user_pagedir(pagedir, &header->version, &kheader.version, sizeof(kheader.version)))
            return SYSCALL_FAULT_(EFAULT);
        return SYSCALL_FAULT_(EINVAL);
    }
    tcb_t task = get_current_task();
    if (!linux_capability_targets_self(kheader.pid, task)) return SYSCALL_FAULT_(EPERM);

    // In version 1 the unprovided high word stays zero.
    struct user_cap_data requested[2] = {};
    if (data == NULL || !copy_from_user_pagedir(pagedir, requested, data, sizeof(requested[0]) * (size_t)u32s))
        return SYSCALL_FAULT_(EFAULT);

    LinuxCredential *original = task ? task->linux_credential : NULL;
    if (linux_credential_user_namespace(original))
    {
        LinuxCredential *replacement = NULL;
        int error = linux_credential_reduce_capabilities(original, linux_unpack_capability_words(requested), replacement);
        if (error) return SYSCALL_FAULT_(-error);

        // Only the running thread can replace its own reference. Procfs pins
        // a credential under the queue lock; exec detaches only after quiescence.
        auto *queue = task->parent_group->thread_queue;
        bool irq = are_interrupts_enabled();
        close_interrupt;
        spin_lock(&queue->lock);
        task->linux_credential = replacement;
        spin_unlock(&queue->lock);
        if (irq) open_interrupt;
        linux_credential_release(original);
        return 0;
    }

    struct user_cap_data current[2] = {};
    linux_legacy_capability_words(linux_current_legacy_ids().uid.value, current);
    for (int i = 0; i < u32s; ++i)
    {
        if (requested[i].effective != current[i].effective || requested[i].permitted != current[i].permitted ||
            requested[i].inheritable != current[i].inheritable)
            return SYSCALL_FAULT_(EPERM);
    }
    return 0;
}

sys_(sysinfo, struct sysinfo *info)
{
    if (info == NULL) return SYSCALL_FAULT_(EINVAL);

    struct sysinfo kinfo;
    memset(&kinfo, 0, sizeof(kinfo));
    kinfo.uptime   = (int64_t)(bootNanoTime() / 1000000000ULL);
    kinfo.totalram = frame_allocator.origin_frames * PAGE_SIZE;
    kinfo.freeram  = buddy_free_page_count() * PAGE_SIZE;
    kinfo.procs    = pcb_group_queue != NULL && pcb_group_queue->size > UINT16_MAX ? UINT16_MAX :
                     pcb_group_queue != NULL                                      ? (uint16_t)pcb_group_queue->size
                                                                                  : 0;
    kinfo.mem_unit = 1;

    if (!copy_to_user_pagedir(current_user_pagedir(), info, &kinfo, sizeof(kinfo)))
        return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(chmod, char *path, uint64_t mode)
{
    if (path == NULL) return SYSCALL_FAULT_(EINVAL);
    char *resolved = NULL;
    int path_ret = resolve_user_path_at(AT_FDCWD, path, &resolved);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);

    vfs_node_t node = vfs_open(resolved);
    if (busybox_debug_current_linux_abi())
    {
        write_serial_fmt("[busybox-debug] chmod path=%s mode=0%llo open=%s\n",
                         resolved,
                         (unsigned long long)(mode & 07777),
                         node != NULL ? "hit" : "miss");
    }
    free(resolved);
    if (node == NULL) return SYSCALL_FAULT_(ENOENT);
    if (!vfs_check_access(node, NULL, IME_FILE_WRITE))
    {
        int error = vfs_last_error();
        vfs_close(node);
        return SYSCALL_FAULT_(error);
    }

    if (ext4fs_owns_node(node))
    {
        int result = ext4fs_chmod(node, (uint16_t)mode);
        vfs_close(node);
        return result;
    }
    node->mode = (uint16_t)((node->mode & ~07777) | (mode & 07777));
    vfs_close(node);
    return 0;
}

// These metadata handlers may outlive a concurrent descriptor close. Retain
// the node while the descriptor table still owns it, then perform allocation,
// permission checks and filesystem callbacks after releasing both spin locks.
class MetadataFdNode
{
    FdOperation operation_;

public:
    vfs_node_t node = NULL;
    int acquire(int fd, bool allow_path = false)
    {
        int error = operation_.acquire(fd);
        if (error) return error;
        fd_file_handle *handle = operation_.get();
        if (!allow_path && (handle->flags & O_PATH)) return -EBADF;
        if (handle->node->type & (file_pipe | file_ptmx | file_pts)) return -EOPNOTSUPP;
        node = handle->node;
        if (node != rootdir && node->refcount == uint32_t(-1)) return -EOVERFLOW;
        return 0;
    }
};

sys_(fchmod, int fd, uint64_t mode)
{
    MetadataFdNode target;
    int error = target.acquire(fd);
    if (error) return SYSCALL_FAULT_(-error);
    if (!vfs_check_access(target.node, NULL, IME_FILE_WRITE)) return SYSCALL_FAULT_(vfs_last_error());
    if (ext4fs_owns_node(target.node)) return ext4fs_chmod(target.node, (uint16_t)mode);
    target.node->mode = (uint16_t)((target.node->mode & ~07777) | (mode & 07777));
    return 0;
}

static void apply_node_owner(vfs_node_t node, uint32_t owner, uint32_t group)
{
    if (node == NULL) return;
    if (owner != UINT32_MAX) node->owner = owner;
    if (group != UINT32_MAX) node->group = group;
}

sys_(chown, char *path, uint32_t owner, uint32_t group)
{
    return sys_fchownat(AT_FDCWD, path, owner, group, 0, 0, regs);
}

sys_(fchown, int fd, uint32_t owner, uint32_t group)
{
    MetadataFdNode target;
    int error = target.acquire(fd);
    if (error) return SYSCALL_FAULT_(-error);
    if (!vfs_check_access(target.node, NULL, IME_FILE_WRITE)) return SYSCALL_FAULT_(vfs_last_error());
    if (ext4fs_owns_node(target.node)) return ext4fs_chown(target.node, owner, group);
    apply_node_owner(target.node, owner, group);
    return 0;
}

sys_(fchownat, int dirfd, char *pathname, uint32_t owner, uint32_t group, int flags)
{
    if ((flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) != 0) return SYSCALL_FAULT_(EINVAL);
    if (pathname == NULL) return SYSCALL_FAULT_(EINVAL);
    char *resolved = NULL;
    int path_ret = resolve_user_path_at(dirfd, pathname, &resolved);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);

    vfs_node_t node = (flags & AT_SYMLINK_NOFOLLOW) ? vfs_open_no_follow(resolved) : vfs_open(resolved);
    free(resolved);
    if (node == NULL) return SYSCALL_FAULT_(ENOENT);
    if (!vfs_check_access(node, NULL, IME_FILE_WRITE))
    {
        int error = vfs_last_error();
        vfs_close(node);
        return SYSCALL_FAULT_(error);
    }

    if (ext4fs_owns_node(node))
    {
        int result = ext4fs_chown(node, owner, group);
        vfs_close(node);
        return result;
    }
    apply_node_owner(node, owner, group);
    vfs_close(node);
    return 0;
}

sys_(fchmodat, int dirfd, char *pathname, uint64_t mode, int flags)
{
    (void)flags;
    if (pathname == NULL) return SYSCALL_FAULT_(EINVAL);
    char *resolved = NULL;
    int path_ret = resolve_user_path_at(dirfd, pathname, &resolved);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);

    vfs_node_t node = vfs_open(resolved);
    if (busybox_debug_current_linux_abi())
    {
        write_serial_fmt("[busybox-debug] fchmodat dirfd=%d path=%s mode=0%llo flags=0x%x open=%s\n",
                         dirfd,
                         resolved,
                         (unsigned long long)(mode & 07777),
                         flags,
                         node != NULL ? "hit" : "miss");
    }
    free(resolved);
    if (node == NULL) return SYSCALL_FAULT_(ENOENT);
    if (!vfs_check_access(node, NULL, IME_FILE_WRITE))
    {
        int error = vfs_last_error();
        vfs_close(node);
        return SYSCALL_FAULT_(error);
    }

    if (ext4fs_owns_node(node))
    {
        int result = ext4fs_chmod(node, (uint16_t)mode);
        vfs_close(node);
        return result;
    }
    node->mode = (uint16_t)((node->mode & ~07777) | (mode & 07777));
    vfs_close(node);
    return 0;
}

sys_(utimensat, int dirfd, char *pathname, const struct timespec *times, int flags)
{
    if ((flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) != 0) return SYSCALL_FAULT_(EINVAL);
    if (times != NULL && !user_range_mapped(current_user_pagedir(), times, sizeof(struct timespec) * 2))
        return SYSCALL_FAULT_(EFAULT);

    char *kpath = NULL;
    bool target_fd = pathname == NULL;
    if (pathname != NULL)
    {
        int copy_ret = copy_string_from_user(&kpath, pathname, USER_PATH_MAX);
        if (copy_ret < 0) return SYSCALL_FAULT_((int)-copy_ret);
        target_fd = (flags & AT_EMPTY_PATH) && kpath[0] == '\0';
    }

    char *resolved = NULL;
    vfs_node_t node = NULL;
    bool close_node = true;
    MetadataFdNode retained_fd;
    if (target_fd)
    {
        if (dirfd == AT_FDCWD)
        {
            free(kpath);
            return SYSCALL_FAULT_(EINVAL);
        }
        int error = retained_fd.acquire(dirfd, pathname != NULL);
        free(kpath);
        kpath = NULL;
        if (error) return SYSCALL_FAULT_(-error);
        node = retained_fd.node;
        close_node = false;
    }
    else
    {
        resolved = at_resolve_pathname(dirfd, kpath);
        free(kpath);
        kpath = NULL;
        if (resolved == NULL) return SYSCALL_FAULT_(ENOENT);
        node = (flags & AT_SYMLINK_NOFOLLOW) ? vfs_open_no_follow(resolved) : vfs_open(resolved);
        free(resolved);
    }
    if (node == NULL) return SYSCALL_FAULT_(ENOENT);
    if (!vfs_check_access(node, NULL, IME_FILE_WRITE))
    {
        int error = vfs_last_error();
        if (close_node) vfs_close(node);
        return SYSCALL_FAULT_(error);
    }

    if (ext4fs_owns_node(node))
    {
        struct timespec ktimes[2];
        if (times && !copy_from_user_pagedir(current_user_pagedir(), ktimes, times, sizeof(ktimes)))
        {
            if (close_node) vfs_close(node);
            return SYSCALL_FAULT_(EFAULT);
        }
        int result = ext4fs_utimens(node, times ? ktimes : NULL);
        if (close_node) vfs_close(node);
        return result;
    }

    uint64_t now = realtime_ns();
    if (times == NULL)
    {
        node->readtime = now;
        node->writetime = now;
    }
    else
    {
        struct timespec ktimes[2];
        if (!copy_from_user_pagedir(current_user_pagedir(), ktimes, times, sizeof(ktimes)))
        {
            if (close_node) vfs_close(node);
            return SYSCALL_FAULT_(EFAULT);
        }
        for (int i = 0; i < 2; i++)
        {
            if (ktimes[i].tv_nsec != UTIME_NOW && ktimes[i].tv_nsec != UTIME_OMIT &&
                (ktimes[i].tv_nsec < 0 || ktimes[i].tv_nsec >= 1000000000L))
            {
                if (close_node) vfs_close(node);
                return SYSCALL_FAULT_(EINVAL);
            }
        }

        if (ktimes[0].tv_nsec == UTIME_NOW) node->readtime = now;
        else if (ktimes[0].tv_nsec != UTIME_OMIT)
        {
            if (ktimes[0].tv_sec < 0 ||
                (uint64_t)ktimes[0].tv_sec > (UINT64_MAX - (uint64_t)ktimes[0].tv_nsec) / 1000000000ULL)
            {
                if (close_node) vfs_close(node);
                return SYSCALL_FAULT_(EINVAL);
            }
            node->readtime = (uint64_t)ktimes[0].tv_sec * 1000000000ULL + (uint64_t)ktimes[0].tv_nsec;
        }

        if (ktimes[1].tv_nsec == UTIME_NOW) node->writetime = now;
        else if (ktimes[1].tv_nsec != UTIME_OMIT)
        {
            if (ktimes[1].tv_sec < 0 ||
                (uint64_t)ktimes[1].tv_sec > (UINT64_MAX - (uint64_t)ktimes[1].tv_nsec) / 1000000000ULL)
            {
                if (close_node) vfs_close(node);
                return SYSCALL_FAULT_(EINVAL);
            }
            node->writetime = (uint64_t)ktimes[1].tv_sec * 1000000000ULL + (uint64_t)ktimes[1].tv_nsec;
        }
    }

    if (close_node) vfs_close(node);
    return 0;
}

sys_(utimes, char *filename, const struct timeval *times)
{
    if (filename == NULL) return SYSCALL_FAULT_(EINVAL);
    if (times != NULL && !user_range_mapped(current_user_pagedir(), times, sizeof(struct timeval) * 2))
        return SYSCALL_FAULT_(EFAULT);

    char *resolved = NULL;
    int path_ret = resolve_user_path_at(AT_FDCWD, filename, &resolved);
    if (path_ret < 0) return SYSCALL_FAULT_((int)-path_ret);

    vfs_node_t node = vfs_open(resolved);
    free(resolved);
    if (node == NULL) return SYSCALL_FAULT_(ENOENT);
    if (!vfs_check_access(node, NULL, IME_FILE_WRITE))
    {
        int error = vfs_last_error();
        vfs_close(node);
        return SYSCALL_FAULT_(error);
    }

    if (ext4fs_owns_node(node))
    {
        struct timespec ktimes[2];
        if (times)
        {
            struct timeval ktv[2];
            if (!copy_from_user_pagedir(current_user_pagedir(), ktv, times, sizeof(ktv)))
            {
                vfs_close(node);
                return SYSCALL_FAULT_(EFAULT);
            }
            for (int i = 0; i < 2; ++i)
            {
                if (ktv[i].tv_usec < 0 || ktv[i].tv_usec >= 1000000L)
                {
                    vfs_close(node);
                    return SYSCALL_FAULT_(EINVAL);
                }
                ktimes[i].tv_sec = ktv[i].tv_sec;
                ktimes[i].tv_nsec = ktv[i].tv_usec * 1000L;
            }
        }
        int result = ext4fs_utimens(node, times ? ktimes : NULL);
        vfs_close(node);
        return result;
    }

    if (times != NULL)
    {
        struct timeval ktv[2];
        if (!copy_from_user_pagedir(current_user_pagedir(), ktv, times, sizeof(ktv)))
        {
            vfs_close(node);
            return SYSCALL_FAULT_(EFAULT);
        }
        for (int i = 0; i < 2; i++)
        {
            if (ktv[i].tv_sec < 0 || ktv[i].tv_usec < 0 || ktv[i].tv_usec >= 1000000L)
            {
                vfs_close(node);
                return SYSCALL_FAULT_(EINVAL);
            }
        }
        node->readtime = (uint64_t)ktv[0].tv_sec * 1000000000ULL + (uint64_t)ktv[0].tv_usec * 1000ULL;
        node->writetime = (uint64_t)ktv[1].tv_sec * 1000000000ULL + (uint64_t)ktv[1].tv_usec * 1000ULL;
    }
    else
    {
        uint64_t now = realtime_ns();
        node->readtime = now;
        node->writetime = now;
    }

    vfs_close(node);
    return 0;
}

sys_(fsopen, char *fsname, uint32_t flags)
{

    vfs_filesystem_t filesystem = NULL;
    vfs_filesystem_t pos, n;
    llist_for_each(pos, n, &fs_metadata_list, node)
    {
        if (strcmp(pos->name, fsname) != 0)
        {
            filesystem = pos;
            break;
        }
    }

    if (filesystem == NULL) return SYSCALL_FAULT_(ENOENT);

    vfs_node_t node = vfs_node_alloc(NULL, NULL);
    if (!node) return SYSCALL_FAULT_(ENOMEM);
    node->type      = file_none;
    node->handle    = filesystem;
    node->size = 0;

    fd_file_handle *handle =  (fd_file_handle*)calloc(1, sizeof(fd_file_handle));
    if (!handle) { free(node); return SYSCALL_FAULT_(ENOMEM); }
    handle->node = node;
    handle->flags = flags;
    int fd = fd_install_handle(get_current_task()->parent_group, handle, 0, false);
    if (fd < 0) { free(handle); free(node); return SYSCALL_FAULT_(-fd); }
    return fd;
}

sys_(getppid)
{
    pcb_t process = get_current_task()->parent_group;
    return linux_process_parent_pid(process, linux_process_scope(process));
}

sys_(mincore, uint64_t addr, uint64_t size, uint64_t vec)
{
    if (size == 0) { return 0; }

    if ((addr & (PAGE_SIZE - 1)) != 0) return SYSCALL_FAULT_(EINVAL);

    uint64_t aligned_size = 0;
    if (!align_up_u64(size, PAGE_SIZE, &aligned_size)) return SYSCALL_FAULT_(ENOMEM);
    if (check_user_overflow(addr, aligned_size)) return SYSCALL_FAULT_(ENOMEM);

    uint64_t num_pages = aligned_size / PAGE_SIZE;
    if (vec == 0 || check_user_overflow(vec, num_pages)) return SYSCALL_FAULT_(EFAULT);

    tcb_t task = get_current_task();
    pcb_t process = task != NULL ? task->parent_group : NULL;
    if (process == NULL || process->pagedir == NULL) return SYSCALL_FAULT_(EFAULT);

    uint8_t *kvec = (uint8_t *)malloc((size_t)num_pages);
    if (kvec == NULL) return SYSCALL_FAULT_(ENOMEM);

    mm_op_lock_acquire();
    for (uint64_t i = 0; i < num_pages; i++)
    {
        uint64_t page = addr + i * PAGE_SIZE;
        uint64_t flags = 0;
        bool present = page_table_get_flags(process->pagedir, page, &flags) &&
                       ((flags & (PTE_PRESENT | PTE_USER)) == (PTE_PRESENT | PTE_USER));
        if (vma_find(&process->vma_manager, page) == NULL && !present)
        {
            mm_op_lock_release();
            free(kvec);
            return SYSCALL_FAULT_(ENOMEM);
        }

        kvec[i] = present ? 1 : 0;
    }
    mm_op_lock_release();

    bool copied = copy_to_user_pagedir(process->pagedir, (void *)vec, kvec, (size_t)num_pages);
    free(kvec);
    if (!copied) return SYSCALL_FAULT_(EFAULT);
    return 0;
}

sys_(pivot_root, char *new_root, char *put_old)
{
    if (!ime_vfs_access(NULL, NULL, IME_FILE_MOUNT)) return SYSCALL_FAULT_(EPERM);
    //TODO 未经测试和验证的实现
    vfs_node_t nroot = vfs_open(new_root);
    vfs_node_t src_root;
    if (nroot == NULL) return SYSCALL_FAULT_(ENOENT);
    vfs_node_t oroot;
    if (!nroot->is_mount)
    {
        vfs_close(nroot);
        goto error_pr;
    }
    oroot = vfs_open(put_old);
    if (oroot == NULL) return SYSCALL_FAULT_(ENOENT);
    if (!(oroot->type & file_dir)) goto error_pr;
    if (list_length(oroot->child) > 0) goto error_pr;
    if (oroot->root != nroot) goto error_pr;
    src_root = get_rootdir();
    set_rootdir(nroot);
    oroot->handle = src_root->handle;
    oroot->child  = src_root->child;
    return 0;
error_pr:
    return SYSCALL_FAULT_(EINVAL);
}


sys_(statfs, char *path, struct statfs *buf)
{
    if (path == NULL || buf == NULL) return SYSCALL_FAULT_(EINVAL);

    char *kpath = NULL;
    int ret = copy_string_from_user(&kpath, path, USER_PATH_MAX);
    if (ret < 0) return SYSCALL_FAULT_((int)-ret);

    vfs_node_t node = vfs_open(kpath);
    free(kpath);
    if (node == NULL) return SYSCALL_FAULT_(ENOENT);
    uint64_t status = statfs_kernel_node(node, buf);
    vfs_close(node);
    return status;
}

sys_(fstatfs, int fd, struct statfs *buf)
{
    if (fd < 0 || buf == NULL) return SYSCALL_FAULT_(EINVAL);
    FdOperation descriptor_pin;
    int descriptor_error = descriptor_pin.acquire(fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *handle = descriptor_pin.get();
    if (handle == NULL || handle->node == NULL) return SYSCALL_FAULT_(EBADF);
    return statfs_kernel_node(handle->node, buf);
}


sys_(sendfile, int out_fd, int in_fd, uint64_t *offset_ptr, size_t count)
{
    FdOperation source_pin, destination_pin;
    int descriptor_error = source_pin.acquire(in_fd);
    if (!descriptor_error) descriptor_error = destination_pin.acquire(out_fd);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    FdPositionScope position;
    descriptor_error = position.acquire(source_pin, &destination_pin, offset_ptr == NULL, true);
    if (descriptor_error) return SYSCALL_FAULT_(-descriptor_error);
    fd_file_handle *out_handle = destination_pin.get();
    fd_file_handle *in_handle = source_pin.get();
    if (out_handle == NULL || in_handle == NULL) return SYSCALL_FAULT_(EBADF);


    uint64_t current_offset = in_handle->offset;
    if (offset_ptr && !copy_from_user_pagedir(current_user_pagedir(), &current_offset, offset_ptr,
                                            sizeof(current_offset))) return SYSCALL_FAULT_(EFAULT);
    size_t   total_sent     = 0;

    size_t remaining = count;

    char *buffer = (char *)malloc(SENDFILE_BUF_SIZE);
    if (buffer == NULL) { return SYSCALL_FAULT_(ENOMEM); }

    while (remaining > 0)
    {
        size_t bytes_to_read = remaining < SENDFILE_BUF_SIZE ? remaining : SENDFILE_BUF_SIZE;
        size_t bytes_read;
        size_t bytes_written;
        bytes_read = vfs_read(in_handle->node, buffer, current_offset, bytes_to_read);
        if (bytes_read == 0 || (ssize_t)bytes_read < 0)
        {
            if (bytes_read == (size_t)VFS_STATUS_FAILED && total_sent == 0)
            {
                free(buffer);
                return SYSCALL_FAULT_(vfs_last_error());
            }
            break;
        }
        bytes_written = vfs_write(out_handle->node, buffer, out_handle->offset, bytes_read);
        if ((ssize_t)bytes_written < 0)
        {
            if (total_sent == 0)
            {
                free(buffer);
                return bytes_written == (size_t)VFS_STATUS_FAILED ? SYSCALL_FAULT_(vfs_last_error()) : bytes_written;
            }
            break;
        }
        if (bytes_written == 0) break;
        if (bytes_written < bytes_read) { bytes_read = bytes_written; }
        current_offset     += bytes_read;
        out_handle->offset += bytes_read;
        total_sent         += bytes_read;
        remaining          -= bytes_read;
    }
    free(buffer);
    if (offset_ptr != NULL)
    {
        if (!copy_to_user_pagedir(current_user_pagedir(), offset_ptr, &current_offset, sizeof(current_offset)))
            return total_sent ? total_sent : SYSCALL_FAULT_(EFAULT);
    }
    else
    {
        in_handle->offset = current_offset;
    }
    return total_sent;
}
