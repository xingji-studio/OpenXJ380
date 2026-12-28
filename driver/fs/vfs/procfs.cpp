// SPDX-License-Identifier: Apache-2.0
#define ALL_IMPLEMENTATION
#include <procfs.h>
#include <acpi/battery.h>
#include <efi/boot.h>
#include <errno.h>
#include <input_method.h>
#include <task/pcb.h>
#include <task/scheduler.h>
#include <fs/vfs/vfs.h>
#include <mm/frame.h>
#include <mm/buddy.h>
#include <syscall/syscall.h>
#include <proto.hpp>
#include <user/user.h>
#include <smp/smp.h>
#include <cpu/regio.h>
#include <syscall/fd_lifetime.h>
#include <task/linux_task_identity.h>
#include <user/linux_user_namespace.h>
#include <user/permissions.h>

static int procfs_id     = 0;
static int proc_self_id  = 0;
static tcb_t procfs_bootstrap_owner;
static uint64_t procfs_bootstrap_tid;
vfs_node_t procfs_root   = NULL;
spin_t     procfs_oplock = SPIN_INIT;
extern lock_queue   *pcb_group_queue;
extern XSK_SMP_INFO *xsi;

// A process file can outlive both its name and its PCB. Context references keep
// that identity alive, while operation tickets alone retain access to the PCB.
// Collection withdraws the process first, retires its context, and waits for
// these bounded task-context operations before freeing process-owned storage.
struct ProcfsProcessContext
{
    pcb_t identity;
    pcb_t task;
    uint64_t pid;
    LinuxPidIdentity *linux_identity;
    uint64_t references;
    uint64_t active;
    vfs_node_t node;
    vfs_node_t mount_pin;
    ProcfsProcessContext *next;
    bool retired;
    bool collecting;
};

struct ProcfsOperationRecord
{
    ProcfsProcessContext *process;
    pcb_t task;
    tcb_t owner;
    ProcfsOperationRecord *next;
};

static spin_t process_context_lock = SPIN_INIT;
static ProcfsProcessContext *process_contexts;
static ProcfsProcessContext *retired_contexts;
static ProcfsOperationRecord *process_operations;

static const LinuxPidNamespace *procfs_pid_observer()
{
    const tcb_t caller = get_current_task();
    return caller ? linux_process_scope(caller->parent_group) : nullptr;
}

static bool procfs_pid_visible(const ProcfsProcessContext *process, const LinuxPidNamespace *observer)
{
    return !observer || linux_pid_identity_project(process->linux_identity, observer) != 0;
}

static void procfs_destroy_context(ProcfsProcessContext *process)
{
    vfs_node_t mount = process->mount_pin;
    linux_pid_identity_release(process->linux_identity);
    free(process);
    if (mount) vfs_close(mount);
}

class ProcfsSpinGuard
{
    spin_t *lock;
    uint64_t flags;
public:
    explicit ProcfsSpinGuard(spin_t *value) : lock(value), flags(get_rflags())
    {
        __asm__ volatile("cli" ::: "memory");
        spin_lock(lock);
    }
    ~ProcfsSpinGuard()
    {
        spin_unlock(lock);
        if (flags & (1ULL << 9)) __asm__ volatile("sti" ::: "memory");
    }
};

static void procfs_context_release(ProcfsProcessContext *process)
{
    if (!process) return;
    bool release = false;
    {
        ProcfsSpinGuard guard(&process_context_lock);
        if (process->references) release = --process->references == 0;
    }
    if (release) procfs_destroy_context(process);
}

static bool procfs_context_retain(ProcfsProcessContext *process)
{
    ProcfsSpinGuard guard(&process_context_lock);
    if (!process || process->references == uint64_t(-1)) return false;
    ++process->references;
    return true;
}

static ProcfsOperationRecord *procfs_operation_acquire(ProcfsProcessContext *process)
{
    if (!get_current_task() || !scheduler_is_enabled()) return NULL;
    const auto *observer = procfs_pid_observer();
    auto *record = static_cast<ProcfsOperationRecord *>(malloc(sizeof(ProcfsOperationRecord)));
    if (!record) return NULL;
    bool captured = false;
    {
        ProcfsSpinGuard guard(&process_context_lock);
        if (process && !process->retired && process->task && procfs_pid_visible(process, observer) &&
            process->references != uint64_t(-1) &&
            process->active != uint64_t(-1))
        {
            record->process = process;
            record->task = process->task;
            record->owner = get_current_task();
            record->next = process_operations;
            process_operations = record;
            ++process->references;
            ++process->active;
            captured = true;
        }
    }
    if (!captured) { free(record); return NULL; }
    return record;
}

static bool procfs_process_listed(pcb_t task)
{
    return task && task->status != DEATH && task->status != OUT &&
           __atomic_load_n(&task->fd_cleanup_state, __ATOMIC_ACQUIRE) < 3;
}

static ProcfsOperationRecord *procfs_operation_for_pid(uint64_t pid, bool initial_number)
{
    if (!pcb_group_queue || !get_current_task() || !scheduler_is_enabled()) return NULL;
    const auto *observer = procfs_pid_observer();
    auto *candidate = static_cast<ProcfsProcessContext *>(calloc(1, sizeof(ProcfsProcessContext)));
    auto *record = static_cast<ProcfsOperationRecord *>(malloc(sizeof(ProcfsOperationRecord)));
    if (!candidate || !record) { free(candidate); free(record); return NULL; }
    bool captured = false, published = false;
    {
        // This lock proves the PCB has not been withdrawn by collection. No
        // allocator, filesystem callback or wait occurs in either locked scope.
        ProcfsSpinGuard list_guard(&pcb_group_queue->lock);
        pcb_t task = NULL;
        for (lock_node *entry = pcb_group_queue->head; entry; entry = entry->next)
        {
            auto *process = static_cast<pcb_t>(entry->data);
            if (!procfs_process_listed(process)) continue;
            const int32_t visible = linux_process_pid(process, observer);
            if (observer && !visible) continue;
            if ((initial_number || !observer ? process->pid : uint64_t(visible)) == pid)
            {
                task = process;
                break;
            }
        }
        if (task)
        {
            ProcfsSpinGuard guard(&process_context_lock);
            ProcfsProcessContext *process = process_contexts;
            while (process && (process->identity != task || process->pid != task->pid)) process = process->next;
            if (!process && linux_pid_identity_retain(task->linux_pid_identity))
            {
                process = candidate;
                process->identity = process->task = task;
                process->pid = task->pid;
                process->linux_identity = task->linux_pid_identity;
                process->references = 1; // Published-context registry hold.
                process->next = process_contexts;
                process_contexts = process;
                published = true;
            }
            if (process && !process->retired && process->references != uint64_t(-1) &&
                process->active != uint64_t(-1))
            {
                record->process = process;
                record->task = task;
                record->owner = get_current_task();
                record->next = process_operations;
                process_operations = record;
                ++process->references;
                ++process->active;
                captured = true;
            }
        }
    }
    if (!published) free(candidate);
    if (!captured) { free(record); return NULL; }
    return record;
}

static void procfs_operation_release(ProcfsOperationRecord *record)
{
    if (!record) return;
    ProcfsProcessContext *release = NULL;
    bool found = false;
    {
        ProcfsSpinGuard guard(&process_context_lock);
        ProcfsOperationRecord **link = &process_operations;
        while (*link && *link != record) link = &(*link)->next;
        if (*link)
        {
            *link = record->next;
            ProcfsProcessContext *process = record->process;
            --process->active;
            if (!--process->references) release = process;
            found = true;
        }
    }
    if (found) free(record);
    if (release) procfs_destroy_context(release);
}

class ProcfsOperation
{
    ProcfsOperationRecord *record = NULL;
public:
    ProcfsOperation() = default;
    explicit ProcfsOperation(ProcfsProcessContext *process) { if (process) record = procfs_operation_acquire(process); }
    ~ProcfsOperation() { procfs_operation_release(record); }
    bool acquire(uint64_t pid, bool initial_number = false)
    {
        record = procfs_operation_for_pid(pid, initial_number);
        return record != NULL;
    }
    pcb_t get() const { return record ? record->task : NULL; }
    ProcfsProcessContext *context() const { return record ? record->process : NULL; }
    ProcfsOperation(const ProcfsOperation &) = delete;
    ProcfsOperation &operator=(const ProcfsOperation &) = delete;
};

static vfs_node_t procfs_ensure_process(ProcfsOperation &operation);

static size_t procfs_copy_content(void *addr, size_t offset, size_t size, const char *content, size_t content_len);
enum class ProcfsNumberDirectory { Links, Info, Threads, Processes };
static void procfs_refresh_number_dir(vfs_node_t directory, ProcfsOperation &operation, ProcfsNumberDirectory kind);
static void procfs_refresh_fd_dir(vfs_node_t fd_dir, ProcfsOperation &operation);
static void procfs_refresh_task_dir(vfs_node_t directory, ProcfsOperation &operation);
static int procfs_thread_numbers(pcb_t process, size_t *numbers, size_t capacity, size_t &count);
static bool procfs_thread_present(pcb_t process, size_t tid);
static int procfs_lookup_name(vfs_node_t directory, const char *name, char *canonical, size_t capacity);
static bool procfs_fd_number(const char *name, size_t &number);

static int procfs_self_fdinfo_access(pcb_t target)
{
    // This interface is for a process's own descriptors. Do not reuse native
    // roles as the equivalent of Linux's cross-process ptrace access policy.
    if (!target) return -ENOENT;
    tcb_t caller = get_current_task();
    return caller && caller->parent_group == target ? 0 : -EACCES;
}

static int64_t procfs_self_pid()
{
    const tcb_t task = get_current_task();
    const pcb_t process = task ? task->parent_group : nullptr;
    if (!process) return -1;
    return linux_process_pid(process, linux_process_scope(process));
}

static size_t procfs_thread_number(tcb_t thread, const LinuxPidNamespace *observer)
{
    if (!observer && !linux_process_scope(thread->parent_group)) return thread->tid;
    return linux_thread_tid(thread, observer);
}

static bool procfs_thread_listed(tcb_t thread)
{
    if (!thread) return false;
    const TaskStatus state = __atomic_load_n(&thread->status, __ATOMIC_ACQUIRE);
    return state != DEATH && state != OUT;
}

// Cached names are in the initial view. Other views are computed from
// retained identities; path rendering must not take a PCB or thread lock.
static int procfs_caller_view(vfs_node_t node, uint32_t *number)
{
    auto *handle = static_cast<const proc_handle_t *>(node->handle);
    if (!handle || !handle->process) return 0;
    auto *process = handle->process;
    if (__atomic_load_n(&process->retired, __ATOMIC_ACQUIRE)) return -ENOENT;
    const auto *observer = procfs_pid_observer();
    if (!observer) return 0;
    const int32_t pid = linux_pid_identity_project(process->linux_identity, observer);
    if (!pid) return -ENOENT;
    if (number && !strcmp(handle->name, "proc_pid_dir")) *number = pid;
    else if (number && !strcmp(handle->name, "proc_thread_dir"))
    {
        const int32_t tid = linux_pid_identity_project(handle->thread_identity, observer);
        if (!tid) return -ENOENT;
        *number = tid;
    }
    return 0;
}

static uint64_t procfs_next_inode()
{
    // Zero is reserved by libc readdir as an unused entry.
    static uint64_t next_inode;
    return __atomic_add_fetch(&next_inode, uint64_t(1), __ATOMIC_RELAXED);
}

const char filesystems_content[] = //"nodev\tsysfs\n"
    "nodev\ttmpfs\n"
    "nodev\tproc\n"
    "nodev\tmodfs\n"
    "     \text4\n"
    "     \text3\n"
    "     \text2\n";

static int dummy() {
    return 0;
}

static int udummy() {
    return VFS_STATUS_FAILED;
}

// 为保证兼容性，这块只能装 Linux 了（恼）
static const char *procfs_kernel_cmdline()
{
    return "";
}

static const char *procfs_kernel_version()
{
    return "Linux version 6.6.30 (xj380@localhost) (x86_64-xj380-gcc) #1 SMP PREEMPT_DYNAMIC Wed May 6 00:00:00 CST 2026\n";
}

static const char *procfs_kernel_ostype()
{
    return "Linux\n";
}

static const char *procfs_kernel_osrelease()
{
    return "6.6.30\n";
}

static const char *procfs_kernel_hostname()
{
    return "localhost\n";
}

static size_t procfs_copy_task_cmdline(pcb_t task, void *addr, size_t offset, size_t size)
{
    if (addr == NULL || task == NULL) return VFS_STATUS_FAILED;

    size_t total = 0;
    if (task->argv != NULL && task->argc > 0)
    {
        for (size_t i = 0; i < task->argc && task->argv[i] != NULL; i++)
            total += strlen(task->argv[i]) + 1;
    }
    else if (task->cmdline != NULL)
    {
        total = strlen(task->cmdline);
    }

    if (offset >= total) return 0;

    size_t copied = 0;
    size_t pos = 0;
    uint8_t *out = (uint8_t *)addr;
    if (task->argv != NULL && task->argc > 0)
    {
        for (size_t i = 0; i < task->argc && task->argv[i] != NULL && copied < size; i++)
        {
            const char *arg = task->argv[i];
            size_t arg_len = strlen(arg) + 1;
            if (offset < pos + arg_len)
            {
                size_t in_arg = offset > pos ? offset - pos : 0;
                size_t chunk = MIN(size - copied, arg_len - in_arg);
                memcpy(out + copied, arg + in_arg, chunk);
                copied += chunk;
                offset += chunk;
            }
            pos += arg_len;
        }
        return copied;
    }

    return procfs_copy_content(addr, offset, size, task->cmdline ? task->cmdline : "", total);
}

static size_t procfs_task_cmdline_len(pcb_t task)
{
    if (task == NULL) return 0;
    if (task->argv != NULL && task->argc > 0)
    {
        size_t total = 0;
        for (size_t i = 0; i < task->argc && task->argv[i] != NULL; i++)
            total += strlen(task->argv[i]) + 1;
        return total;
    }
    return task->cmdline ? strlen(task->cmdline) : 0;
}

static char *proc_gen_meminfo(size_t *content_len)
{
    uint64_t total_kb = (frame_allocator.origin_frames * PAGE_SIZE) / 1024;
    uint64_t free_kb = (buddy_free_page_count() * PAGE_SIZE) / 1024;
    char *buffer = (char *)malloc(PAGE_SIZE);
    int len = sprintf(buffer,
                      "MemTotal:       %llu kB\n"
                      "MemFree:        %llu kB\n"
                      "MemAvailable:   %llu kB\n"
                      "Buffers:        0 kB\n"
                      "Cached:         0 kB\n"
                      "SwapCached:     0 kB\n"
                      "SwapTotal:      0 kB\n"
                      "SwapFree:       0 kB\n",
                      (unsigned long long)total_kb,
                      (unsigned long long)free_kb,
                      (unsigned long long)free_kb);
    *content_len = len > 0 ? (size_t)len : 0;
    return buffer;
}

static char *proc_gen_uptime(size_t *content_len)
{
    uint64_t ns = bootNanoTime();
    uint64_t sec = ns / 1000000000ULL;
    uint64_t cent = (ns % 1000000000ULL) / 10000000ULL;
    char *buffer = (char *)malloc(64);
    int len = sprintf(buffer, "%llu.%02llu %llu.%02llu\n",
                      (unsigned long long)sec,
                      (unsigned long long)cent,
                      (unsigned long long)sec,
                      (unsigned long long)cent);
    *content_len = len > 0 ? (size_t)len : 0;
    return buffer;
}

static char *proc_gen_loadavg(size_t *content_len)
{
    uint64_t runnable = 0;
    uint64_t total = 0;
    uint64_t last = 0;
    const auto *observer = procfs_pid_observer();
    if (pcb_group_queue != NULL)
    {
        ProcfsSpinGuard guard(&pcb_group_queue->lock);
        queue_foreach(pcb_group_queue, node)
        {
            pcb_t task = (pcb_t)node->data;
            const int32_t pid = linux_process_pid(task, observer);
            if (!task || (observer && (!pid || !procfs_process_listed(task)))) continue;
            ++total;
            if (uint64_t(pid) > last) last = pid;
            if (task->status == RUNNING || task->status == START || task->status == CREATE)
                runnable++;
        }
    }
    // This counter is global. Within a private view report the highest live
    // visible process ID rather than exposing the global allocation cursor.
    if (!observer) last = now_tid > 0 ? now_tid - 1 : 0;

    char *buffer = (char *)malloc(128);
    int len = sprintf(buffer, "0.00 0.00 0.00 %llu/%llu %llu\n",
                      (unsigned long long)runnable,
                      (unsigned long long)total,
                      (unsigned long long)last);
    *content_len = len > 0 ? (size_t)len : 0;
    return buffer;
}

static char *proc_gen_root_stat(size_t *content_len)
{
    uint64_t procs = 0;
    if (pcb_group_queue)
    {
        const auto *observer = procfs_pid_observer();
        ProcfsSpinGuard guard(&pcb_group_queue->lock);
        if (!observer) procs = pcb_group_queue->size;
        else
            queue_foreach(pcb_group_queue, node)
            {
                auto *task = static_cast<pcb_t>(node->data);
                if (procfs_process_listed(task) && linux_process_pid(task, observer)) ++procs;
            }
    }
    uint64_t uptime_ticks = bootNanoTime() / 10000000ULL;
    char *buffer = (char *)malloc(PAGE_SIZE);
    int len = sprintf(buffer,
                      "cpu  0 0 0 %llu 0 0 0 0 0 0\n"
                      "cpu0 0 0 0 %llu 0 0 0 0 0 0\n"
                      "intr 0\n"
                      "ctxt 0\n"
                      "btime 0\n"
                      "processes %llu\n"
                      "procs_running 1\n"
                      "procs_blocked 0\n",
                      (unsigned long long)uptime_ticks,
                      (unsigned long long)uptime_ticks,
                      (unsigned long long)procs);
    *content_len = len > 0 ? (size_t)len : 0;
    return buffer;
}

static uint32_t proc_task_uid(pcb_t task)
{
    if (task == NULL) return 0;
    if (task->thread_queue != NULL)
    {
        ProcfsSpinGuard guard(&task->thread_queue->lock);
        queue_foreach(task->thread_queue, node)
        {
            tcb_t thread = (tcb_t)node->data;
            if (thread != NULL && thread->user_info != NULL) return user_uid(thread->user_info);
        }
    }
    return user_uid(&task->permission_user);
}

static uint32_t proc_task_gid(pcb_t task)
{
    if (task == NULL) return 0;
    if (task->thread_queue != NULL)
    {
        ProcfsSpinGuard guard(&task->thread_queue->lock);
        queue_foreach(task->thread_queue, node)
        {
            tcb_t thread = (tcb_t)node->data;
            if (thread != NULL && thread->user_info != NULL) return user_gid(thread->user_info);
        }
    }
    return user_gid(&task->permission_user);
}

static size_t procfs_copy_content(void *addr, size_t offset, size_t size, const char *content, size_t content_len)
{
    if (addr == NULL || content == NULL) return VFS_STATUS_FAILED;
    if (offset >= content_len) return 0;
    size_t to_copy = MIN(size, content_len - offset);
    memcpy(addr, content + offset, to_copy);
    return to_copy;
}

static char proc_task_state(pcb_t task)
{
    if (task == NULL) return 'T';
    switch (task->status)
    {
    case RUNNING: return 'R';
    case WAIT:
    case FUTEX:
    case START:
    case CREATE: return 'S';
    case ZOMBIE: return 'Z';
    case DEATH:
    case OUT:
    default: return 'T';
    }
}

static const char *proc_task_state_text(pcb_t task)
{
    switch (proc_task_state(task))
    {
    case 'R': return "R (running)";
    case 'S': return "S (sleeping)";
    case 'Z': return "Z (zombie)";
    default: return "T (stopped)";
    }
}

struct ProcfsStatThreads
{
    uint64_t pending, blocked, ignored, caught, start_stack;
    uint32_t processor;
    size_t count;
};

static ProcfsStatThreads procfs_stat_threads(pcb_t task)
{
    ProcfsStatThreads snapshot = {};
    if (!task->thread_queue) return snapshot;
    // Exec can retire sibling TCBs while a procfs operation still pins the PCB.
    ProcfsSpinGuard guard(&task->thread_queue->lock);
    queue_foreach(task->thread_queue, node)
    {
        const tcb_t thread = static_cast<tcb_t>(node->data);
        if (!procfs_thread_listed(thread)) continue;
        snapshot.pending |= __atomic_load_n(&thread->signal, __ATOMIC_ACQUIRE);
        snapshot.blocked |= __atomic_load_n(&thread->blocked, __ATOMIC_ACQUIRE);
        if (snapshot.count++) continue;
        snapshot.start_stack = thread->user_stack;
        snapshot.processor = thread->cpu_id;
        for (size_t i = 0; i < MAX_SIGNALS; ++i)
        {
            const auto handler = __atomic_load_n(&thread->actions[i].sa_handler, __ATOMIC_ACQUIRE);
            if (handler == SIG_IGN) snapshot.ignored |= 1ULL << i;
            else if (handler && handler != SIG_DFL) snapshot.caught |= 1ULL << i;
        }
    }
    return snapshot;
}

struct ProcfsPidFields
{
    int pid, parent, group, session;
};

static ProcfsPidFields procfs_pid_fields(pcb_t task)
{
    const auto *observer = procfs_pid_observer();
    ProcfsPidFields fields = {linux_process_pid(task, observer), 0, 0, 0};
    if (!pcb_group_queue) return fields;
    ProcfsSpinGuard guard(&pcb_group_queue->lock);
    fields.parent = linux_process_pid(task->parent_task, observer);
    fields.group = linux_process_group(task, observer);
    fields.session = linux_process_session(task, observer);
    return fields;
}

static void proc_task_vma_bounds(pcb_t task, uint64_t *start_code, uint64_t *end_code,
                                 uint64_t *start_data, uint64_t *end_data)
{
    if (start_code) *start_code = 0;
    if (end_code) *end_code = 0;
    if (start_data) *start_data = 0;
    if (end_data) *end_data = 0;
    if (task == NULL) return;

    const uint64_t invalid_addr = ~0ULL;
    uint64_t code_start = invalid_addr;
    uint64_t data_start = invalid_addr;
    uint64_t code_end = 0;
    uint64_t data_end = 0;

    for (vma_t *vma = task->vma_manager.vma_list; vma != NULL; vma = vma->vm_next)
    {
        if (vma->vm_flags & VMA_EXEC)
        {
            code_start = MIN(code_start, (uint64_t)vma->vm_start);
            code_end = MAX(code_end, (uint64_t)vma->vm_end);
        }
        if ((vma->vm_flags & VMA_WRITE) && !(vma->vm_flags & VMA_EXEC))
        {
            data_start = MIN(data_start, (uint64_t)vma->vm_start);
            data_end = MAX(data_end, (uint64_t)vma->vm_end);
        }
    }

    if (code_start == invalid_addr) code_start = task->load_start;
    if (code_end == 0 && task->load_start != 0) code_end = task->load_start + task->elf_size;
    if (data_start == invalid_addr) data_start = task->brk_start;
    if (data_end == 0) data_end = task->brk_current;

    if (start_code) *start_code = code_start;
    if (end_code) *end_code = code_end;
    if (start_data) *start_data = data_start;
    if (end_data) *end_data = data_end;
}

const char *get_vma_permissions(vma_t *vma) {
    static char perms[5];

    perms[0] = (vma->vm_flags & VMA_READ) ? 'r' : '-';
    perms[1] = (vma->vm_flags & VMA_WRITE) ? 'w' : '-';
    perms[2] = (vma->vm_flags & VMA_EXEC) ? 'x' : '-';
    perms[3] = (vma->vm_flags & VMA_SHARED) ? 's' : 'p';
    perms[4] = '\0';

    return perms;
}

static bool procfs_append_map(char *&buffer, size_t &capacity, size_t &offset, const char *text, size_t size)
{
    if (size > size_t(-1) - offset - 1) return false;
    size_t required = offset + size + 1;
    if (required > capacity)
    {
        if (required > size_t(-1) - PAGE_SIZE + 1) return false;
        size_t next_capacity = (required + PAGE_SIZE - 1) & ~(size_t(PAGE_SIZE) - 1);
        char *next = static_cast<char *>(realloc(buffer, next_capacity));
        if (!next) return false;
        buffer = next;
        capacity = next_capacity;
    }
    memcpy(buffer + offset, text, size);
    offset += size;
    buffer[offset] = 0;
    return true;
}

char *proc_gen_maps_file(pcb_t task, size_t *content_len)
{
    *content_len = 0;
    size_t offset = 0, capacity = PAGE_SIZE;
    char *buffer = static_cast<char *>(malloc(capacity));
    if (!buffer) return NULL;
    buffer[0] = 0;
    // The process observation retains collection-owned storage. Concurrent
    // live exec/munmap still requires the separate VMA snapshot protocol.
    for (vma_t *vma = task->vma_manager.vma_list; vma; vma = vma->vm_next)
    {
        FdOperation descriptor;
        uint64_t inode = 0;
        if (vma->vm_fd >= 0 && !descriptor.acquire_process(task, vma->vm_fd))
        {
            vfs_child_lock();
            inode = descriptor.get()->node->inode;
            vfs_child_unlock();
        }
        char permissions[5] = {
            vma->vm_flags & VMA_READ ? 'r' : '-', vma->vm_flags & VMA_WRITE ? 'w' : '-',
            vma->vm_flags & VMA_EXEC ? 'x' : '-', vma->vm_flags & VMA_SHARED ? 's' : 'p', 0
        };
        char line[192];
        int length = snprintf(line, sizeof(line), "%012lx-%012lx %s %08lx %02x:%02x %lu",
                              vma->vm_start, vma->vm_end, permissions, (unsigned long)vma->vm_offset,
                              0, 0, (unsigned long)inode);
        bool valid = length >= 0 && size_t(length) < sizeof(line) &&
                     procfs_append_map(buffer, capacity, offset, line, size_t(length));
        const char *pathname = vma->vm_name;
        if (valid && pathname && *pathname)
            valid = procfs_append_map(buffer, capacity, offset, "               ", 15) &&
                    procfs_append_map(buffer, capacity, offset, pathname, strlen(pathname));
        if (valid) valid = procfs_append_map(buffer, capacity, offset, "\n", 1);
        if (!valid) { free(buffer); return NULL; }
    }
    *content_len = offset;
    return buffer;
}

struct ProcfsThreadStatus
{
    size_t filters;
    bool no_new_privs;
    bool has_ids;
    LinuxKernelIds ids;
    size_t visible_tid;
};

static bool procfs_thread_status(pcb_t process, const size_t *tid, ProcfsThreadStatus &snapshot)
{
    if (!process->thread_queue) return tid == NULL;
    const auto *observer = procfs_pid_observer();
    ProcfsSpinGuard guard(&process->thread_queue->lock);
    tcb_t selected = NULL;
    for (lock_node *entry = process->thread_queue->head; entry; entry = entry->next)
    {
        auto *thread = static_cast<tcb_t>(entry->data);
        if (!procfs_thread_listed(thread)) continue;
        if (tid && procfs_thread_number(thread, nullptr) != *tid) continue;
        // The initial thread is queued first, but native launch assigns its
        // TID separately from the process ID. An exec survivor may follow it.
        selected = thread;
        break;
    }
    if (!selected) return tid == NULL;
    // The TCB stays in the locked queue while these scalars are sampled. Read
    // the filter count before NNP so a newly observed filter includes its NNP.
    snapshot.filters = __atomic_load_n(&selected->linux_seccomp_filters, __ATOMIC_ACQUIRE);
    snapshot.no_new_privs = __atomic_load_n(&selected->linux_no_new_privs, __ATOMIC_ACQUIRE);
    snapshot.has_ids = linux_credential_read(selected->linux_credential, snapshot.ids);
    snapshot.visible_tid = procfs_thread_number(selected, observer);
    return true;
}

// PID-level map files refer to the Linux group leader. A retained credential
// snapshots its namespace without keeping a PCB/TCB alive in an open file.
static int procfs_acquire_map_leader(pcb_t process, LinuxCredential *&credential)
{
    if (!process->linux_abi || !process->thread_queue) return -EPERM;
    ProcfsSpinGuard guard(&process->thread_queue->lock);
    tcb_t first_live = NULL;
    for (lock_node *entry = process->thread_queue->head; entry; entry = entry->next)
    {
        auto *thread = static_cast<tcb_t>(entry->data);
        if (!procfs_thread_listed(thread)) continue;
        // Native launch creates the process group and its first TCB in
        // separate allocation steps, so the initial Linux leader can have a
        // kernel TID different from the group's PID. Forked Linux leaders do
        // use the group's PID. Prefer the exact Linux TID when present, then
        // fall back to the first live group member, which is the launch
        // leader and remains the procfs PID-level map owner after exec.
        if (!first_live) first_live = thread;
        if (procfs_thread_number(thread, nullptr) != process->pid) continue;
        LinuxCredential *candidate = thread->linux_credential;
        if (!linux_credential_user_namespace(candidate)) return -EPERM;
        if (!linux_credential_retain(candidate)) return -EOVERFLOW;
        credential = candidate;
        return 0;
    }
    if (first_live)
    {
        LinuxCredential *candidate = first_live->linux_credential;
        if (!linux_credential_user_namespace(candidate)) return -EPERM;
        if (!linux_credential_retain(candidate)) return -EOVERFLOW;
        credential = candidate;
        return 0;
    }
    return -ENOENT;
}

static char *proc_gen_status_file(pcb_t task, const size_t *tid, size_t *content_len)
{
    ProcfsThreadStatus thread = {};
    if (!procfs_thread_status(task, tid, thread))
    {
        permissions_set_file_error(ENOENT);
        return NULL;
    }
    const ProcfsPidFields pids = procfs_pid_fields(task);
    LinuxAbiIds ids;
    if (task->linux_abi)
    {
        // Capture legacy UID and GID together after releasing the thread lock.
        if (!thread.has_ids) thread.ids = linux_legacy_kernel_ids(permissions_linux_legacy_ids(*task));
        const tcb_t reader = get_current_task();
        ids = linux_credential_project_abi_ids(reader ? reader->linux_credential : nullptr, thread.ids);
    }
    else
    {
        uint32_t uid = proc_task_uid(task), gid = proc_task_gid(task);
        ids = {{uid, uid, uid, uid}, {gid, gid, gid, gid}};
    }
    uint64_t vsize = task->vma_manager.vm_total;
    if (vsize == 0 && task->brk_current > task->brk_start) vsize = task->brk_current - task->brk_start;
    char *buffer = static_cast<char *>(malloc(PAGE_SIZE));
    if (!buffer)
    {
        permissions_set_file_error(ENOMEM);
        return NULL;
    }
    int len = snprintf(buffer, PAGE_SIZE,
                      "Name:\t%s\n"
                      "Umask:\t0022\n"
                      "Pid:\t%llu\n"
                      "PPid:\t%llu\n"
                      "State:\t%s\n"
                      "Tgid:\t%llu\n"
                      "Uid:\t%u\t%u\t%u\t%u\n"
                      "Gid:\t%u\t%u\t%u\t%u\n"
                      "Threads:\t%llu\n"
                      "VmPeak:\t%llu kB\n"
                      "VmSize:\t%llu kB\n"
                      "NoNewPrivs:\t%u\n"
                      "Seccomp:\t%u\n"
                      "Seccomp_filters:\t%zu\n",
                      task->name,
                      (unsigned long long)(tid ? thread.visible_tid : size_t(pids.pid)),
                      (unsigned long long)pids.parent,
                      proc_task_state_text(task),
                      (unsigned long long)pids.pid,
                      ids.uid.real, ids.uid.effective, ids.uid.saved, ids.uid.filesystem,
                      ids.gid.real, ids.gid.effective, ids.gid.saved, ids.gid.filesystem,
                      (unsigned long long)(task->thread_queue ? task->thread_queue->size : 0),
                      (unsigned long long)(vsize / 1024),
                      (unsigned long long)(vsize / 1024),
                      thread.no_new_privs ? 1U : 0U,
                      thread.filters ? 2U : 0U,
                      thread.filters);
    if (len < 0 || static_cast<size_t>(len) >= PAGE_SIZE)
    {
        free(buffer);
        permissions_set_file_error(EOVERFLOW);
        return NULL;
    }
    *content_len = static_cast<size_t>(len);
    return buffer;
}

char *proc_gen_statm_file(pcb_t task, size_t *content_len)
{
    uint64_t vsize = task->vma_manager.vm_total;
    if (vsize == 0 && task->brk_current > task->brk_start) vsize = task->brk_current - task->brk_start;
    uint64_t size_pages = (vsize + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t resident = (task->vma_manager.vm_used + PAGE_SIZE - 1) / PAGE_SIZE;
    if (resident == 0 && size_pages != 0) resident = size_pages;
    char *buffer = (char *)malloc(128);
    int len = sprintf(buffer, "%llu %llu 0 0 0 0 0\n",
                      (unsigned long long)size_pages,
                      (unsigned long long)resident);
    *content_len = len > 0 ? (size_t)len : 0;
    return buffer;
}

char *proc_gen_stat_file(pcb_t task, size_t *content_len) {
    const ProcfsPidFields pids = procfs_pid_fields(task);
    const ProcfsStatThreads threads = procfs_stat_threads(task);
    uint64_t start_code = 0;
    uint64_t end_code = 0;
    uint64_t start_data = 0;
    uint64_t end_data = 0;
    proc_task_vma_bounds(task, &start_code, &end_code, &start_data, &end_data);

    uint64_t vsize = task->vma_manager.vm_total;
    if (vsize == 0 && task->brk_current > task->brk_start) vsize = task->brk_current - task->brk_start;
    long rss = (long)((task->vma_manager.vm_used + PAGE_SIZE - 1) / PAGE_SIZE);
    if (rss == 0 && vsize != 0) rss = (long)((vsize + PAGE_SIZE - 1) / PAGE_SIZE);

    // Do not copy raw kernel stack or context addresses to readable procfs.
    uint64_t kstkesp = 0, ksteip = 0;
    uint32_t flags = task->linux_abi ? 0x00400000u : 0;
    int exit_signal = task->status == ZOMBIE ? SIGCHLD : 0;
    const long priority = task->task_level == TASK_KERNEL_LEVEL ? 5 : 6;

    char *buffer = (char*)malloc(PAGE_SIZE * 4);
    if (!buffer) { permissions_set_file_error(ENOMEM); return NULL; }
    // The formatter consumes each counter at the width specified by the
    // format. Passing an int for a long can mix stale stack bytes into it.
    int   len    = sprintf(buffer,
                           "%d (%s) %c %d %d %d %d %d %u %lu %lu %lu %lu %lu %lu %ld %ld %ld %ld "
                                "%ld %ld %llu %lu %ld %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu "
                                "%lu %d %d %u %u %llu %lu %ld %lu %lu %lu %lu %lu %lu %lu %d\n",
                           pids.pid,                                     // pid
                           task->name, // name
                           proc_task_state(task),                        // state
                           pids.parent,                                  // ppid
                           pids.group,                                   // pgrp
                           pids.session,                                 // session
                           0,                                            // tty_nr
                           pids.pid,                                     // tpgid (legacy, no controlling tty)
                           flags,                                        // flags
                           0UL,                                          // minflt
                           0UL,                                          // cminflt
                           0UL,                                          // majflt
                           0UL,                                          // cmajflt
                           0UL,                                          // utime
                           0UL,                                          // stime
                           0L,                                           // cutime
                           0L,                                           // cstime
                           priority,                                     // priority
                           0L,                                           // nice
                           static_cast<long>(threads.count),             // num_threads
                           0L,                                           // itrealvalue
                           0ULL,                                         // starttime
                           vsize,                                        // vsize
                           rss,                                          // rss
                           0UL,                                          // rsslim
                           start_code,                                   // startcode
                           end_code,                                     // endcode
                           threads.start_stack,                          // startstack
                           kstkesp,                                      // kstkesp
                           ksteip,                                       // ksteip
                           threads.pending,                              // signal
                           threads.blocked,                              // blocked
                           threads.ignored,                              // sigignore
                           threads.caught,                               // sigcatch
                           0UL,                                          // wchan
                           0UL,                                          // nswap
                           0UL,                                          // cnswap
                           exit_signal,                                  // exit_signal
                           static_cast<int>(threads.processor),          // processor
                           0U,                                           // rt_priority
                           0U,                                           // policy
                           0ULL,                                         // delayacct_blkio_ticks
                           0UL,                                          // guest_time
                           0L,                                           // cguest_time
                           start_data,                                   // start_data
                           end_data,                                     // end_data
                           task->brk_start,                              // start_brk
                           0UL,                                          // arg_start
                           0UL,                                          // arg_end
                           0UL,                                          // env_start
                           0UL,                                          // env_end
                           task->exit_code                               // exit_code
         );

    *content_len = len;

    return buffer;
}

char *proc_gen_mounts(size_t *context_len) {
    char *mount_info =
        "dev /dev devfs rw,nosuid,relatime,mode=755,inode64 0 0\n"
        "proc /proc proc ro,nosuid,nodev,noexec,relatime 0 0\n"
        "tmpfs /tmp tmpfs rw,nosuid,size=8040232k,nr_inodes=1048576,nodev,inode64,usrquota 0 0";
    *context_len = strlen(mount_info);
    return strdup(mount_info);
}

static const char *cpu_feature_name(uint32_t bit, bool in_edx)
{
    static const char *edx_names[32] = {
        [0]="fpu", [1]="vme", [2]="de", [3]="pse", [4]="tsc", [5]="msr",
        [6]="pae", [7]="mce", [8]="cx8", [9]="apic", [11]="sep",
        [12]="mtrr", [13]="pge", [14]="mca", [15]="cmov", [16]="pat",
        [17]="pse36", [19]="clflush", [23]="mmx", [24]="fxsr",
        [25]="sse", [26]="sse2", [28]="ht", [31]="pbe"
    };
    // XCR0 enables only x87 and SSE. FXSAVE64 cannot preserve YMM state,
    // so omit AVX, AVX2, FMA and F16C even when the CPU supports them.
    static const char *ecx_names[32] = {
        [0]="pni", [1]="pclmulqdq", [9]="ssse3",
        [13]="cx16", [19]="sse4_1", [20]="sse4_2", [22]="movbe",
        [23]="popcnt", [25]="aes", [26]="xsave", [27]="osxsave",
        [30]="rdrand"
    };
    if (in_edx) {
        if (bit < 32 && edx_names[bit]) return edx_names[bit];
    } else {
        if (bit < 32 && ecx_names[bit]) return ecx_names[bit];
    }
    return NULL;
}

static void append_flags(char *buf, size_t *pos, size_t buf_size, uint32_t edx, uint32_t ecx)
{
    static const char *extra[] = {"syscall", "nx", "pdpe1gb", "rdtscp", "lm",
                                  "constant_tsc", "rep_good", "nopl", "xtopology",
                                  "cpuid", "tsc_known_freq", "hypervisor", "lahf_lm",
                                  "abm", "3dnowprefetch", "fsgsbase", "bmi1",
                                  "smep", "bmi2", "erms", "invpcid", "rdseed", "adx",
                                  "smap", "clflushopt", "sha_ni", NULL};
    for (uint32_t i = 0; i < 32; i++) {
        if (edx & (1U << i)) {
            const char *name = cpu_feature_name(i, true);
            if (name) { *pos += snprintf(buf + *pos, buf_size - *pos, "%s ", name); }
        }
    }
    for (uint32_t i = 0; i < 32; i++) {
        if (ecx & (1U << i)) {
            const char *name = cpu_feature_name(i, false);
            if (name) { *pos += snprintf(buf + *pos, buf_size - *pos, "%s ", name); }
        }
    }
    for (int i = 0; extra[i]; i++) {
        *pos += snprintf(buf + *pos, buf_size - *pos, "%s ", extra[i]);
    }
}

static uint32_t cpu_cache_size_kb(uint32_t max_basic)
{
    (void)max_basic;
    uint32_t max_ext = 0, ebx = 0, ecx = 0, edx = 0;
    asm_cpuid(0x80000000, 0, &max_ext, &ebx, &ecx, &edx);
    if (max_ext >= 0x80000006)
    {
        uint32_t eax6 = 0, ebx6 = 0, ecx6 = 0, edx6 = 0;
        asm_cpuid(0x80000006, 0, &eax6, &ebx6, &ecx6, &edx6);
        uint32_t l2_kb = (ecx6 >> 16) & 0xFFFF;
        if (l2_kb != 0) return l2_kb;
    }
    return 0;
}

static inline uint64_t proc_rdtsc()
{
    uint32_t low = 0, high = 0;
    asm volatile("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static uint64_t cpu_mhz_sample()
{
    static uint64_t cached_mhz = 0;
    if (cached_mhz != 0) return cached_mhz;

    uint64_t start_ns = nanoTime();
    if (start_ns == 0) return 0;

    uint64_t start_tsc = proc_rdtsc();
    uint64_t elapsed_ns = 0;
    do {
        elapsed_ns = nanoTime() - start_ns;
    } while (elapsed_ns < 10000000ULL);

    uint64_t elapsed_cycles = proc_rdtsc() - start_tsc;
    cached_mhz = (elapsed_cycles + elapsed_ns / 2) / elapsed_ns;
    return cached_mhz;
}

static uint64_t cpu_mhz_from_cpuid(uint32_t max_basic)
{
    if (max_basic >= 0x16)
    {
        uint32_t base_mhz = 0, max_mhz = 0, bus_mhz = 0, edx = 0;
        asm_cpuid(0x16, 0, &base_mhz, &max_mhz, &bus_mhz, &edx);
        if (base_mhz != 0) return base_mhz;
    }

    if (max_basic >= 0x15)
    {
        uint32_t denom = 0, numer = 0, crystal_hz = 0, edx = 0;
        asm_cpuid(0x15, 0, &denom, &numer, &crystal_hz, &edx);
        if (denom != 0 && numer != 0 && crystal_hz != 0)
        {
            uint64_t tsc_hz = ((uint64_t)crystal_hz * numer) / denom;
            return (tsc_hz + 500000ULL) / 1000000ULL;
        }
    }

    return 0;
}

char *proc_gen_cpuinfo(size_t *content_len)
{
    size_t ncpus = xsi ? xsi->cpu_count : 1;
    size_t buf_size = ncpus * 2048 + 256;
    char *buf = (char *)malloc(buf_size);
    if (!buf) { *content_len = 0; return NULL; }
    size_t pos = 0;

    char vendor[13];
    get_cpu_vendor(vendor);

    uint32_t eax0, ebx0, ecx0, edx0;
    asm_cpuid(0, 0, &eax0, &ebx0, &ecx0, &edx0);
    uint32_t max_basic = eax0;

    uint32_t eax1, ebx1, ecx1, edx1;
    asm_cpuid(1, 0, &eax1, &ebx1, &ecx1, &edx1);
    uint32_t family   = (eax1 >> 8) & 0xF;
    uint32_t model    = (eax1 >> 4) & 0xF;
    uint32_t stepping = eax1 & 0xF;
    if (family == 0xF) family += (eax1 >> 20) & 0xFF;
    if (family >= 0x6) model |= ((eax1 >> 16) & 0xF) << 4;

    uint32_t apic_id = (ebx1 >> 24) & 0xFF;
    uint32_t clflush_size = ((ebx1 >> 8) & 0xFF) * 8;
    uint32_t cache_size_kb = cpu_cache_size_kb(max_basic);
    uint64_t cpu_mhz = cpu_mhz_from_cpuid(max_basic);
    if (cpu_mhz == 0) cpu_mhz = cpu_mhz_sample();
    uint64_t bogomips_int = cpu_mhz * 2;

    char model_name[48];
    get_cpu_name(model_name);

    for (size_t cpu = 0; cpu < ncpus; cpu++) {
        uint32_t lapic_id = apic_id + (uint32_t)cpu;
        pos += snprintf(buf + pos, buf_size - pos,
            "processor\t: %lu\n"
            "vendor_id\t: %s\n"
            "cpu family\t: %u\n"
            "model\t\t: %u\n"
            "model name\t: %s\n"
            "stepping\t: %u\n"
            "microcode\t: 0x0\n"
            "cpu MHz\t\t: %llu.000\n"
            "cache size\t: %u KB\n"
            "physical id\t: %lu\n"
            "siblings\t: %lu\n"
            "core id\t\t: %lu\n"
            "cpu cores\t: %lu\n"
            "apicid\t\t: %u\n"
            "initial apicid\t: %u\n"
            "fpu\t\t: yes\n"
            "fpu_exception\t: yes\n"
            "cpuid level\t: %u\n"
            "wp\t\t: yes\n"
            "flags\t\t: ",
            cpu, vendor, family, model, model_name, stepping,
            cpu_mhz, cache_size_kb, cpu, ncpus, cpu, ncpus, lapic_id, lapic_id, max_basic);
        append_flags(buf, &pos, buf_size, edx1, ecx1);
        pos += snprintf(buf + pos, buf_size - pos,
            "\nbogomips\t: %llu.00\n"
            "clflush size\t: %u\n"
            "cache_alignment\t: 64\n"
            "address sizes\t: 48 bits physical, 48 bits virtual\n"
            "power management:\n\n",
            bogomips_int, clflush_size);
    }
    *content_len = pos;
    return buf;
}

static void procfs_discard_private(vfs_node_t node);

static vfs_node_t procfs_prepare_global(vfs_node_t parent, const char *name, uint16_t type,
                                       uint16_t mode, const char *kind)
{
    auto *handle = kind ? static_cast<proc_handle_t *>(calloc(1, sizeof(proc_handle_t))) : NULL;
    if (kind && !handle) return NULL;
    vfs_node_t node = vfs_node_alloc(parent, name);
    if (!node) { free(handle); return NULL; }
    node->type = type;
    node->mode = mode;
    node->owner = node->group = 0;
    node->fsid = procfs_id;
    node->inode = procfs_next_inode();
    if (kind)
    {
        handle->node = node;
        strcpy(handle->name, kind);
        node->handle = handle;
    }
    return node;
}

static void procfs_rebind_private(vfs_node_t node, vfs_node_t mount)
{
    node->root = mount;
    node->dev = mount->dev;
    for (list_t entry = node->child; entry; entry = entry->next)
        procfs_rebind_private(static_cast<vfs_node_t>(entry->data), mount);
}

errno_t procfs_mount(const char *src, vfs_node_t node)
{
    // This global singleton is initialized only by procfs_setup while the boot
    // scheduler gate is closed. sys_mount can translate strings to this token,
    // so the token alone is not authorization or an exclusivity guarantee.
    tcb_t owner = get_current_task();
    if (src != (void *)PROC_REGISTER_ID || !owner || owner != procfs_bootstrap_owner ||
        owner->tid != procfs_bootstrap_tid || scheduler_is_enabled()) return -EOPNOTSUPP;
    if (procfs_root) return -EBUSY;
    if (!node) return -EINVAL;
    vfs_node_t prepared = procfs_prepare_global(NULL, node->name, file_dir, 0555, "proc_root");
    if (!prepared) return -ENOMEM;
    bool ready = true;
    vfs_node_t self = procfs_prepare_global(prepared, "self", file_symlink, 0644, NULL);
    if (!self) ready = false;
    else
    {
        auto *handle = static_cast<procfs_self_handle_t *>(calloc(1, sizeof(procfs_self_handle_t)));
        if (!handle) ready = false;
        else
        {
            handle->self = self;
            self->handle = handle;
            self->fsid = proc_self_id;
        }
    }
    struct GlobalFile { const char *name; const char *kind; } root_files[] = {
        {"filesystems", "filesystems"}, {"cpuinfo", "cpuinfo"}, {"cmdline", "cmdline"},
        {"meminfo", "meminfo"}, {"uptime", "uptime"}, {"loadavg", "loadavg"},
        {"stat", "stat"}, {"mounts", "mounts"}, {"version", "version"},
        {"power_supply", "power_supply"},
    };
    for (const GlobalFile &file : root_files)
        if (ready && !procfs_prepare_global(prepared, file.name, file_none, 0444, file.kind)) ready = false;
    vfs_node_t sys = ready ? procfs_prepare_global(prepared, "sys", file_dir, 0555, NULL) : NULL;
    vfs_node_t kernel = sys ? procfs_prepare_global(sys, "kernel", file_dir, 0555, NULL) : NULL;
    if (!kernel) ready = false;
    GlobalFile kernel_files[] = {
        {"ostype", "sys_kernel_ostype"}, {"osrelease", "sys_kernel_osrelease"},
        {"version", "sys_kernel_version"}, {"hostname", "sys_kernel_hostname"},
    };
    for (const GlobalFile &file : kernel_files)
        if (ready && !procfs_prepare_global(kernel, file.name, file_none, 0444, file.kind)) ready = false;
    if (!ready) { procfs_discard_private(prepared); return -ENOMEM; }
    procfs_rebind_private(prepared, node);
    for (list_t entry = prepared->child; entry; entry = entry->next)
        static_cast<vfs_node_t>(entry->data)->parent = node;
    static_cast<proc_handle_t *>(prepared->handle)->node = node;
    // Before changing fsid, finalize the old mountpoint using its own backend.
    // The internal bootstrap-owner scope remains exclusive through publication.
    int error = vfs_close_cached_backend(node);
    if (error) { procfs_discard_private(prepared); return error; }
    vfs_child_lock();
    node->handle = prepared->handle;
    node->child = prepared->child;
    node->fsid = procfs_id;
    node->root = node;
    node->is_mount = true;
    node->type = file_dir;
    node->size = 0;
    node->owner = node->group = 0;
    node->mode = 0555;
    prepared->handle = NULL;
    prepared->child = NULL;
    procfs_root = node;
    vfs_child_unlock();
    vfs_free(prepared);
    return 0;
}

void procfs_open(void *parent, const char *name, vfs_node_t node)
{
    UNUSED(parent, name);
    auto *handle = static_cast<proc_handle_t *>(node->handle);
    if (handle && handle->process && (!strcmp(handle->name, "proc_fd_dir") || !strcmp(handle->name, "proc_fdinfo_dir")))
    {
        ProcfsOperation operation(handle->process);
        const bool info = !strcmp(handle->name, "proc_fdinfo_dir");
        int error = info ? procfs_self_fdinfo_access(operation.get()) : !operation.get() ? -ENOENT : 0;
        if (error) permissions_set_file_error(-error);
        else procfs_refresh_number_dir(node, operation, info ? ProcfsNumberDirectory::Info : ProcfsNumberDirectory::Links);
    }
    else if (handle && handle->process && !strcmp(handle->name, "proc_task_dir"))
    {
        ProcfsOperation operation(handle->process);
        if (operation.get()) procfs_refresh_task_dir(node, operation);
        else permissions_set_file_error(ENOENT);
    }
    else if (handle && handle->process && !strcmp(handle->name, "proc_thread_dir"))
    {
        ProcfsOperation operation(handle->process);
        if (!procfs_thread_present(operation.get(), handle->tid)) permissions_set_file_error(ENOENT);
    }
}

void procfs_close(void *current)
{
    auto *handle = static_cast<proc_handle_t *>(current);
    if (!handle) return;
    ProcfsProcessContext *process = handle->process;
    linux_pid_identity_release(handle->thread_identity);
    free(handle);
    procfs_context_release(process);
}

size_t procfs_readlink(vfs_node_t node, void *addr, size_t offset, size_t size)
{
    if (!node || !addr || !node->handle) return VFS_STATUS_FAILED;
    auto *handle = static_cast<proc_handle_t *>(node->handle);
    ProcfsOperation operation(handle->process);
    pcb_t task = operation.get();
    if (handle->process && !task)
    {
        permissions_set_file_error(ENOENT);
        return VFS_STATUS_FAILED;
    }
    if (!strcmp(handle->name, "proc_exe"))
    {
        const char *target = task && task->exe_path ? task->exe_path : "";
        return procfs_copy_content(addr, offset, size, target, strlen(target));
    }
    if (!strcmp(handle->name, "proc_fd"))
    {
        size_t number;
        if (!task || !procfs_fd_number(node->name, number)) return VFS_STATUS_FAILED;
        // Declare the FD ticket after the process ticket: release the
        // descriptor before dropping the PCB operation pin on every return.
        FdOperation descriptor;
        int error = descriptor.acquire_process(task, int(number));
        if (error) { permissions_set_file_error(-error); return VFS_STATUS_FAILED; }
        vfs_node_t target_node = descriptor.get()->node;
        char special[64];
        const char *target = NULL;
        vfs_child_lock();
        if (target_node->type & file_pipe)
        {
            snprintf(special, sizeof(special), "pipe:[%llu]", (unsigned long long)target_node->inode);
            target = special;
        }
        else if (target_node->type & file_socket)
        {
            snprintf(special, sizeof(special), "socket:[%llu]", (unsigned long long)target_node->inode);
            target = special;
        }
        vfs_child_unlock();
        char *path = target ? NULL : vfs_get_fullpath(target_node);
        if (!target) target = path;
        size_t result = target ? procfs_copy_content(addr, offset, size, target, strlen(target)) : VFS_STATUS_FAILED;
        free(path);
        return result;
    }
    return VFS_STATUS_FAILED;
}

size_t procfs_write(void *file, const void *addr, size_t offset, size_t size)
{
    UNUSED(addr, offset, size);
    auto *handle = static_cast<proc_handle_t *>(file);
    if (!handle) return VFS_STATUS_FAILED;
    ProcfsOperation operation(handle->process);
    if (handle->process && !operation.get())
    {
        permissions_set_file_error(ENOENT);
        return VFS_STATUS_FAILED;
    }
    permissions_set_file_error(EROFS);
    return VFS_STATUS_FAILED;
}

static size_t procfs_read_fdinfo(pcb_t process, vfs_node_t node, void *addr, size_t offset, size_t size)
{
    int error = procfs_self_fdinfo_access(process);
    size_t number = 0;
    if (!error && (!node || !procfs_fd_number(node->name, number))) error = -ENOENT;
    FdOperation descriptor;
    if (!error) error = descriptor.acquire_process(process, int(number));
    uint64_t position, flags;
    if (!error) error = descriptor.observe_info(position, flags);
    if (error)
    {
        permissions_set_file_error(error == -EBADF ? ENOENT : -error);
        return VFS_STATUS_FAILED;
    }

    vfs_child_lock();
    const uint64_t inode = descriptor.get()->node->inode;
    vfs_child_unlock();
    char content[112];
    const int length = snprintf(content, sizeof(content), "pos:\t%llu\nflags:\t0%llo\nino:\t%llu\n",
                                (unsigned long long)position, (unsigned long long)flags, (unsigned long long)inode);
    if (length < 0 || size_t(length) >= sizeof(content))
    {
        permissions_set_file_error(EIO);
        return VFS_STATUS_FAILED;
    }
    return procfs_copy_content(addr, offset, size, content, size_t(length));
}

size_t procfs_read(void *file, void *addr, size_t offset, size_t size) {
    proc_handle_t *handle = (proc_handle_t *)file;
    if (!handle) { return VFS_STATUS_FAILED; }
    ProcfsOperation operation(handle->process);
    pcb_t task = operation.get();
    if (handle->process && !task)
    {
        permissions_set_file_error(ENOENT);
        return VFS_STATUS_FAILED;
    }
    if (!handle->process && get_current_task()) task = get_current_task()->parent_group;

    if (!strcmp(handle->name, "filesystems")) {
        size_t fs_size = strlen(filesystems_content);
        return procfs_copy_content(addr, offset, size, filesystems_content, fs_size);
    } else if (!strcmp(handle->name, "cpuinfo")) {
        size_t len = 0;
        char *content = proc_gen_cpuinfo(&len);
        if (!content) return VFS_STATUS_FAILED;
        size_t copied = procfs_copy_content(addr, offset, size, content, len);
        free(content);
        return copied;
    } else if (!strcmp(handle->name, "cmdline")) {
        size_t len = strlen(procfs_kernel_cmdline());
        return procfs_copy_content(addr, offset, size, procfs_kernel_cmdline(), len);
    } else if (!strcmp(handle->name, "power_supply")) {
        char content[256];
        size_t length = acpi_battery_format_status(content, sizeof(content));
        return procfs_copy_content(addr, offset, size, content, length);
    } else if (!strcmp(handle->name, "meminfo")) {
        size_t len = 0;
        char *content = proc_gen_meminfo(&len);
        size_t copied = procfs_copy_content(addr, offset, size, content, len);
        free(content);
        return copied;
    } else if (!strcmp(handle->name, "uptime")) {
        size_t len = 0;
        char *content = proc_gen_uptime(&len);
        size_t copied = procfs_copy_content(addr, offset, size, content, len);
        free(content);
        return copied;
    } else if (!strcmp(handle->name, "loadavg")) {
        size_t len = 0;
        char *content = proc_gen_loadavg(&len);
        size_t copied = procfs_copy_content(addr, offset, size, content, len);
        free(content);
        return copied;
    } else if (!strcmp(handle->name, "stat")) {
        size_t len = 0;
        char *content = proc_gen_root_stat(&len);
        size_t copied = procfs_copy_content(addr, offset, size, content, len);
        free(content);
        return copied;
    } else if (!strcmp(handle->name, "version")) {
        size_t len = strlen(procfs_kernel_version());
        return procfs_copy_content(addr, offset, size, procfs_kernel_version(), len);
    } else if (!strcmp(handle->name, "sys_kernel_ostype")) {
        size_t len = strlen(procfs_kernel_ostype());
        return procfs_copy_content(addr, offset, size, procfs_kernel_ostype(), len);
    } else if (!strcmp(handle->name, "sys_kernel_osrelease")) {
        size_t len = strlen(procfs_kernel_osrelease());
        return procfs_copy_content(addr, offset, size, procfs_kernel_osrelease(), len);
    } else if (!strcmp(handle->name, "sys_kernel_version")) {
        size_t len = strlen(procfs_kernel_version());
        return procfs_copy_content(addr, offset, size, procfs_kernel_version(), len);
    } else if (!strcmp(handle->name, "sys_kernel_hostname")) {
        size_t len = strlen(procfs_kernel_hostname());
        return procfs_copy_content(addr, offset, size, procfs_kernel_hostname(), len);
    } else if (!strcmp(handle->name, "mounts")) {
        size_t len     = 0;
        char  *contect = proc_gen_mounts(&len);
        size_t copied = procfs_copy_content(addr, offset, size, contect, len);
        free(contect);
        return copied;
    } else if (!strcmp(handle->name, "proc_cmdline")) {
        return procfs_copy_task_cmdline(task, addr, offset, size);
    } else if (!strcmp(handle->name, "proc_comm")) {
        char comm[sizeof(task->name) + 2];
        int len = sprintf(comm, "%s\n", task->name);
        return procfs_copy_content(addr, offset, size, comm, len > 0 ? (size_t)len : 0);
    } else if (!strcmp(handle->name, "proc_fdinfo")) {
        return procfs_read_fdinfo(task, handle->node, addr, offset, size);
    } else if (!strcmp(handle->name, "proc_statm")) {
        size_t content_len = 0;
        char *content = proc_gen_statm_file(task, &content_len);
        size_t to_copy = procfs_copy_content(addr, offset, size, content, content_len);
        free(content);
        return to_copy;
    } else if (!strcmp(handle->name, "proc_maps")) {
        size_t content_len = 0;
        char  *content     = proc_gen_maps_file(task, &content_len);
        size_t to_copy = procfs_copy_content(addr, offset, size, content, content_len);
        free(content);
        return to_copy;
    } else if (!strcmp(handle->name, "dri_name")) {
        char name[] = "cpkernel_drm";
        int  len    = strlen(name);
        return procfs_copy_content(addr, offset, size, name, len);
    } else if (!strcmp(handle->name, "proc_stat")) {
        size_t content_len = 0;
        char  *content     = proc_gen_stat_file(task, &content_len);
        if (!content) return VFS_STATUS_FAILED;
        size_t to_copy = procfs_copy_content(addr, offset, size, content, content_len);
        free(content);
        return to_copy;
    } else if (!strcmp(handle->name, "proc_status") || !strcmp(handle->name, "proc_thread_status")) {
        const size_t *tid = !strcmp(handle->name, "proc_thread_status") ? &handle->tid : NULL;
        size_t content_len = 0;
        char  *content     = proc_gen_status_file(task, tid, &content_len);
        if (!content) return VFS_STATUS_FAILED;
        size_t to_copy = procfs_copy_content(addr, offset, size, content, content_len);
        free(content);
        return to_copy;
    } else if (!strcmp(handle->name, "proc_exe")) {
        const char *target = task && task->exe_path ? task->exe_path : "";
        return procfs_copy_content(addr, offset, size, target, strlen(target));
    }
    return VFS_STATUS_FAILED;
}

vfs_node_t procfs_dup(vfs_node_t src) {
    return src;
}

errno_t procfs_stat(void *file, vfs_node_t node) {
    if (file == NULL) return EOK;
    proc_handle_t *handle = (proc_handle_t *)file;
    if (node == procfs_root)
    {
        node->size = 0;
        return EOK;
    }
    ProcfsOperation operation(handle->process);
    pcb_t task = operation.get();
    if (handle->process && !task)
    {
        permissions_set_file_error(ENOENT);
        return -ENOENT;
    }
    if (!strcmp(handle->name, "filesystems"))
        node->size = strlen(filesystems_content);
    else if (!strcmp(handle->name, "cpuinfo")) {
        size_t content_len = 0;
        char *content = proc_gen_cpuinfo(&content_len);
        free(content);
        node->size = content_len;
    } else if (!strcmp(handle->name, "cmdline"))
        node->size = strlen(procfs_kernel_cmdline());
    else if (!strcmp(handle->name, "power_supply")) {
        char content[256];
        node->size = acpi_battery_format_status(content, sizeof(content));
    } else if (!strcmp(handle->name, "meminfo")) {
        size_t content_len = 0;
        char *content = proc_gen_meminfo(&content_len);
        free(content);
        node->size = content_len;
    } else if (!strcmp(handle->name, "uptime")) {
        size_t content_len = 0;
        char *content = proc_gen_uptime(&content_len);
        free(content);
        node->size = content_len;
    } else if (!strcmp(handle->name, "loadavg")) {
        size_t content_len = 0;
        char *content = proc_gen_loadavg(&content_len);
        free(content);
        node->size = content_len;
    } else if (!strcmp(handle->name, "stat")) {
        size_t content_len = 0;
        char *content = proc_gen_root_stat(&content_len);
        free(content);
        node->size = content_len;
    } else if (!strcmp(handle->name, "version")) {
        node->size = strlen(procfs_kernel_version());
    } else if (!strcmp(handle->name, "sys_kernel_ostype")) {
        node->size = strlen(procfs_kernel_ostype());
    } else if (!strcmp(handle->name, "sys_kernel_osrelease")) {
        node->size = strlen(procfs_kernel_osrelease());
    } else if (!strcmp(handle->name, "sys_kernel_version")) {
        node->size = strlen(procfs_kernel_version());
    } else if (!strcmp(handle->name, "sys_kernel_hostname")) {
        node->size = strlen(procfs_kernel_hostname());
    }
    else if (!strcmp(handle->name, "proc_cmdline"))
        node->size = procfs_task_cmdline_len(task);
    else if (!strcmp(handle->name, "proc_comm"))
        node->size = strlen(task->name) + 1;
    else if (!strcmp(handle->name, "proc_exe"))
        node->size = task && task->exe_path ? strlen(task->exe_path) : 0;
    else if (!strcmp(handle->name, "proc_statm")) {
        size_t content_len = 0;
        char *content = proc_gen_statm_file(task, &content_len);
        free(content);
        node->size = content_len;
    }
    else if (!strcmp(handle->name, "proc_maps")) {
        size_t content_len = 0;
        char  *content     = proc_gen_maps_file(task, &content_len);
        free(content);
        node->size = content_len;
    } else if (!strcmp(handle->name, "dri_name"))
        node->size = strlen("cpkernel_drm");
    else if (!strcmp(handle->name, "proc_fd_dir"))
    {
        procfs_refresh_fd_dir(node, operation);
        node->size = 0;
    }
    else if (!strcmp(handle->name, "proc_fdinfo_dir") || !strcmp(handle->name, "proc_fdinfo"))
    {
        int error = procfs_self_fdinfo_access(task);
        if (error) { permissions_set_file_error(-error); return error; }
        if (!strcmp(handle->name, "proc_fdinfo_dir"))
            procfs_refresh_number_dir(node, operation, ProcfsNumberDirectory::Info);
        node->size = 0;
    }
    else if (!strcmp(handle->name, "proc_fd"))
        node->size = 64;
    else if (!strcmp(handle->name, "proc_task_dir"))
    {
        procfs_refresh_task_dir(node, operation);
        node->size = 0;
    }
    else if (!strcmp(handle->name, "proc_thread_dir"))
    {
        if (!procfs_thread_present(task, handle->tid))
        {
            permissions_set_file_error(ENOENT);
            return -ENOENT;
        }
        node->size = 0;
    }
    else if (!strcmp(handle->name, "proc_stat")) {
        if (handle->process->linux_identity)
        {
            node->size = 0; // Content size depends on the observer.
            return EOK;
        }
        size_t content_len = 0;
        char  *content     = proc_gen_stat_file(task, &content_len);
        if (!content) return -permissions_file_error();
        node->size         = content_len;
        free(content);
    } else if (!strcmp(handle->name, "proc_status") || !strcmp(handle->name, "proc_thread_status")) {
        const size_t *tid = !strcmp(handle->name, "proc_thread_status") ? &handle->tid : NULL;
        if (handle->process->linux_identity)
        {
            if (tid && !procfs_thread_present(task, *tid))
            {
                permissions_set_file_error(ENOENT);
                return -ENOENT;
            }
            node->size = 0;
            return EOK;
        }
        size_t content_len = 0;
        char  *content     = proc_gen_status_file(task, tid, &content_len);
        if (!content) return -permissions_file_error();
        node->size         = content_len;
        free(content);
    } else if (!strcmp(handle->name, "mounts")) {
        size_t content_len = 0;
        char  *content     = proc_gen_mounts(&content_len);
        free(content);
        node->size = content_len;
    }
    return EOK;
}

void procfs_self_open(void *parent, const char *name, vfs_node_t node) {
    UNUSED(parent, name);
    procfs_self_handle_t *handle = (procfs_self_handle_t *)malloc(sizeof(procfs_self_handle_t));
    if (!handle) { permissions_set_file_error(ENOMEM); return; }
    handle->self                 = node;
    node->handle                 = handle;
}

void procfs_self_close(void *current) {
    procfs_self_handle_t *handle  = (procfs_self_handle_t *)current;
    if (handle != NULL && handle->self != NULL)
    {
        handle->self->handle = NULL;
        handle->self->linkto = NULL;
    }
    free(handle);
}

size_t procfs_self_read(void *fd, void *addr, size_t offset, size_t size) {
    UNUSED(fd, addr, offset, size);
    permissions_set_file_error(EISDIR);
    return VFS_STATUS_FAILED;
}

size_t procfs_self_write(void *fd, const void *addr, size_t offset, size_t size) {
    UNUSED(fd, addr, offset, size);
    permissions_set_file_error(EROFS);
    return VFS_STATUS_FAILED;
}

size_t procfs_self_readlink(vfs_node_t file, void *addr, size_t offset, size_t size) {
    const int64_t pid = procfs_self_pid();
    if (!file->handle || pid < 0)
    {
        permissions_set_file_error(ENOENT);
        return VFS_STATUS_FAILED;
    }
    char target_path[MAX_PID_NAME_LEN + 8];
    int length = snprintf(target_path, sizeof(target_path), "/proc/%lld", (long long)pid);
    return procfs_copy_content(addr, offset, size, target_path, size_t(length));
}

errno_t procfs_self_stat(void *file, vfs_node_t node) {
    UNUSED(file);
    // The common vnode cannot cache a caller-dependent length.
    node->size = 0;
    return EOK;
}

void procfs_self_free_handle(procfs_self_handle_t *handle) {
    free(handle);
}

static struct vfs_callback procfs_self_callbacks = {
    .mount    = (vfs_mount_t)udummy,
    .unmount  = (vfs_unmount_t)dummy,
    .open     = procfs_self_open,
    .close    = procfs_self_close,
    .read     = procfs_self_read,
    .write    = procfs_self_write,
    .readlink = procfs_self_readlink,
    .mkdir    = (vfs_mk_t)dummy,
    .mkfile   = (vfs_mk_t)dummy,
    .link     = (vfs_mk_t)dummy,
    .symlink  = (vfs_mk_t)dummy,
    .stat     = procfs_self_stat,
    .ioctl    = (vfs_ioctl_t)dummy,
    .dup      = (vfs_dup_t)dummy,
    .poll     = (vfs_poll_t)dummy,
    .map      = (vfs_mapfile_t)dummy,
    .resize   = (vfs_resize_t)dummy,
    .del      = (vfs_del_t)dummy,
    .rename   = (vfs_rename_t)dummy,
};

static struct vfs_callback procfs_callbacks = {
    .mount    = procfs_mount,
    .unmount  = (vfs_unmount_t)dummy,
    .open     = procfs_open,
    .close    = procfs_close,
    .read     = procfs_read,
    .write    = procfs_write,
    .readlink = procfs_readlink,
    .mkdir    = (vfs_mk_t)dummy,
    .mkfile   = (vfs_mk_t)dummy,
    .link     = (vfs_mk_t)dummy,
    .symlink  = (vfs_mk_t)dummy,
    .stat     = procfs_stat,
    .ioctl    = (vfs_ioctl_t)dummy,
    .dup      = procfs_dup,
    .poll     = (vfs_poll_t)dummy,
    .map      = (vfs_mapfile_t)dummy,
    .resize   = (vfs_resize_t)dummy,
    .del      = (vfs_del_t)dummy,
    .rename   = (vfs_rename_t)dummy,
};

void procfs_setup()
{
    if (procfs_root || !get_current_task() || scheduler_is_enabled()) return;
    procfs_id = vfs_regist("procfs", &procfs_callbacks, PROC_REGISTER_ID, 0x9fa0);
    vfs_set_name_lookup(procfs_id, procfs_lookup_name);
    vfs_set_caller_view(procfs_id, procfs_caller_view);
    proc_self_id = vfs_regist("proc_self", &procfs_self_callbacks, PROC_REGISTER_ID, 0x0);
    if (procfs_id == VFS_STATUS_FAILED || proc_self_id == VFS_STATUS_FAILED)
    {
        write_serial_fmt("procfs register error\n");
        return;
    }
    vfs_set_unmount_quiescence(procfs_id, true);
    // Generic VFS mutations stay disabled, including for map endpoints,
    // whose writes are handled by their syscall open descriptions.
    vfs_set_readonly(procfs_id, true);
    vfs_set_readonly(proc_self_id, true);
    vfs_mkdir("/proc");
    vfs_node_t node = vfs_open("/proc");
    if (!node) { write_serial_fmt("procfs mountpoint unavailable\n"); return; }
    procfs_bootstrap_owner = get_current_task();
    procfs_bootstrap_tid = procfs_bootstrap_owner->tid;
    int error = procfs_mount((const char *)PROC_REGISTER_ID, node);
    procfs_bootstrap_owner = NULL;
    procfs_bootstrap_tid = 0;
    vfs_close(node);
    if (error) write_serial_fmt("procfs bootstrap mount failed (%d)\n", error);
}

// All process-cache publication happens in ordinary task context. The legacy
// creation hook intentionally does no VFS work while the creator spin lock and
// per-CPU scheduler gate are held; the published process list is authoritative.
void procfs_on_new_task(pcb_t task)
{
    UNUSED(task);
}

static vfs_node_t procfs_private_process_node(vfs_node_t parent, const char *name, uint16_t type,
                                             uint16_t mode, ProcfsProcessContext *process,
                                             uint32_t uid, uint32_t gid, const char *kind)
{
    auto *handle = static_cast<proc_handle_t *>(calloc(1, sizeof(proc_handle_t)));
    if (!handle || !procfs_context_retain(process)) { free(handle); return NULL; }
    vfs_node_t node = vfs_node_alloc(parent, name);
    if (!node)
    {
        procfs_context_release(process);
        free(handle);
        return NULL;
    }
    node->type = type;
    node->mode = mode;
    node->owner = uid;
    node->group = gid;
    node->inode = procfs_next_inode();
    node->fsid = procfs_id;
    node->root = procfs_root->root;
    node->dev = procfs_root->dev;
    handle->node = node;
    handle->process = process;
    strcpy(handle->name, kind);
    node->handle = handle;
    return node;
}

static void procfs_discard_private(vfs_node_t node)
{
    if (!node) return;
    // Unlike a generic directory reference close, the checked disposer closes
    // directory backend handles too. All nodes here are unpublished/refquiet
    // and procfs close cannot fail or issue storage I/O.
    int error = vfs_try_free_detached(node);
    if (error) write_serial_fmt("procfs: retaining failed private cache disposal (%d)\n", error);
}

static vfs_node_t procfs_ensure_process(ProcfsOperation &operation)
{
    ProcfsProcessContext *process = operation.context();
    pcb_t task = operation.get();
    if (!process || !task || !procfs_root) return NULL;
    uint32_t uid = proc_task_uid(task), gid = proc_task_gid(task);
    {
        ProcfsSpinGuard guard(&process_context_lock);
        if (process->retired) return NULL;
        if (process->node)
        {
            // The immutable PID namespace has a fixed set of direct children.
            // FD entries refresh their ownership separately, one name at a
            // time, so an unbounded FD list is never walked under this lock.
            vfs_child_lock();
            process->node->owner = uid;
            process->node->group = gid;
            for (list_t entry = process->node->child; entry; entry = entry->next)
            {
                auto *node = static_cast<vfs_node_t>(entry->data);
                if (!vfs_node_retiring_locked(node))
                {
                    node->owner = uid;
                    node->group = gid;
                }
            }
            vfs_child_unlock();
            return process->node;
        }
        vfs_child_lock();
        vfs_node_t mount = procfs_root->root;
        bool needs_pin = mount && mount != rootdir && mount->is_mount && !process->mount_pin;
        bool busy = vfs_node_retiring_locked(procfs_root) || (needs_pin && mount->refcount == uint32_t(-1));
        if (!busy && needs_pin) { ++mount->refcount; process->mount_pin = mount; }
        vfs_child_unlock();
        if (busy) return NULL;
    }
    char name[MAX_PID_NAME_LEN];
    snprintf(name, sizeof(name), "%llu", (unsigned long long)process->pid);
    vfs_node_t root = procfs_private_process_node(NULL, name, file_dir, 0555, process, uid, gid, "proc_pid_dir");
    if (!root) return NULL;
    struct TaskFile { const char *name; const char *kind; uint16_t type; uint16_t mode; } files[] = {
        {"cmdline", "proc_cmdline", file_none, 0444},
        {"comm", "proc_comm", file_none, 0444},
        {"exe", "proc_exe", file_symlink, 0777},
        {"maps", "proc_maps", file_none, 0400},
        {"stat", "proc_stat", file_none, 0444},
        {"statm", "proc_statm", file_none, 0444},
        {"status", "proc_status", file_none, 0444},
        {"fd", "proc_fd_dir", file_dir, 0555},
        {"fdinfo", "proc_fdinfo_dir", file_dir, 0500},
        {"task", "proc_task_dir", file_dir, 0555},
        // The same PID directory can survive unshare(). Opening a map for
        // writing still requires the live leader's noninitial namespace.
        {"uid_map", "proc_uid_map", file_none, 0200},
        {"gid_map", "proc_gid_map", file_none, 0200},
        {"setgroups", "proc_setgroups", file_none, 0200},
    };
    for (const TaskFile &file : files)
        if (!procfs_private_process_node(root, file.name, file.type, file.mode, process, uid, gid, file.kind))
        {
            procfs_discard_private(root);
            return NULL;
        }
    // Procfs advertises the supported clone scopes. These nodes are presence
    // metadata: they do not hand out joinable namespace handles.
    vfs_node_t namespaces = procfs_private_process_node(root, "ns", file_dir, 0555, process, uid, gid, "proc_ns");
    if (!namespaces)
    {
        procfs_discard_private(root);
        return NULL;
    }
    constexpr const char *supported_namespaces[] = {"user", "pid", "net"};
    for (const char *name : supported_namespaces)
        if (!procfs_private_process_node(namespaces, name, file_none, 0000, process, uid, gid, "proc_ns_presence"))
        {
            procfs_discard_private(root);
            return NULL;
        }
    list_t entry = list_alloc(root);
    if (!entry) { procfs_discard_private(root); return NULL; }
    vfs_node_t result = NULL;
    bool published = false;
    {
        ProcfsSpinGuard guard(&process_context_lock);
        vfs_child_lock();
        if (!process->retired && !vfs_node_retiring_locked(procfs_root))
        {
            result = process->node;
            bool duplicate = false;
            for (list_t child = procfs_root->child; child; child = child->next)
            {
                auto *node = static_cast<vfs_node_t>(child->data);
                if (node && node->name && !strcmp(node->name, name)) { duplicate = true; break; }
            }
            if (!result && !duplicate)
            {
                root->parent = procfs_root;
                entry->next = procfs_root->child;
                if (entry->next) entry->next->prev = entry;
                procfs_root->child = entry;
                process->node = root;
                __atomic_store_n(&task->procfs_node, root, __ATOMIC_RELEASE);
                result = root;
                published = true;
            }
        }
        vfs_child_unlock();
    }
    if (!published) { free(entry); procfs_discard_private(root); }
    return result;
}

static int procfs_process_numbers(size_t *numbers, size_t capacity, size_t &count)
{
    count = 0;
    if (!pcb_group_queue || !get_current_task() || !scheduler_is_enabled()) return 0;
    const auto *observer = procfs_pid_observer();
    ProcfsSpinGuard guard(&pcb_group_queue->lock);
    for (lock_node *entry = pcb_group_queue->head; entry; entry = entry->next)
    {
        auto *task = static_cast<pcb_t>(entry->data);
        if (!procfs_process_listed(task) || (observer && !linux_process_pid(task, observer))) continue;
        if (numbers && count < capacity) numbers[count] = task->pid;
        ++count;
    }
    return numbers && count > capacity ? -EAGAIN : 0;
}

static void procfs_sort_numbers(size_t *numbers, size_t count)
{
    auto sift = [&](size_t root, size_t end)
    {
        while (root < end / 2)
        {
            size_t child = root * 2 + 1;
            if (child + 1 < end && numbers[child] < numbers[child + 1]) ++child;
            if (numbers[root] >= numbers[child]) break;
            size_t value = numbers[root]; numbers[root] = numbers[child]; numbers[child] = value;
            root = child;
        }
    };
    for (size_t i = count / 2; i; --i) sift(i - 1, count);
    for (size_t end = count; end > 1; --end)
    {
        size_t value = numbers[0]; numbers[0] = numbers[end - 1]; numbers[end - 1] = value;
        sift(0, end - 1);
    }
}

static bool procfs_fd_number(const char *name, size_t &number)
{
    if (!name || !*name) return false;
    number = 0;
    for (const char *p = name; *p; ++p)
    {
        if (*p < '0' || *p > '9' || number > (0x7fffffffU - size_t(*p - '0')) / 10) return false;
        number = number * 10 + size_t(*p - '0');
    }
    return true;
}

class ProcfsNumberSnapshot
{
public:
    ProcfsNumberSnapshot() = default;
    ProcfsNumberSnapshot(const ProcfsNumberSnapshot &) = delete;
    ProcfsNumberSnapshot &operator=(const ProcfsNumberSnapshot &) = delete;
    ~ProcfsNumberSnapshot() { free(numbers_); }

    int acquire(pcb_t task, ProcfsNumberDirectory kind)
    {
        auto read_numbers = [&](size_t *values, size_t limit, size_t &found)
        {
            if (kind == ProcfsNumberDirectory::Processes) return procfs_process_numbers(values, limit, found);
            return kind == ProcfsNumberDirectory::Threads ? procfs_thread_numbers(task, values, limit, found) :
                                                           fd_snapshot_numbers(task, values, limit, found);
        };
        for (unsigned attempt = 0; attempt < 4; ++attempt)
        {
            size_t capacity = 0, count = 0;
            int error = read_numbers(NULL, 0, capacity);
            if (error) return error;
            if (capacity > size_t(-1) / sizeof(size_t)) return -EOVERFLOW;
            auto *values = capacity ? static_cast<size_t *>(malloc(capacity * sizeof(size_t))) : NULL;
            if (capacity && !values) return -ENOMEM;
            error = read_numbers(values, capacity, count);
            if (!error && count <= capacity)
            {
                procfs_sort_numbers(values, count);
                numbers_ = values;
                count_ = count;
                return 0;
            }
            free(values);
            if (error && error != -ENOSPC && error != -EAGAIN) return error;
        }
        return -EAGAIN;
    }

    size_t count() const { return count_; }
    size_t operator[](size_t index) const { return numbers_[index]; }

    bool contains(size_t number) const
    {
        size_t first = 0, last = count_;
        while (first < last)
        {
            size_t middle = first + (last - first) / 2;
            if (numbers_[middle] == number) return true;
            if (numbers_[middle] < number) first = middle + 1;
            else last = middle;
        }
        return false;
    }

private:
    size_t *numbers_ = NULL;
    size_t count_ = 0;
};

static void procfs_publish_processes(const ProcfsNumberSnapshot &numbers)
{
    for (size_t index = 0; index < numbers.count(); ++index)
    {
        ProcfsOperation operation;
        if (operation.acquire(numbers[index], true)) procfs_ensure_process(operation);
    }
}

void procfs_update_task_list()
{
    if (!procfs_root) return;
    ProcfsNumberSnapshot live;
    if (!live.acquire(nullptr, ProcfsNumberDirectory::Processes)) procfs_publish_processes(live);
}

int procfs_numeric_directory_snapshot(vfs_node_t directory, ProcfsDirectoryEntry **entries, size_t *count)
{
    *entries = NULL;
    *count = 0;
    if (!directory || directory->fsid != procfs_id) return 0;
    const bool root = directory == procfs_root;
    auto *handle = static_cast<proc_handle_t *>(directory->handle);
    if (!root && !handle) return 0;
    const bool threads = !root && !strcmp(handle->name, "proc_task_dir");
    const bool info = !root && !strcmp(handle->name, "proc_fdinfo_dir");
    if (!root && !threads && !info && strcmp(handle->name, "proc_fd_dir")) return 0;
    ProcfsOperation operation(root ? nullptr : handle->process);
    if (!root && !operation.get()) return -ENOENT;
    if (info)
    {
        int error = procfs_self_fdinfo_access(operation.get());
        if (error) return error;
    }
    // An open vnode can outlive its FD or TID. The live table determines
    // membership; the directory cache only supplies the entry metadata.
    ProcfsNumberSnapshot live;
    const auto kind = root ? ProcfsNumberDirectory::Processes :
                     threads ? ProcfsNumberDirectory::Threads :
                     info ? ProcfsNumberDirectory::Info : ProcfsNumberDirectory::Links;
    int error = live.acquire(operation.get(), kind);
    if (error) return error;
    if (root) procfs_publish_processes(live);

    for (unsigned attempt = 0; attempt < 4; ++attempt)
    {
        size_t capacity = 0;
        vfs_child_lock();
        for (list_t item = directory->child; item; item = item->next) ++capacity;
        vfs_child_unlock();
        if (capacity > size_t(-1) / sizeof(ProcfsDirectoryEntry)) return -ENOMEM;
        auto *snapshot = capacity ? static_cast<ProcfsDirectoryEntry *>(
                                        malloc(capacity * sizeof(ProcfsDirectoryEntry))) : NULL;
        if (capacity && !snapshot) return -ENOMEM;
        size_t captured = 0;
        bool grew = false;
        // Static root entries retain their order independently of the
        // insertion/removal of numeric entries.
        uint64_t static_cookie = 3;
        constexpr uint64_t root_pid_cookie = uint64_t(1) << 32;
        vfs_child_lock();
        for (list_t item = directory->child; item; item = item->next)
        {
            auto *node = static_cast<vfs_node_t>(item->data);
            if (!node || vfs_node_retiring_locked(node)) continue;
            size_t number = 0;
            const auto *child = node->fsid == procfs_id ? static_cast<const proc_handle_t *>(node->handle) : nullptr;
            bool numeric;
            if (root)
            {
                numeric = child && child->process;
                if (numeric) number = child->process->pid;
            }
            else if (threads)
            {
                if (!child || !child->process) continue;
                numeric = true;
                number = child->tid;
            }
            else numeric = procfs_fd_number(node->name, number);
            if ((numeric && !live.contains(number)) || (!root && !numeric)) continue;
            uint32_t view_number = 0;
            if (numeric && (root || threads) && procfs_caller_view(node, &view_number)) continue;
            if (captured == capacity) { grew = true; break; }
            ProcfsDirectoryEntry &entry = snapshot[captured++];
            entry = {};
            entry.inode = node->inode;
            // Reserve positions 0/1 for conventional dot entries. Numeric
            // ordering remains stable when earlier descriptors disappear.
            entry.cookie = root ? (numeric ? root_pid_cookie + (view_number ? view_number : number) : static_cookie++) :
                                  uint64_t(view_number ? view_number : number) + 3;
            entry.type = root ? (node->type & file_dir ? DT_DIR : node->type & file_symlink ? DT_LNK : DT_REG) :
                                (threads ? DT_DIR : info ? DT_REG : DT_LNK);
            if (view_number) snprintf(entry.name, sizeof(entry.name), "%u", view_number);
            else strncpy(entry.name, node->name, sizeof(entry.name) - 1);
        }
        vfs_child_unlock();
        if (grew) { free(snapshot); continue; }

        // Heap-sort value copies outside the VFS lock. Directory insertion
        // order and concurrent cache pruning must not define stream offsets.
        auto sift = [&](size_t root, size_t end)
        {
            while (root < end / 2)
            {
                size_t child = root * 2 + 1;
                if (child + 1 < end && snapshot[child].cookie < snapshot[child + 1].cookie) ++child;
                if (snapshot[root].cookie >= snapshot[child].cookie) break;
                ProcfsDirectoryEntry value = snapshot[root];
                snapshot[root] = snapshot[child];
                snapshot[child] = value;
                root = child;
            }
        };
        for (size_t i = captured / 2; i; --i) sift(i - 1, captured);
        for (size_t end = captured; end > 1; --end)
        {
            ProcfsDirectoryEntry value = snapshot[0];
            snapshot[0] = snapshot[end - 1];
            snapshot[end - 1] = value;
            sift(0, end - 1);
        }
        *entries = snapshot;
        *count = captured;
        return 1;
    }
    return -EAGAIN;
}

static int procfs_thread_numbers(pcb_t process, size_t *numbers, size_t capacity, size_t &count)
{
    count = 0;
    if (!process || !process->thread_queue) return 0;
    ProcfsSpinGuard guard(&process->thread_queue->lock);
    for (lock_node *entry = process->thread_queue->head; entry; entry = entry->next)
    {
        auto *thread = static_cast<tcb_t>(entry->data);
        if (!procfs_thread_listed(thread)) continue;
        if (numbers && count < capacity) numbers[count] = procfs_thread_number(thread, nullptr);
        ++count;
    }
    return numbers && count > capacity ? -EAGAIN : 0;
}

static bool procfs_find_thread(pcb_t process, size_t tid, const LinuxPidNamespace *observer, size_t *initial,
                              LinuxPidIdentity **identity = nullptr)
{
    if (!process || !process->thread_queue || (observer && !tid)) return false;
    ProcfsSpinGuard guard(&process->thread_queue->lock);
    for (lock_node *entry = process->thread_queue->head; entry; entry = entry->next)
    {
        auto *thread = static_cast<tcb_t>(entry->data);
        if (!procfs_thread_listed(thread) || procfs_thread_number(thread, observer) != tid) continue;
        if (initial) *initial = procfs_thread_number(thread, nullptr);
        if (identity)
        {
            auto *id = thread->linux_tid_identity ? thread->linux_tid_identity : process->linux_pid_identity;
            if (!linux_pid_identity_retain(id)) return false;
            *identity = id;
        }
        return true;
    }
    return false;
}

static bool procfs_thread_present(pcb_t process, size_t tid)
{
    return procfs_find_thread(process, tid, nullptr, nullptr);
}

static int procfs_lookup_name(vfs_node_t directory, const char *name, char *canonical, size_t capacity)
{
    if (!directory || !name || !canonical) return -EINVAL;
    auto *handle = static_cast<proc_handle_t *>(directory->handle);
    size_t number = 0;
    if (directory == procfs_root && name[0] >= '0' && name[0] <= '9')
    {
        if (!procfs_fd_number(name, number) || (name[0] == '0' && name[1])) return -ENOENT;
        ProcfsOperation operation;
        if (!operation.acquire(number)) return -ENOENT;
        if (!procfs_ensure_process(operation)) return -ENOENT;
        const int length = snprintf(canonical, capacity, "%llu", (unsigned long long)operation.context()->pid);
        return length < 0 || size_t(length) >= capacity ? -ENAMETOOLONG : 0;
    }
    if (handle && handle->process)
    {
        if (int error = procfs_caller_view(directory, nullptr)) return error;
    }
    if (handle && !strcmp(handle->name, "proc_task_dir"))
    {
        ProcfsOperation operation(handle->process);
        size_t initial;
        if (!procfs_fd_number(name, number) || (name[0] == '0' && name[1]) ||
            !procfs_find_thread(operation.get(), number, procfs_pid_observer(), &initial)) return -ENOENT;
        const int length = snprintf(canonical, capacity, "%zu", initial);
        return length < 0 || size_t(length) >= capacity ? -ENAMETOOLONG : 0;
    }
    else if (handle && !strcmp(handle->name, "proc_thread_dir"))
    {
        ProcfsOperation operation(handle->process);
        if (!procfs_thread_present(operation.get(), handle->tid)) return -ENOENT;
    }
    else if (handle && ((!strcmp(handle->name, "proc_pid_dir") && !strcmp(name, "fdinfo")) ||
                        !strcmp(handle->name, "proc_fdinfo_dir")))
    {
        ProcfsOperation operation(handle->process);
        int error = procfs_self_fdinfo_access(operation.get());
        if (error) return error;
        if (!strcmp(handle->name, "proc_fdinfo_dir"))
        {
            if (!procfs_fd_number(name, number)) return -ENOENT;
            FdOperation descriptor;
            error = descriptor.acquire_process(operation.get(), int(number));
            if (error) return error == -EBADF ? -ENOENT : error;
        }
    }
    size_t bytes = strlen(name) + 1;
    if (bytes > capacity) return -ENAMETOOLONG;
    memcpy(canonical, name, bytes);
    return 0;
}

int procfs_acquire_fd_link(vfs_node_t node, FdOperation &descriptor)
{
    if (!node || node->fsid != procfs_id || !node->handle) return 0;
    auto *handle = static_cast<proc_handle_t *>(node->handle);
    if (strcmp(handle->name, "proc_fd")) return 0;
    if (!vfs_check_access(node, NULL, IME_FILE_STAT)) return -vfs_last_error();
    ProcfsOperation operation(handle->process);
    size_t number = 0;
    if (!operation.get() || !procfs_fd_number(node->name, number)) return -ENOENT;
    // readlink's pipe/socket labels and deleted paths are display text. Stat
    // follows the live descriptor instead, without opening/closing its backend
    // or retaining the target PCB after the acquisition has finished.
    int error = descriptor.acquire_process(operation.get(), int(number));
    return error == -EBADF ? -ENOENT : error ? error : 1;
}

bool procfs_is_mount_root(vfs_node_t node)
{
    return node && node == procfs_root && node->fsid == procfs_id;
}

int procfs_retain_self_directory(vfs_node_t base, ProcfsSelfDirectory kind, vfs_node_t &node)
{
    node = nullptr;
    if (!procfs_is_mount_root(base)) return 0;
    tcb_t caller = get_current_task();
    if (!caller || !caller->parent_group) return -ENOENT;
    ProcfsOperation operation;
    const int64_t pid = procfs_self_pid();
    if (pid < 0 || !operation.acquire(pid) || operation.get() != caller->parent_group) return -ENOENT;
    vfs_node_t self = procfs_ensure_process(operation);
    if (!self) return -ENOENT;

    const char *leaf = kind == ProcfsSelfDirectory::Descriptors ? "fd" :
                       kind == ProcfsSelfDirectory::DescriptorInfo ? "fdinfo" : "task";
    // Resolve a fixed child of the pinned live process, without invoking the
    // general magic-link resolver or rebuilding an absolute pathname.
    node = vfs_open_scoped(self, self, leaf, false);
    return node ? 1 : -vfs_last_error();
}

static ProcfsProcessContext *procfs_descriptor_directory_context(vfs_node_t node)
{
    if (!node || procfs_id <= 0 || node->fsid != procfs_id || !node->handle) return nullptr;
    auto *handle = static_cast<const proc_handle_t *>(node->handle);
    return handle->node == node && !strcmp(handle->name, "proc_fd_dir") ? handle->process : nullptr;
}

bool procfs_is_self_descriptor_directory(vfs_node_t node)
{
    ProcfsOperation operation(procfs_descriptor_directory_context(node));
    return procfs_self_fdinfo_access(operation.get()) == 0;
}

int procfs_acquire_self_descriptor(vfs_node_t base, const char *name, FdOperation &descriptor)
{
    ProcfsProcessContext *context = procfs_descriptor_directory_context(base);
    size_t number;
    if (!context || !procfs_fd_number(name, number)) return 0;
    ProcfsOperation operation(context);
    int error = procfs_self_fdinfo_access(operation.get());
    if (error) return error;
    error = descriptor.acquire_process(operation.get(), int(number));
    return error == -EBADF ? -ENOENT : error ? error : 1;
}

bool procfs_file_has_dynamic_size(vfs_node_t node)
{
    if (!node || procfs_id <= 0 || node->fsid != procfs_id || !node->handle) return false;
    auto *handle = static_cast<const proc_handle_t *>(node->handle);
    if (!handle->process || handle->node != node) return false;
    if (!strcmp(handle->name, "proc_fdinfo")) return true;

    // These files carry a read position even when the metadata cannot give
    // a length. The callback projects the IDs using the current observer.
    return handle->process->linux_identity &&
           (!strcmp(handle->name, "proc_stat") || !strcmp(handle->name, "proc_status") ||
            !strcmp(handle->name, "proc_thread_status"));
}

bool procfs_is_linux_id_map_node(vfs_node_t node, LinuxIdMapFileKind &kind)
{
    if (!node || procfs_id <= 0 || node->fsid != procfs_id || !node->handle) return false;
    auto *handle = static_cast<const proc_handle_t *>(node->handle);
    if (!handle->process || handle->node != node) return false;
    if (!strcmp(handle->name, "proc_uid_map")) kind = LinuxIdMapFileKind::UidMap;
    else if (!strcmp(handle->name, "proc_gid_map")) kind = LinuxIdMapFileKind::GidMap;
    else if (!strcmp(handle->name, "proc_setgroups")) kind = LinuxIdMapFileKind::Setgroups;
    else return false;
    return true;
}

int procfs_acquire_linux_id_map_target(vfs_node_t node, LinuxIdMapFileKind &kind, LinuxCredential *&credential)
{
    credential = NULL;
    if (!procfs_is_linux_id_map_node(node, kind)) return 0;
    auto *handle = static_cast<const proc_handle_t *>(node->handle);
    ProcfsOperation operation(handle->process);
    if (!operation.get()) return -ENOENT;
    int error = procfs_acquire_map_leader(operation.get(), credential);
    return error ? error : 1;
}

int procfs_stat_link_count(vfs_node_t node, uint64_t *links)
{
    if (!node || node->fsid != procfs_id || !node->handle || !links) return 0;
    auto *handle = static_cast<proc_handle_t *>(node->handle);
    bool tasks = !strcmp(handle->name, "proc_task_dir");
    if (!tasks && strcmp(handle->name, "proc_thread_dir")) return 0;
    ProcfsOperation operation(handle->process);
    if (!operation.get()) return -ENOENT;
    size_t count = 0;
    if (tasks) procfs_thread_numbers(operation.get(), NULL, 0, count);
    else if (!procfs_thread_present(operation.get(), handle->tid)) return -ENOENT;
    *links = uint64_t(count) + 2;
    return 0;
}

static void procfs_refresh_number_dir(vfs_node_t directory, ProcfsOperation &operation, ProcfsNumberDirectory kind)
{
    pcb_t task = operation.get();
    ProcfsProcessContext *process = operation.context();
    if (!directory || !task || !process) return;
    const bool threads = kind == ProcfsNumberDirectory::Threads;
    const bool info = kind == ProcfsNumberDirectory::Info;
    ProcfsNumberSnapshot numbers;
    if (numbers.acquire(task, kind)) return;
    uint32_t uid = directory->owner, gid = directory->group;
    for (size_t i = 0; i < numbers.count(); ++i)
    {
        char name[24];
        snprintf(name, sizeof(name), "%zu", numbers[i]);
        bool found = false;
        vfs_child_lock();
        for (list_t entry = directory->child; entry; entry = entry->next)
        {
            auto *node = static_cast<vfs_node_t>(entry->data);
            if (node && node->name && !strcmp(node->name, name))
            {
                if (!vfs_node_retiring_locked(node))
                {
                    node->owner = uid;
                    node->group = gid;
                }
                found = true;
                break;
            }
        }
        vfs_child_unlock();
        if (found) continue;
        vfs_node_t node = procfs_private_process_node(NULL, name, threads ? file_dir : info ? file_none : file_symlink,
            threads ? 0555 : 0400, process, uid, gid, threads ? "proc_thread_dir" : info ? "proc_fdinfo" : "proc_fd");
        if (!node) break;
        if (threads)
        {
            auto *thread_handle = static_cast<proc_handle_t *>(node->handle);
            if (!procfs_find_thread(task, numbers[i], nullptr, nullptr, &thread_handle->thread_identity))
            {
                procfs_discard_private(node);
                continue;
            }
            thread_handle->tid = numbers[i];
            vfs_node_t status = procfs_private_process_node(node, "status", file_none, 0444, process, uid, gid,
                                                           "proc_thread_status");
            if (!status) { procfs_discard_private(node); break; }
            static_cast<proc_handle_t *>(status->handle)->tid = numbers[i];
        }
        list_t link = list_alloc(node);
        if (!link) { procfs_discard_private(node); break; }
        bool published = false;
        {
            ProcfsSpinGuard guard(&process_context_lock);
            vfs_child_lock();
            bool duplicate = false;
            for (list_t entry = directory->child; entry; entry = entry->next)
            {
                auto *child = static_cast<vfs_node_t>(entry->data);
                if (child && child->name && !strcmp(child->name, name)) { duplicate = true; break; }
            }
            if (!process->retired && !duplicate && !vfs_node_retiring_locked(directory))
            {
                node->parent = directory;
                link->next = directory->child;
                if (link->next) link->next->prev = link;
                directory->child = link;
                published = true;
            }
            vfs_child_unlock();
        }
        if (!published) { free(link); procfs_discard_private(node); }
    }
    size_t child_count = 0;
    vfs_child_lock();
    for (list_t entry = directory->child; entry; entry = entry->next) ++child_count;
    vfs_child_unlock();
    if (child_count > size_t(-1) / sizeof(vfs_node_t)) return;
    auto *obsolete = static_cast<vfs_node_t *>(malloc(child_count * sizeof(vfs_node_t)));
    if (child_count && !obsolete) return;
    size_t obsolete_count = 0;
    vfs_child_lock();
    for (list_t entry = directory->child; entry && obsolete_count < child_count; entry = entry->next)
    {
        auto *node = static_cast<vfs_node_t>(entry->data);
        size_t number;
        if (node && procfs_fd_number(node->name, number) && !numbers.contains(number) &&
            !vfs_node_retiring_locked(node) && node->refcount != uint32_t(-1))
        {
            ++node->refcount;
            obsolete[obsolete_count++] = node;
        }
    }
    vfs_child_unlock();
    // Eviction is opportunistic. EBUSY from an open vnode must not fail
    // directory enumeration, which filters against a fresh number snapshot.
    const int previous_error = permissions_file_error();
    for (size_t i = 0; i < obsolete_count; ++i)
        if (vfs_prune_child(directory, obsolete[i], 1)) vfs_close(obsolete[i]);
    permissions_set_file_error(previous_error);
    free(obsolete);
}

static void procfs_refresh_fd_dir(vfs_node_t directory, ProcfsOperation &operation)
{
    procfs_refresh_number_dir(directory, operation, ProcfsNumberDirectory::Links);
}

static void procfs_refresh_task_dir(vfs_node_t directory, ProcfsOperation &operation)
{
    procfs_refresh_number_dir(directory, operation, ProcfsNumberDirectory::Threads);
}

static bool procfs_owner_quiescent(tcb_t task)
{
    return task && (task->status == DEATH || task->status == OUT) && !scheduler_task_referenced(task);
}

static bool procfs_reap_operation(tcb_t owner, bool all)
{
    ProcfsOperationRecord *record = NULL;
    ProcfsProcessContext *release = NULL;
    {
        ProcfsSpinGuard guard(&process_context_lock);
        ProcfsOperationRecord **entry = &process_operations;
        while (*entry)
        {
            if ((all || (*entry)->owner == owner) && procfs_owner_quiescent((*entry)->owner))
            {
                record = *entry;
                *entry = record->next;
                ProcfsProcessContext *process = record->process;
                --process->active;
                if (!--process->references) release = process;
                break;
            }
            entry = &(*entry)->next;
        }
    }
    if (record) free(record);
    if (release) procfs_destroy_context(release);
    return record != NULL;
}

bool procfs_operation_thread_exit(tcb_t task)
{
    // The caller still owns the TCB; acquire/reap scans retain their owner
    // pointers under this same lock until every record has been unlinked.
    {
        ProcfsSpinGuard guard(&process_context_lock);
        if (!procfs_owner_quiescent(task)) return false;
    }
    while (procfs_reap_operation(task, false)) {}
    return true;
}

void procfs_reap_retired()
{
    if (!get_current_task() || !scheduler_is_enabled()) return;
    // FD removal finishes its owner/PCB-dependent registry work first. Once
    // extracted, finish_handle only closes its retained vnode and frees memory.
    fd_reap_abandoned_operations();
    while (procfs_reap_operation(NULL, true)) {}
    ProcfsProcessContext *process = NULL;
    {
        ProcfsSpinGuard guard(&process_context_lock);
        for (ProcfsProcessContext *entry = retired_contexts; entry; entry = entry->next)
            if (!entry->collecting && !entry->active)
            {
                entry->collecting = true;
                process = entry;
                break;
            }
    }
    if (!process) return;
    int error = process->node ? vfs_try_free_detached(process->node) : 0;
    {
        ProcfsSpinGuard guard(&process_context_lock);
        ProcfsProcessContext **link = &retired_contexts;
        while (*link && *link != process) link = &(*link)->next;
        if (*link)
        {
            *link = process->next;
            if (error)
            {
                // Rotate a busy tree so one held descriptor cannot starve
                // reclamation of every subsequently retired process cache.
                ProcfsProcessContext **tail = &retired_contexts;
                while (*tail) tail = &(*tail)->next;
                *tail = process;
                process->next = NULL;
                process->collecting = false;
            }
        }
    }
    if (!error) procfs_context_release(process); // Retired-queue hold.
}

void procfs_on_exit_task(pcb_t task)
{
    if (!task) return;
    ProcfsProcessContext *process = NULL;
    list_t detached = NULL;
    {
        ProcfsSpinGuard guard(&process_context_lock);
        ProcfsProcessContext **link = &process_contexts;
        while (*link && (*link)->identity != task) link = &(*link)->next;
        if (*link)
        {
            process = *link;
            *link = process->next;
            __atomic_store_n(&process->retired, true, __ATOMIC_RELEASE);
            process->task = NULL;
            // The transferred registry/queue hold remains exclusive to this
            // exit waiter until all live operations finish. No extra counter
            // increment (and therefore no overflow) is needed for the waiter.
            process->collecting = true;
            vfs_child_lock();
            if (process->node && procfs_root)
            {
                list_t entry = procfs_root->child;
                while (entry && entry->data != process->node) entry = entry->next;
                if (entry)
                {
                    if (entry->prev) entry->prev->next = entry->next;
                    else procfs_root->child = entry->next;
                    if (entry->next) entry->next->prev = entry->prev;
                    detached = entry;
                }
            }
            vfs_child_unlock();
            process->next = retired_contexts;
            retired_contexts = process; // Transfer published-registry hold.
        }
        __atomic_store_n(&task->procfs_node, static_cast<vfs_node_t>(NULL), __ATOMIC_RELEASE);
    }
    free(detached);
    if (!process) return;
    for (;;)
    {
        // A killed callback runs no C++ destructor. Reap its heap ticket only
        // after current/selected/previous-stack references prove quiescence.
        fd_reap_abandoned_operations();
        while (procfs_reap_operation(NULL, true)) {}
        bool active;
        {
            ProcfsSpinGuard guard(&process_context_lock);
            active = process->active != 0;
        }
        if (!active) break;
        scheduler_yield();
    }
    {
        ProcfsSpinGuard guard(&process_context_lock);
        process->collecting = false;
    }
    procfs_reap_retired();
}
