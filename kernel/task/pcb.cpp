#include <net/xnet_provider.h>
#include <net/linux_net_scope.h>
#include <screen_capture.h>
#include <user/permissions.h>
#include <user/process_launch.h>
#include <user/environment.h>
#include <user/linux_credentials.h>
#include <user/linux_trace.h>
#include <input_method.h>
#include "task/pcb.h"
#include <task/exit_status.h>
#include <task/fs_context.h>
#include <task/linux_task_identity.h>
#include "cpu/fsgsbase.h"
#include "cpu/regio.h"
#include "krlibc.h"
#include "mm/alloc/alloc.h"
#include "mm/heap.h"
#include "mm/page.h"
#include "proto.hpp"
#include <dlinker.h>
#include <cpu/longm.h>
#include <elf.h>
#include <rng.h>
#include <task/futex.h>
#include <task/vfork.h>
#include <syscall/native_launch_constraints.h>
#include <syscall/seccomp.h>
#include <errno.h>
#include <fs/vfs/vfs.h>
#include <fs/ext4/ext4.h>
#include <fs/ntfs/ntfs.h>
#include <fs/iso9660/iso9660.h>
#include <fs/fatfs/fatfs.h>
#if defined(XJ380)
#include <graphics/window/window.h>
#endif
#include <mm/lazyalloc.h>
#include <mm/uaccess.h>
#include <openxj380/syscall.h>
#include <pctable/gdt.h>
#include <procfs.h>
#include <syscall/syscall.h>
#include <syscall/fd_lifetime.h>
#include <syscall/file_io_scope.h>
#include <block_access.h>
#include <installer/jobs.h>
#include <task/ipc.h>
#include <task/process_preparation.h>
#include <task/termination.h>
#include <smp/smp.h>

// Product audio resources are revoked at successful image publication.
extern "C" void OpenXJ380Audio_ReleaseProcess(void *) __attribute__((weak));

#define SA_RPL3 3

#define SA_RPL_MASK      0xFFFC
#define SA_TI_MASK       0xFFFB
#define GET_SEL(cs, rpl) ((cs & SA_RPL_MASK & SA_TI_MASK) | (rpl))

#define PUSH_STACK(stack, value) *(--stack) = value
size_t now_tid = 0;
static constexpr size_t EXECVE_PATH_MAX         = 4096;
static constexpr size_t EXECVE_STRING_MAX       = PAGE_SIZE * 32;
static constexpr size_t EXECVE_VECTOR_MAX       = 128;
static constexpr size_t EXECVE_TOTAL_STRING_MAX = 2 * 1024 * 1024;
lock_queue   *pcb_group_queue = NULL;
pcb_t         kernel_group    = NULL;

uint64_t task_user_fs_selector(tcb_t task)
{
    if (task != NULL && task->parent_group != NULL && task->parent_group->linux_abi && task->fs_base != 0)
        return 0;
    return task != NULL ? task->fs : 0;
}

// Process leaders and workers reserve from the same global number space.
static size_t alloc_tid()
{
    return __atomic_fetch_add(&now_tid, 1, __ATOMIC_SEQ_CST);
}

static size_t alloc_pid()
{
    return alloc_tid();
}

extern UserInfo *current_user;

extern UserInfo root_user;

extern bool no_interrupt;
spin_t create_thread_lock = SPIN_INIT;
// pcb.cpp
#include "task/scheduler.h"

extern spin_t scheduler_lock;
extern void message_thread(uint64_t arg);
extern uint64_t message_ask(uint64_t msg_type_p, uint64_t hdatap, uint64_t ldatap, uint64_t funcp, uint64_t taskp);
static void close_exec_file_descriptors(pcb_t process);
static void close_process_file_table(pcb_t pcb);
static void free_owned_pointer_queue(lock_queue *queue);
static bool fd_table_unref(pcb_t pcb);

static tcb_t alloc_zeroed_tcb(void)
{
    static_assert(offsetof(struct thread_control_block, syscall_stack) == 0xc88,
                  "Update kernel/intr/handler.S THREAD_SYSCALL_STACK when changing TCB layout");
    static_assert(offsetof(struct thread_control_block, syscall_user_rsp) == 0xc90,
                  "Update kernel/intr/handler.S THREAD_SYSCALL_USER_RSP when changing TCB layout");

    const size_t alloc_size = (sizeof(struct thread_control_block) + 63ULL) & ~63ULL;
    tcb_t        task = (tcb_t)aligned_alloc(64, alloc_size);
    if (task != NULL)
    {
        memset(task, 0, sizeof(struct thread_control_block));
        task->message_pipe_read_fd  = -1;
        task->message_pipe_write_fd = -1;
    }
    return task;
}

uint16_t dock_ct_sheet;
static constexpr uint64_t MESSAGE_THREAD_STACK_HEADROOM = PAGE_SIZE;

static bool ensure_message_entry_stub(page_directory_t *pagedir)
{
    if (pagedir == NULL) return false;

    constexpr uint64_t stub_page = XJ380_PRIVATE_MESSAGE_REVERT_ADDRESS;
    const size_t message_thread_size = (size_t)((uintptr_t)message_ask - (uintptr_t)message_thread);
    if (message_thread_size == 0 || message_thread_size > (PAGE_SIZE - XPSR_OFFEST)) return false;

    if (translate_address(pagedir, stub_page) == 0)
    {
        page_map_range_to_random(pagedir, stub_page, PAGE_SIZE, PTE_PRESENT | PTE_WRITEABLE | PTE_USER);
    }

    return copy_to_user_pagedir(pagedir, (void *)(stub_page + XPSR_OFFEST),
                                (const void *)message_thread, message_thread_size);
}

static void restore_runtime_state(uint64_t scheduler_depth, bool was_interrupt_enabled)
{
    close_interrupt;
    scheduler_restore_depth(scheduler_depth);
    if (was_interrupt_enabled && !no_interrupt) open_interrupt;
    else close_interrupt;
}

static bool append_cmdline_char(char *cmdline, size_t cmdline_size, char **cursor, char ch)
{
    if (cmdline == NULL || cursor == NULL || *cursor == NULL) return false;

    size_t used = (size_t)(*cursor - cmdline);
    if (used + 1 >= cmdline_size) return false;

    **cursor = ch;
    (*cursor)++;
    **cursor = '\0';
    return true;
}

static bool append_cmdline_arg(char *cmdline, size_t cmdline_size, char **cursor, const char *arg)
{
    if (cmdline == NULL || cursor == NULL || *cursor == NULL || arg == NULL) return false;

    bool quote = arg[0] == '\0';
    for (const char *p = arg; *p != '\0'; p++)
    {
        if (*p == ' ' || *p == '\'' || *p == '"' || *p == '\\')
        {
            quote = true;
            break;
        }
    }

    if (quote && !append_cmdline_char(cmdline, cmdline_size, cursor, '"')) return false;
    for (const char *p = arg; *p != '\0'; p++)
    {
        if (quote && (*p == '"' || *p == '\\') &&
            !append_cmdline_char(cmdline, cmdline_size, cursor, '\\'))
        {
            return false;
        }
        if (!append_cmdline_char(cmdline, cmdline_size, cursor, *p)) return false;
    }
    if (quote && !append_cmdline_char(cmdline, cmdline_size, cursor, '"')) return false;
    if (!append_cmdline_char(cmdline, cmdline_size, cursor, ' ')) return false;
    return true;
}

static void invalidate_process_message_pipes(pcb_t process)
{
    if (process == NULL || process->thread_queue == NULL) return;

    spin_lock(&process->thread_queue->lock);
    queue_foreach(process->thread_queue, node)
    {
        tcb_t thread = (tcb_t)node->data;
        if (thread == NULL) continue;
        thread->message_pipe_read_fd  = -1;
        thread->message_pipe_write_fd = -1;
    }
    spin_unlock(&process->thread_queue->lock);
}

// These value-only operations retain the process-list lifetime gate throughout
// lookup and publication. No PCB pointer escapes, and no allocation/VFS occurs.
static bool process_inherit_identity(pcb_t child, pcb_t parent)
{
    spin_lock(&pcb_group_queue->lock);
    child->process_group_id = parent != kernel_group ? parent->process_group_id : child->pid;
    child->session_id = parent != kernel_group ? parent->session_id : child->pid;
    child->identity_exec_committed = false;
    auto *group = parent != kernel_group ? parent->linux_group_identity : child->linux_pid_identity;
    auto *session = parent != kernel_group ? parent->linux_session_identity : child->linux_pid_identity;
    bool ok = linux_pid_identity_retain(group);
    if (ok)
    {
        child->linux_group_identity = group;
        ok = linux_pid_identity_retain(session);
        if (ok) child->linux_session_identity = session;
    }
    spin_unlock(&pcb_group_queue->lock);
    return ok; // Any acquired reference is already owned by the private PCB.
}

static void process_release_linux_pids(pcb_t process)
{
    linux_pid_identity_release(process->linux_group_identity);
    linux_pid_identity_release(process->linux_session_identity);
    linux_pid_identity_release(process->linux_pid_identity);
}

int32_t linux_process_parent_pid(pcb_t process, const LinuxPidNamespace *observer)
{
    if (!process) return 0;
    // Reparenting uses the list lock, and initial-namespace callers can use
    // the cached numeric value without dereferencing a retiring PCB.
    if (!observer) return linux_pid_identity_project(nullptr, nullptr, __atomic_load_n(&process->ppid, __ATOMIC_ACQUIRE));
    spin_lock(&pcb_group_queue->lock);
    int32_t result = linux_process_pid(process->parent_task, observer);
    spin_unlock(&pcb_group_queue->lock);
    return result;
}

size_t linux_find_global_process_group(const LinuxPidNamespace *observer, int32_t group)
{
    if (group <= 0) return 0;
    if (!observer) return static_cast<size_t>(group);
    size_t result = 0;
    spin_lock(&pcb_group_queue->lock);
    queue_foreach(pcb_group_queue, node)
    {
        auto *member = static_cast<pcb_t>(node->data);
        if (member && member->status != DEATH && member->status != OUT &&
            linux_process_group(member, observer) == group)
        {
            result = member->process_group_id;
            break;
        }
    }
    spin_unlock(&pcb_group_queue->lock);
    return result;
}

static pcb_t process_identity_target_locked(int pid, const LinuxPidNamespace *observer)
{
    if (pid <= 0) return NULL;
    queue_foreach(pcb_group_queue, node)
    {
        pcb_t process = static_cast<pcb_t>(node->data);
        if (process && linux_process_pid(process, observer) == pid && process->status != DEATH && process->status != OUT)
            return process;
    }
    return NULL;
}

int process_query_identity(int pid, bool session)
{
    pcb_t caller = get_current_task()->parent_group;
    auto *observer = linux_process_scope(caller);
    spin_lock(&pcb_group_queue->lock);
    pcb_t process = pid == 0 ? caller : process_identity_target_locked(pid, observer);
    int result = process ? (session ? linux_process_session(process, observer) : linux_process_group(process, observer))
                         : -ESRCH;
    spin_unlock(&pcb_group_queue->lock);
    return result;
}

int process_set_group(int pid, int pgid)
{
    pcb_t caller = get_current_task()->parent_group;
    auto *observer = linux_process_scope(caller);
    if (pgid < 0) return -EINVAL;
    int result = -ESRCH;
    LinuxPidIdentity *old_group = nullptr;
    spin_lock(&pcb_group_queue->lock);
    pcb_t process = pid == 0 ? caller : process_identity_target_locked(pid, observer);
    if (process && (process == caller || process->parent_task == caller))
    {
        if (process->session_id != caller->session_id) result = -EPERM;
        else if (process != caller && __atomic_load_n(&process->identity_exec_committed, __ATOMIC_ACQUIRE))
            result = -EACCES;
        else if (process->session_id == process->pid) result = -EPERM;
        else
        {
            size_t global_group = process->pid;
            LinuxPidIdentity *group = process->linux_pid_identity;
            bool allowed = pgid == 0 || pgid == linux_process_pid(process, observer);
            if (!allowed)
            {
                queue_foreach(pcb_group_queue, node)
                {
                    pcb_t member = static_cast<pcb_t>(node->data);
                    if (!member || member->status == DEATH || member->status == OUT ||
                        member->session_id != process->session_id || linux_process_group(member, observer) != pgid)
                        continue;
                    global_group = member->process_group_id;
                    group = member->linux_group_identity;
                    allowed = true;
                    break;
                }
            }
            result = !allowed ? -EPERM : !linux_pid_identity_retain(group) ? -EOVERFLOW : 0;
            if (result == 0)
            {
                old_group = process->linux_group_identity;
                process->linux_group_identity = group;
                __atomic_store_n(&process->process_group_id, global_group, __ATOMIC_RELEASE);
            }
        }
    }
    spin_unlock(&pcb_group_queue->lock);
    linux_pid_identity_release(old_group);
    return result;
}

int process_new_session()
{
    pcb_t caller = get_current_task()->parent_group;
    int result = linux_process_pid(caller, linux_process_scope(caller));
    LinuxPidIdentity *old_group = nullptr, *old_session = nullptr, *unused = nullptr;
    spin_lock(&pcb_group_queue->lock);
    queue_foreach(pcb_group_queue, node)
    {
        pcb_t member = static_cast<pcb_t>(node->data);
        if (member && member->process_group_id == caller->pid && member->status != DEATH && member->status != OUT)
        {
            result = -EPERM;
            break;
        }
    }
    if (result >= 0)
    {
        auto *leader = caller->linux_pid_identity;
        if (!linux_pid_identity_retain(leader)) result = -EOVERFLOW;
        else if (!linux_pid_identity_retain(leader))
        {
            unused = leader;
            result = -EOVERFLOW;
        }
        else
        {
            old_group = caller->linux_group_identity;
            old_session = caller->linux_session_identity;
            caller->linux_group_identity = caller->linux_session_identity = leader;
            __atomic_store_n(&caller->process_group_id, caller->pid, __ATOMIC_RELEASE);
            __atomic_store_n(&caller->session_id, caller->pid, __ATOMIC_RELEASE);
        }
    }
    spin_unlock(&pcb_group_queue->lock);
    linux_pid_identity_release(old_group);
    linux_pid_identity_release(old_session);
    linux_pid_identity_release(unused);
    return result;
}

pcb_t found_pcb(int pid)
{
    if (pcb_group_queue == NULL) return NULL;
    pcb_t ret = NULL;
    spin_lock(&pcb_group_queue->lock);
    queue_foreach(pcb_group_queue, node)
    {
        pcb_t pcb = (pcb_t)node->data;
        if (pcb->pid == pid)
        {
            ret = pcb;
            break;
        }
    }
    spin_unlock(&pcb_group_queue->lock);
    return ret;
}

pcb_t found_process_by_exe_path(const char *exe_path)
{
    if (pcb_group_queue == NULL || exe_path == NULL || exe_path[0] == '\0') return NULL;

    pcb_t ret = NULL;
    spin_lock(&pcb_group_queue->lock);
    queue_foreach(pcb_group_queue, node)
    {
        pcb_t pcb = (pcb_t)node->data;
        if (pcb == NULL || pcb->exe_path == NULL) continue;
        if (pcb->status == DEATH || pcb->status == OUT || pcb->status == ZOMBIE) continue;
        if (strcmp(pcb->exe_path, exe_path) == 0)
        {
            ret = pcb;
            break;
        }
    }
    spin_unlock(&pcb_group_queue->lock);
    return ret;
}

tcb_t found_thread(pcb_t pcb, int tid)
{
    if (pcb == NULL || pcb->thread_queue == NULL) return NULL;
    tcb_t ret = NULL;
    spin_lock(&pcb->thread_queue->lock);
    queue_foreach(pcb->thread_queue, node)
    {
        tcb_t thread = (tcb_t)node->data;
        if (thread != NULL && thread->tid == tid)
        {
            ret = thread;
            break;
        }
    }
    spin_unlock(&pcb->thread_queue->lock);
    return ret;
}

static bool process_list_contains_locked(pcb_t process)
{
    for (lock_node *entry = pcb_group_queue->head; entry; entry = entry->next)
        if (entry->data == process) return true;
    return false;
}

static bool notify_parent_exit(pcb_t child, int exit_code)
{
    // Parent collection changes parent_task under the process-list lock. Both
    // allocations precede that lock; publication transfers ownership at unlock.
    auto *message = static_cast<ipc_message_t>(malloc(sizeof(struct ipc_message)));
    auto *node = message ? static_cast<lock_node *>(malloc(sizeof(lock_node))) : NULL;
    if (message && node)
    {
        memset(message, 0, sizeof(*message));
        message->type = IPC_MSG_TYPE_EPID;
        for (unsigned i = 0; i < 4; ++i) message->data[i] = uint8_t(uint32_t(exit_code) >> (i * 8));
        node->data = message;
        node->next = NULL;
    }
    bool published = false;
    spin_lock(&pcb_group_queue->lock);
    if (process_list_contains_locked(child))
    {
        pcb_t parent = child->parent_task;
        lock_queue *queue = parent ? parent->ipc_queue : NULL;
        if (queue && message && node)
        {
            spin_lock(&queue->lock);
            if (queue->next_index != size_t(-1))
            {
                message->pid = int(child->pid);
                node->index = queue->next_index++;
                node->prev = queue->tail;
                if (queue->tail) queue->tail->next = node;
                else queue->head = node;
                queue->tail = node;
                if (!queue->rr_cursor) queue->rr_cursor = queue->head;
                ++queue->size;
                published = true;
            }
            spin_unlock(&queue->lock);
        }
        // Linux event loops reap children from a SIGCHLD handler. The child
        // is already a zombie; pin the current parent through this bounded,
        // allocation-free signal/wake publication. IPC allocation failure
        // must not suppress the Linux notification.
        if (parent && parent->linux_abi) signal_send_process(parent, SIGCHLD);
    }
    spin_unlock(&pcb_group_queue->lock);
    // A receiver may already have freed both objects after publication.
    if (!published) { free(node); free(message); }
    return published;
}

static void linux_ptrace_process_exit(pcb_t process)
{
    if (!process || !pcb_group_queue) return;

    bool reschedule = false;
    spin_lock(&pcb_group_queue->lock);
    process->linux_ptrace_wait_pid = 0;
    process->linux_ptrace_wait_status = 0;
    __atomic_store_n(&process->linux_ptrace_wait_pending, 0, __ATOMIC_RELEASE);

    const uint64_t tracer_pid = process->linux_ptrace_tracer_pid;
    if (tracer_pid) process->linux_ptrace_tracer_pid = 0;
    queue_foreach(pcb_group_queue, node)
    {
        pcb_t candidate = static_cast<pcb_t>(node->data);
        if (!candidate) continue;
        if (candidate->linux_ptrace_tracer_pid == process->pid)
        {
            candidate->linux_ptrace_tracer_pid = 0;
            if (candidate->status == FUTEX)
                __atomic_store_n(&candidate->status, static_cast<TaskStatus>(candidate->linux_ptrace_saved_status),
                                 __ATOMIC_RELEASE);
            candidate->linux_ptrace_saved_status = 0;
            reschedule = true;
        }
        if (tracer_pid && candidate->pid == tracer_pid)
        {
            const int32_t target_pid = linux_process_pid(process, linux_process_scope(candidate));
            if (candidate->linux_ptrace_wait_pid == target_pid)
            {
                candidate->linux_ptrace_wait_pid = 0;
                candidate->linux_ptrace_wait_status = 0;
                __atomic_store_n(&candidate->linux_ptrace_wait_pending, 0, __ATOMIC_RELEASE);
            }
        }
    }
    spin_unlock(&pcb_group_queue->lock);

    if (reschedule)
        for (unsigned cpu = 0; cpu < get_cpu_num(); ++cpu) scheduler_request_reschedule(cpu);
}

void kill_proc(pcb_t pcb, int exit_code, bool is_zombie)
{
    if (pcb == NULL) return;
    if (pcb->pid == kernel_group->pid)
    {
        write_serial_fmt("Cannot kill System process.");
        return;
    }

    const bool has_pid_scope = linux_process_scope(pcb) != nullptr;
    linux_pid_namespace_close(linux_process_init_scope(pcb));
    if (!process_request_termination(pcb, exit_code, is_zombie)) return;
    linux_ptrace_process_exit(pcb);

    if (is_zombie)
    {
        // Exit may run with interrupts or scheduling disabled. The reaper
        // drains descriptors only after every exiting thread leaves all CPUs.
        __atomic_store_n(&pcb->status, ZOMBIE, __ATOMIC_RELEASE);
        if (!notify_parent_exit(pcb, pcb->linux_abi ? process_native_exit_code(exit_code) : exit_code))
        {
            write_serial_fmt("task: cannot notify parent of process %s exit.\n", pcb->name);
        }
    }
    else
    {
        pcb->status = DEATH;
        // Namespace shutdown waits for each member's descriptor drain. Do
        // not withdraw a namespaced PCB through the immediate collector.
        if (!has_pid_scope) kill_proc0(pcb);
    }
}

bool kill_proc_deferred(pcb_t pcb, int exit_code)
{
    if (!pcb || !kernel_group || !pcb_group_queue) return false;
    // A raw lookup may race withdrawal. Establish list membership before any
    // PCB dereference, and retain this lock until every terminal write is done.
    spin_lock(&pcb_group_queue->lock);
    if (!process_list_contains_locked(pcb) || pcb == kernel_group)
    {
        spin_unlock(&pcb_group_queue->lock);
        return false;
    }
    if (pcb->parent_task != kernel_group)
    {
        lock_queue *siblings = pcb->parent_task ? pcb->parent_task->child_pcb : NULL;
        lock_queue *adopted = kernel_group->child_pcb;
        if (!siblings || !adopted)
        {
            spin_unlock(&pcb_group_queue->lock);
            return false;
        }
        spin_lock(&siblings->lock);
        spin_lock(&adopted->lock);
        lock_node *entry = siblings->head;
        while (entry && entry->data != pcb) entry = entry->next;
        if (!entry)
        {
            spin_unlock(&adopted->lock);
            spin_unlock(&siblings->lock);
            spin_unlock(&pcb_group_queue->lock);
            return false;
        }
        size_t index = 0;
        for (;;)
        {
            bool used = false;
            for (lock_node *other = adopted->head; other; other = other->next)
                if (other->index == index) { used = true; break; }
            if (!used) break;
            ++index;
        }
        if (entry->prev) entry->prev->next = entry->next;
        else siblings->head = entry->next;
        if (entry->next) entry->next->prev = entry->prev;
        else siblings->tail = entry->prev;
        if (siblings->rr_cursor == entry) siblings->rr_cursor = entry->next ? entry->next : siblings->head;
        if (siblings->size) --siblings->size;
        entry->index = index;
        entry->prev = adopted->tail;
        entry->next = NULL;
        if (adopted->tail) adopted->tail->next = entry;
        else adopted->head = entry;
        adopted->tail = entry;
        if (!adopted->rr_cursor) adopted->rr_cursor = entry;
        ++adopted->size;
        if (index >= adopted->next_index) adopted->next_index = index + 1;
        pcb->parent_task = kernel_group;
        __atomic_store_n(&pcb->ppid, kernel_group->pid, __ATOMIC_RELEASE);
        pcb->child_index = index;
        spin_unlock(&adopted->lock);
        spin_unlock(&siblings->lock);
    }

    linux_pid_namespace_close(linux_process_init_scope(pcb));
    process_request_termination(pcb, exit_code, false);
    spin_unlock(&pcb_group_queue->lock);
    // Reaper collection may free pcb immediately after the unlock.
    return true;
}

void free_envp(char **envp)
{
    if (!envp) return;
    for (size_t i = 0; envp[i] != NULL; i++)
    {
        free(envp[i]);
    }
    free(envp);
}

static char **copy_kernel_string_vector_owned(char **argv, size_t argc)
{
    if (argv == NULL || argc == 0) return NULL;
    char **copy = (char **)calloc(argc + 1, sizeof(char *));
    if (copy == NULL) return NULL;
    for (size_t i = 0; i < argc; i++)
    {
        if (argv[i] == NULL)
        {
            free_envp(copy);
            return NULL;
        }
        copy[i] = strdup(argv[i]);
        if (copy[i] == NULL)
        {
            free_envp(copy);
            return NULL;
        }
    }
    copy[argc] = NULL;
    return copy;
}

// Private pins stabilize PCB/page-directory lifetime and stack reservations
// while preparation runs with IRQs and scheduling available.
struct ProcessPreparation
{
    pcb_t process;
    page_directory_t *directory;
    tcb_t owner;
    uint64_t owner_tid;
    ProcessPreparation *next;
    size_t depth;
    bool construction, cleaning;
    tcb_t draft;
    lock_node *group_node, *schedule_node;
    char *cwd;
    char **arguments;
    vfs_node_t opened_cwd;
};
static spin_t preparation_lock = SPIN_INIT;
static ProcessPreparation *process_preparations;
static void cleanup_thread_draft(ProcessPreparation *pin);

static bool process_has_preparation(pcb_t process)
{
    bool found = false;
    spin_lock(&preparation_lock);
    for (ProcessPreparation *pin = process_preparations; pin; pin = pin->next)
        if (pin->process == process) { found = true; break; }
    spin_unlock(&preparation_lock);
    return found;
}

static void preparation_link(ProcessPreparation *pin, pcb_t process, bool construction)
{
    *pin = {};
    pin->process = process;
    pin->directory = process->pagedir;
    pin->owner = get_current_task();
    pin->owner_tid = pin->owner ? pin->owner->tid : 0;
    pin->depth = 1;
    pin->construction = construction;
    spin_lock(&preparation_lock);
    pin->next = process_preparations;
    process_preparations = pin;
    spin_unlock(&preparation_lock);
}

ProcessPreparation *process_preparation_acquire(pcb_t process)
{
    if (!process || !pcb_group_queue || scheduler_disable_depth()) return NULL;
    auto *candidate = static_cast<ProcessPreparation *>(calloc(1, sizeof(ProcessPreparation)));
    if (!candidate) return NULL;
    tcb_t owner = get_current_task();
    for (;;)
    {
        ProcessPreparation *result = NULL;
        bool valid = false, busy = false;
        // Fork uses create-thread -> process-list order. Collection never
        // takes create_thread_lock; keep that established order here.
        spin_lock(&create_thread_lock);
        spin_lock(&pcb_group_queue->lock);
        valid = process_list_contains_locked(process) && process->pagedir && process->thread_queue &&
                process->status != DEATH && process->status != OUT && process->status != ZOMBIE &&
                !process_termination_requested(process) &&
                __atomic_load_n(&process->fd_cleanup_state, __ATOMIC_ACQUIRE) == 0 && owner &&
                owner->status != DEATH && owner->status != OUT &&
                !__atomic_load_n(&owner->kernel_exit_pending, __ATOMIC_ACQUIRE);
        if (valid)
        {
            spin_lock(&preparation_lock);
            // A collector may have claimed state 4 since the list check.
            // Its final lifetime query takes this same metadata lock.
            valid = __atomic_load_n(&process->fd_cleanup_state, __ATOMIC_ACQUIRE) == 0 &&
                    process->status != DEATH && process->status != OUT && process->status != ZOMBIE &&
                    !process_termination_requested(process);
            for (ProcessPreparation *pin = valid ? process_preparations : NULL; pin; pin = pin->next)
            {
                if (pin->process != process) continue;
                busy = true;
                if (!pin->cleaning && pin->owner == owner && pin->owner_tid == owner->tid)
                { ++pin->depth; result = pin; }
                break;
            }
            if (valid && !busy)
            {
                candidate->process = process;
                candidate->directory = process->pagedir;
                candidate->owner = owner;
                candidate->owner_tid = owner->tid;
                candidate->depth = 1;
                candidate->next = process_preparations;
                process_preparations = candidate;
                result = candidate;
                candidate = NULL;
            }
            spin_unlock(&preparation_lock);
        }
        spin_unlock(&pcb_group_queue->lock);
        spin_unlock(&create_thread_lock);
        if (result || !valid) { free(candidate); return result; }
        scheduler_yield();
    }
}

void process_preparation_release(ProcessPreparation *pin)
{
    if (!pin) return;
    bool remove = false;
    spin_lock(&preparation_lock);
    if (--pin->depth == 0)
    {
        ProcessPreparation **link = &process_preparations;
        while (*link && *link != pin) link = &(*link)->next;
        if (*link) { *link = pin->next; remove = true; }
    }
    spin_unlock(&preparation_lock);
    if (remove) free(pin);
}

static void abandon_process_preparations(tcb_t owner)
{
    for (;;)
    {
        ProcessPreparation *abandoned = NULL;
        spin_lock(&preparation_lock);
        for (ProcessPreparation *pin = process_preparations; pin; pin = pin->next)
        {
            tcb_t task = pin->owner;
            if (pin->cleaning || !task || (owner && task != owner)) continue;
            if ((task->status == DEATH || task->status == OUT) && task->tid == pin->owner_tid &&
                !scheduler_task_referenced(task))
            {
                pin->cleaning = true;
                pin->owner = NULL;
                pin->depth = 1;
                abandoned = pin;
                break;
            }
        }
        spin_unlock(&preparation_lock);
        if (!abandoned) return;
        cleanup_thread_draft(abandoned);
        if (abandoned->construction) kill_proc_deferred(abandoned->process, -EINTR);
        process_preparation_release(abandoned);
    }
}

static bool process_current_on_cpu(pcb_t process)
{
    return process_has_kernel_operations(process) ||
           process_has_preparation(process) || scheduler_process_referenced(process);
}

static bool wait_owner_quiescent(tcb_t owner)
{
    return owner && (owner->status == DEATH || owner->status == OUT) && !scheduler_task_referenced(owner);
}

static void release_wait_claims(tcb_t owner, bool only_quiescent)
{
    spin_lock(&pcb_group_queue->lock);
    for (lock_node *entry = pcb_group_queue->head; entry; entry = entry->next)
    {
        pcb_t child = static_cast<pcb_t>(entry->data);
        tcb_t waiter = child ? __atomic_load_n(&child->wait_owner, __ATOMIC_ACQUIRE) : NULL;
        if (!waiter || (owner && waiter != owner) || (only_quiescent && !wait_owner_quiescent(waiter))) continue;
        lock_queue *children = child->parent_task ? child->parent_task->child_pcb : NULL;
        if (children) spin_lock(&children->lock);
        __atomic_store_n(&child->wait_owner, (tcb_t)NULL, __ATOMIC_RELEASE);
        if (child->status == WAIT) __atomic_store_n(&child->status, ZOMBIE, __ATOMIC_RELEASE);
        if (children) spin_unlock(&children->lock);
    }
    spin_unlock(&pcb_group_queue->lock);
}

void process_release_wait_claims(tcb_t owner) { release_wait_claims(owner, false); }
void process_reap_wait_claims() { release_wait_claims(NULL, true); }

static void collect_quiesced_process(pcb_t pcb);
static void adopt_process_children_locked(pcb_t process);

static void abandon_quiesced_block_access(pcb_t process)
{
    // The caller's collection/drain pin keeps this withdrawn or terminal
    // process and its thread queue alive. Do not use the reaper's own TCB as
    // the dead I/O owner, and never revoke a still selected/current stack.
    if (!process || !process->thread_queue) return;
    for (lock_node *entry = process->thread_queue->head; entry; entry = entry->next)
    {
        tcb_t task = static_cast<tcb_t>(entry->data);
        if (task && (task->status == DEATH || task->status == OUT) && !scheduler_task_referenced(task))
        {
            block_access_abandon_owner(task, task->tid);
            installer::jobs_abandon_worker(task, task->tid);
        }
    }
}

// Hold create_thread_lock and the process-list lock: a child publication
// that won the race with scope closure must be included in this sweep.
static bool pid_namespace_exit_ready_locked(pcb_t init)
{
    auto *scope = linux_process_init_scope(init);
    if (!scope) return true;
    linux_pid_namespace_close(scope);
    bool empty = true;
    queue_foreach(pcb_group_queue, node)
    {
        auto *member = static_cast<pcb_t>(node->data);
        if (member == init || !linux_process_pid(member, scope)) continue;
        empty = false;
        auto status = __atomic_load_n(&member->status, __ATOMIC_ACQUIRE);
        if (status == ZOMBIE)
        {
            // The ordinary waiter claims under the family lock. Do not steal
            // that claim even if the waiter is also being cancelled.
            lock_queue *family = member->parent_task ? member->parent_task->child_pcb : nullptr;
            if (family) spin_lock(&family->lock);
            if (member->status == ZOMBIE && !__atomic_load_n(&member->wait_owner, __ATOMIC_ACQUIRE))
                __atomic_store_n(&member->status, DEATH, __ATOMIC_RELEASE);
            if (family) spin_unlock(&family->lock);
        }
        else if (status != DEATH && status != OUT && status != WAIT && !process_termination_requested(member))
        {
            linux_pid_namespace_close(linux_process_init_scope(member));
            process_request_termination(member, process_signal_exit(SIGKILL), false);
        }
    }
    return empty;
}

// A PCB-tail state pins a quiescent zombie while its descriptors are drained.
// Collection competes with this claim before unlinking/freeing the PCB. No
// allocation or filesystem work occurs while the process-list lock is held.
void reap_quiesced_file_descriptors()
{
    abandon_process_preparations(NULL);
    pcb_t target = NULL;
    bool already_drained = false;
    spin_lock(&create_thread_lock);
    spin_lock(&pcb_group_queue->lock);
    for (lock_node *entry = pcb_group_queue->head; entry; entry = entry->next)
    {
        pcb_t process = static_cast<pcb_t>(entry->data);
        if (!process || (process->status != ZOMBIE && process->status != DEATH) || process_current_on_cpu(process))
            continue;
        if (!pid_namespace_exit_ready_locked(process)) continue;
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&process->fd_cleanup_state, &expected, 1, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) { target = process; break; }
        if (expected == 2 && process->status == DEATH &&
            !__atomic_load_n(&process->wait_owner, __ATOMIC_ACQUIRE) &&
            __atomic_compare_exchange_n(&process->fd_cleanup_state, &expected, 3, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
        {
            target = process;
            already_drained = true;
            break;
        }
    }
    spin_unlock(&pcb_group_queue->lock);
    spin_unlock(&create_thread_lock);
    if (!target) return;
    if (already_drained) { collect_quiesced_process(target); return; }
    abandon_quiesced_block_access(target);
    ext4fs_quiescent_exit();
    ntfsfs_quiescent_exit();
    iso9660fs_quiescent_exit();
    fatfs_quiescent_exit();
    close_process_file_table(target);
    if (target->thread_queue)
        for (lock_node *entry = target->thread_queue->head; entry; entry = entry->next)
        {
            fd_operation_thread_exit(static_cast<tcb_t>(entry->data));
            xnet_thread_release(static_cast<tcb_t>(entry->data));
        }
    // A vfork caller has its own completion, independent of SIGCHLD/wait4.
    // All child CPUs are quiescent and this drain still owns the PCB.
    vfork_completion_exit(target);
    // The parent is now quiescent and retains its drain pin. Its children
    // must not depend on a live ancestor eventually calling waitpid: native
    // launchers can themselves remain waitable zombies for a long time.
    // Keep the parent's own wait status, but transfer existing child nodes
    // to the reaper before making that status collectable.
    spin_lock(&pcb_group_queue->lock);
    adopt_process_children_locked(target);
    spin_unlock(&pcb_group_queue->lock);
    uint32_t state = __atomic_load_n(&target->fd_cleanup_state, __ATOMIC_ACQUIRE);
    for (;;)
    {
        bool collect = !__atomic_load_n(&target->wait_owner, __ATOMIC_ACQUIRE) &&
                       (state == 5 || target->status == DEATH);
        // Publishing state 2 makes waitpid able to collect this PCB. Pin its
        // family under the process-list lock through the readiness wake, then
        // never dereference it after unlocking. An earlier SIGCHLD can have
        // produced WNOHANG=0 while descriptors were still being drained.
        if (!collect) spin_lock(&pcb_group_queue->lock);
        bool published = __atomic_compare_exchange_n(&target->fd_cleanup_state, &state, collect ? 3U : 2U,
                                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        if (published && !collect)
        {
            pcb_t parent = target->parent_task;
            if (parent && parent->linux_abi) signal_send_process(parent, SIGCHLD);
        }
        if (!collect) spin_unlock(&pcb_group_queue->lock);
        if (published)
        {
            // A concurrent waitpid records its request as state 5. Transfer
            // directly from the drain pin to collection, with no unpinned gap.
            if (collect) collect_quiesced_process(target);
            return;
        }
    }
}

// 0: another collector/drain owns the PCB, 1: exclusive collection,
// 2: exclusive preparation retained while a running process is deferred.
static int claim_process_collection(pcb_t pcb, bool transfer_waiter = false)
{
    if (__atomic_load_n(&pcb->wait_owner, __ATOMIC_ACQUIRE) && !transfer_waiter) return 0;
    if (transfer_waiter) __atomic_store_n(&pcb->status, DEATH, __ATOMIC_RELEASE);
    uint32_t state = __atomic_load_n(&pcb->fd_cleanup_state, __ATOMIC_ACQUIRE);
    for (;;)
    {
        if (state == 1)
        {
            if (__atomic_compare_exchange_n(&pcb->fd_cleanup_state, &state, 5, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
            {
                if (transfer_waiter) __atomic_store_n(&pcb->wait_owner, (tcb_t)NULL, __ATOMIC_RELEASE);
                return 0;
            }
            continue;
        }
        if (state == 3 || state == 4 || state == 5)
        {
            if (transfer_waiter) __atomic_store_n(&pcb->wait_owner, (tcb_t)NULL, __ATOMIC_RELEASE);
            return 0;
        }
        if (__atomic_compare_exchange_n(&pcb->fd_cleanup_state, &state, 4, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) break;
    }
    if (transfer_waiter) __atomic_store_n(&pcb->wait_owner, (tcb_t)NULL, __ATOMIC_RELEASE);
    if (process_current_on_cpu(pcb)) return 2;
    __atomic_store_n(&pcb->fd_cleanup_state, 3, __ATOMIC_RELEASE);
    return 1;
}

void kill_proc0(pcb_t pcb)
{
    int claim = claim_process_collection(pcb);
    if (!claim) return;
    if (claim == 2)
    {
        kill_proc_deferred(pcb, pcb->exit_code);
        // The preparation pin covers reparenting; no PCB access follows its
        // release, since the existing reaper may immediately collect it.
        __atomic_store_n(&pcb->fd_cleanup_state, 0, __ATOMIC_RELEASE);
        return;
    }
    collect_quiesced_process(pcb);
}

// Couple list withdrawal to the waiter claim. A lookup either publishes
// wait_owner first, or finds no list entry after collection has withdrawn it.
static lock_node *detach_process_entry(lock_queue *queue, void *data)
{
    if (!queue) return NULL;
    for (lock_node *entry = queue->head; entry; entry = entry->next)
    {
        if (entry->data != data) continue;
        if (entry->prev) entry->prev->next = entry->next;
        else queue->head = entry->next;
        if (entry->next) entry->next->prev = entry->prev;
        else queue->tail = entry->prev;
        if (queue->rr_cursor == entry) queue->rr_cursor = entry->next ? entry->next : queue->head;
        if (queue->size) --queue->size;
        return entry;
    }
    return NULL;
}

// Linux orphans go to init in the former parent's scope. A child that was
// born into a nested scope must not become its own parent. A dying scope
// falls back to the permanent collector while its members are being drained.
static pcb_t process_orphan_collector_locked(pcb_t process)
{
    auto *scope = linux_process_scope(process);
    if (!scope || !linux_pid_namespace_accepts_tasks(scope)) return kernel_group;
    queue_foreach(pcb_group_queue, node)
    {
        auto *candidate = static_cast<pcb_t>(node->data);
        if (!candidate || candidate == process || linux_process_init_scope(candidate) != scope) continue;
        auto status = __atomic_load_n(&candidate->status, __ATOMIC_ACQUIRE);
        if (status != DEATH && status != OUT && status != ZOMBIE && status != WAIT && candidate->child_pcb &&
            !process_termination_requested(candidate)) return candidate;
        break;
    }
    return kernel_group;
}

// Caller holds pcb_group_queue->lock and a drain/collection pin for process.
// Move existing nodes under the family locks, then publish any readiness wake.
static void adopt_process_children_locked(pcb_t process)
{
    lock_queue *children = process->child_pcb;
    if (!children || !children->head) return;
    pcb_t collector = process_orphan_collector_locked(process);
    lock_queue *adopted = collector->child_pcb;
    bool wake_collector = false;
    if (adopted && children != adopted)
    {
        spin_lock(&children->lock);
        spin_lock(&adopted->lock);
        while (children->head)
        {
            lock_node *entry = children->head;
            auto *child = static_cast<pcb_t>(entry->data);
            detach_process_entry(children, child);
            size_t index = adopted->next_index;
            for (;;)
            {
                bool used = false;
                for (lock_node *other = adopted->head; other; other = other->next)
                    if (other->index == index) { used = true; break; }
                if (!used) break;
                ++index;
            }
            adopted->next_index = index + 1;
            entry->index = index;
            entry->prev = adopted->tail;
            entry->next = NULL;
            if (adopted->tail) adopted->tail->next = entry;
            else adopted->head = entry;
            adopted->tail = entry;
            if (!adopted->rr_cursor) adopted->rr_cursor = entry;
            ++adopted->size;
            child->parent_task = collector;
            __atomic_store_n(&child->ppid, collector->pid, __ATOMIC_RELEASE);
            child->child_index = index;
            if (child->status == ZOMBIE || child->status == WAIT)
            {
                __atomic_store_n(&child->wait_owner, (tcb_t)NULL, __ATOMIC_RELEASE);
                __atomic_store_n(&child->status, collector == kernel_group ? DEATH : ZOMBIE, __ATOMIC_RELEASE);
                wake_collector |= __atomic_load_n(&child->fd_cleanup_state, __ATOMIC_ACQUIRE) == 2;
            }
        }
        spin_unlock(&adopted->lock);
        spin_unlock(&children->lock);
    }
    if (wake_collector && collector != kernel_group) signal_send_process(collector, SIGCHLD);
}

static bool detach_process_child(pcb_t pcb)
{
    spin_lock(&pcb_group_queue->lock);
    pcb_t parent = pcb->parent_task;
    lock_queue *siblings = parent ? parent->child_pcb : NULL;
    if (siblings) spin_lock(&siblings->lock);
    if (__atomic_load_n(&pcb->wait_owner, __ATOMIC_ACQUIRE))
    {
        if (siblings) spin_unlock(&siblings->lock);
        spin_unlock(&pcb_group_queue->lock);
        return false;
    }
    lock_node *family_entry = detach_process_entry(siblings, pcb);
    if (siblings) spin_unlock(&siblings->lock);
    // Direct collection also transfers children, without waiting for a
    // separate descriptor-drain pass. Both paths use the same queue rules.
    adopt_process_children_locked(pcb);
    lock_node *global_entry = detach_process_entry(pcb_group_queue, pcb);
    spin_unlock(&pcb_group_queue->lock);
    free(family_entry);
    free(global_entry);
    return true;
}

void process_complete_wait(pcb_t child)
{
    int claim = claim_process_collection(child, true);
    if (!claim) return;
    if (claim == 2)
    {
        kill_proc_deferred(child, child->exit_code);
        __atomic_store_n(&child->fd_cleanup_state, 0, __ATOMIC_RELEASE);
        return;
    }
    collect_quiesced_process(child);
}

static void collect_quiesced_process(pcb_t pcb)
{
    if (!detach_process_child(pcb))
    {
        __atomic_store_n(&pcb->fd_cleanup_state, 2, __ATOMIC_RELEASE);
        return;
    }
    pcb->status = DEATH;
    // Withdraw before destroying thread_queue: terminal group-signal delivery
    // holds the process-list lock while visiting that queue.
    /*
     * Mark every thread dead before notifying product subsystems. Exit hooks
     * use the status to reclaim process-owned locks while TCB pointers are
     * still valid; the threads are freed only after the hook returns.
     */
    spin_lock(&pcb->thread_queue->lock);
    queue_foreach(pcb->thread_queue, thread_node)
    {
        tcb_t thread = (tcb_t)thread_node->data;
        if (thread != NULL) thread->status = DEATH;
    }
    spin_unlock(&pcb->thread_queue->lock);

    /*
     * The XJ380 product layer keeps graphics windows pointing at task-owned
     * objects. Remove those references before destroying the process threads
     * and PCB. Generic OpenXJ380 builds do not include the product window
     * implementation and use the socket hook as a no-op.
     */
    abandon_quiesced_block_access(pcb);
    ext4fs_quiescent_exit();
    ntfsfs_quiescent_exit();
    iso9660fs_quiescent_exit();
    fatfs_quiescent_exit();
    ime_process_exit(pcb);
#if defined(XJ380)
    OpenXJ380Socket_NotifyProcessExit(pcb);
#endif

    screen_capture_process_exit(pcb);
    procfs_on_exit_task(pcb);

    close_process_file_table(pcb);

    do
    {
        tcb_t thread = (tcb_t)queue_dequeue(pcb->thread_queue);
        if (thread == NULL) break;
        kill_thread0(thread);
        free(thread);
    } while (true);

    queue_destroy(pcb->thread_queue);
    // Withdrawal already transferred every child node to the reaper. Release
    // the empty queue as well, so repeated application exits do not leak it.
    if (pcb->child_pcb) queue_destroy(pcb->child_pcb);
    pcb->child_pcb = NULL;

    // 保存需要在free之后访问的字段
    char *cmdline = pcb->cmdline;
    char **argv = pcb->argv;
    char *exe_path = pcb->exe_path;
    void *elf_file = pcb->elf_file;
    char **envp = pcb->envp;
    tty_t *tty = pcb->tty;
    xtttp_dtt *xtttp = pcb->xtttp_stc;
    char name[sizeof(pcb->name)];
    memset(name, 0, sizeof(name));
    strncpy(name, pcb->name, sizeof(name) - 1);
    int pid = pcb->pid;
    bool vfork = pcb->vfork;

    // 先销毁队列，因为它们需要访问pcb中的指针
    lock_queue *ipc_queue = pcb->ipc_queue;
    lock_queue *virt_queue = pcb->virt_queue;
    page_directory_t *pagedir = pcb->pagedir;

    lazy_free(pcb);

    // No thread or procfs observer can use this private VMA list now. Drop
    // its file pins before retiring the PCB, outside all queue/spin locks.
    // A vfork child owns cloned metadata/pins even when sharing page tables.
    vma_manager_exit_cleanup(&pcb->vma_manager);

    pcb->file_open = NULL;
    pcb->ipc_queue = NULL;
    pcb->virt_queue = NULL;

    // 现在销毁队列
    if (ipc_queue) queue_destroy(ipc_queue);
    if (virt_queue) queue_destroy(virt_queue);

    free(cmdline);
    if (argv) free_envp(argv);
    free(exe_path);
    free(elf_file);
    if (envp) free_envp(envp);
    if (!vfork && pagedir != NULL && pagedir != get_kernel_pagedir()) free_page_directory(pagedir);
    free_tty(tty);
    free(xtttp);
    vfork_completion_reap(pcb);
    process_release_linux_pids(pcb);
    free(pcb);
    write_serial_fmt("task: Freeing process %s (PID: %d) vfork: %s\n", name, pid,
                     vfork ? "true" : "false");
}

static void clear_child_tid_if_requested(tcb_t task)
{
    if (task == NULL || task->clear_child_tid == 0 || task->tid_directory == NULL) return;

    // An exec discards the old image, including its TLS/TID notification.
    // Never dereference a directory retained by an obsolete thread record.
    if (task->parent_group == NULL || task->tid_directory != task->parent_group->pagedir)
    {
        task->clear_child_tid = 0;
        task->tid_directory = NULL;
        return;
    }

    int zero = 0;
    if (copy_to_user_pagedir(task->tid_directory, (void *)task->clear_child_tid, &zero, sizeof(zero)))
        futex_wake_user(task->tid_directory, (uint32_t *)task->clear_child_tid, false, 1, ~0U);
    task->clear_child_tid = 0;
    task->tid_directory = NULL;
}

// A live process may join a finished worker long before process collection.
// Pin its PCB/directory under the existing preparation registry, then perform
// the user-memory store only after dropping every spin lock and checking CPU
// references. Marking DEATH alone is not a TLS/stack reclamation boundary.
void reap_quiesced_thread_tids()
{
    if (!pcb_group_queue || scheduler_disable_depth()) return;
    auto *pin = static_cast<ProcessPreparation *>(calloc(1, sizeof(ProcessPreparation)));
    if (!pin) return;
    tcb_t target = NULL, owner = get_current_task();
    if (!owner) { free(pin); return; }
    spin_lock(&create_thread_lock);
    spin_lock(&pcb_group_queue->lock);
    for (lock_node *entry = pcb_group_queue->head; entry && !target; entry = entry->next)
    {
        pcb_t process = static_cast<pcb_t>(entry->data);
        if (!process || !process->pagedir || !process->thread_queue || process->status == DEATH ||
            process->status == OUT || process->status == ZOMBIE ||
            __atomic_load_n(&process->fd_cleanup_state, __ATOMIC_ACQUIRE) != 0) continue;
        spin_lock(&preparation_lock);
        bool busy = false;
        for (ProcessPreparation *existing = process_preparations; existing; existing = existing->next)
            if (existing->process == process) { busy = true; break; }
        if (!busy && __atomic_load_n(&process->fd_cleanup_state, __ATOMIC_ACQUIRE) == 0)
        {
            spin_lock(&process->thread_queue->lock);
            for (lock_node *node = process->thread_queue->head; node; node = node->next)
            {
                tcb_t task = static_cast<tcb_t>(node->data);
                if (!task || (task->status != DEATH && task->status != OUT) || !task->clear_child_tid ||
                    task->tid_directory != process->pagedir) continue;
                target = task;
                pin->process = process; pin->directory = process->pagedir;
                pin->owner = owner; pin->owner_tid = owner->tid; pin->depth = 1;
                pin->next = process_preparations; process_preparations = pin;
                break;
            }
            spin_unlock(&process->thread_queue->lock);
        }
        spin_unlock(&preparation_lock);
    }
    spin_unlock(&pcb_group_queue->lock);
    spin_unlock(&create_thread_lock);
    if (!target) { free(pin); return; }
    if (!scheduler_task_referenced(target))
    {
        // TID zero lets libc reuse the TLS/stack and its futex addresses.
        // Withdraw an abandoned wait before publishing that reuse boundary.
        futex_thread_exit(target);
        clear_child_tid_if_requested(target);
    }
    process_preparation_release(pin);
}

static void free_user_stack_mapping(tcb_t task)
{
    if (task == NULL || task->parent_group == NULL || task->parent_group->pagedir == NULL ||
        task->user_stack == 0 || task->user_stack_top <= task->user_stack)
        return;

    MmOperationScope operation;
    unmap_virtual_page(task->parent_group, task->user_stack, task->user_stack_top - task->user_stack);
    unmap_page_range(task->parent_group->pagedir, task->user_stack, task->user_stack_top - task->user_stack);
    task->user_stack = 0;
    task->user_stack_top = 0;
}

void kill_thread(tcb_t task)
{
    if (task == NULL) return;
    if (task->task_level == TASK_IDLE_LEVEL)
    {
        write_serial_fmt("Cannot stop kernel thread.");
        return;
    }
    task_request_termination(task);
    // kill_thread0(task); 瑕佺敤鐨勮В鎺?浣嗗彲鑳借鍔犻攣
}

// GUI close calls this while its window lifetime gate pins the task/PCB.
// Mark only the window-owning thread first; private message-reader threads do
// not keep an otherwise closed application alive. Actual cleanup remains with
// the reaper, after this gate and every scheduler reference have been released.
bool process_close_window_thread(tcb_t task)
{
    if (task == NULL || task->parent_group == NULL || task->task_level == TASK_IDLE_LEVEL ||
        task->window_count != 0)
        return false;

    pcb_t process = task->parent_group;
    kill_thread(task);
    if (process == kernel_group) return true;

    // Thread publication takes this same gate. Do not let a new application
    // thread appear between the last-thread check and deferred termination.
    spin_lock(&create_thread_lock);
    TaskStatus status = __atomic_load_n(&process->status, __ATOMIC_ACQUIRE);
    if (status == DEATH || status == OUT || status == ZOMBIE)
    {
        spin_unlock(&create_thread_lock);
        return true;
    }

    bool other_live_thread = false;
    if (process->thread_queue != NULL)
    {
        spin_lock(&process->thread_queue->lock);
        queue_foreach(process->thread_queue, node)
        {
            tcb_t other = (tcb_t)node->data;
            if (other == NULL || other == task) continue;
            TaskStatus state = __atomic_load_n(&other->status, __ATOMIC_ACQUIRE);
            if (state == DEATH || state == OUT) continue;
            if (other->window_count == 0 && strcmp(other->name, "Window Message Thread") == 0) continue;
            other_live_thread = true;
            break;
        }
        spin_unlock(&process->thread_queue->lock);
    }
    if (!other_live_thread) kill_proc_deferred(process, 0);
    spin_unlock(&create_thread_lock);
    return true;
}

extern void remove_task(tcb_t task);

void kill_thread0(tcb_t task)
{
    if ((task->status == DEATH || task->status == OUT) && !scheduler_task_referenced(task))
    {
        // A killed formatter may own an incomplete static serial record.
        // Close it only after it has stopped running, before reclaiming its TCB.
        serial_task_quiescent_exit(task);
        block_access_abandon_owner(task, task->tid);
        installer::jobs_abandon_worker(task, task->tid);
    }
    abandon_process_preparations(task);
    ext4fs_quiescent_exit();
    ntfsfs_quiescent_exit();
    iso9660fs_quiescent_exit();
    fatfs_quiescent_exit();
    process_release_wait_claims(task);
    fd_operation_thread_exit(task);
    procfs_operation_thread_exit(task);
    xnet_thread_release(task);
    permissions_thread_exit(task);
    futex_thread_exit(task);
    __atomic_store_n(&task->status, OUT, __ATOMIC_RELEASE);
    clear_child_tid_if_requested(task);
    if (task->argv != NULL)
    {
        for (size_t i = 0; task->argv[i] != NULL; i++)
            free(task->argv[i]);
        free(task->argv);
        task->argv = NULL;
    }
    seccomp_filter_unref(task->linux_seccomp);
    task->linux_seccomp = NULL;
    linux_credential_release(task->linux_credential);
    task->linux_credential = NULL;
    linux_pid_identity_release(task->linux_tid_identity);
    task->linux_tid_identity = NULL;
    task_fs_release(task);
    if (task->task_level == TASK_APPLICATION_LEVEL && task->owns_user_stack && task->parent_group != NULL &&
        task->parent_group->pagedir != NULL && task->user_stack != 0)
    {
        free_user_stack_mapping(task);
    }
    free_frames((uint64_t)virt_to_phys((task->kernel_stack - KERNEL_STACK_SIZE)), KERNEL_STACK_SIZE / PAGE_SIZE);
    if (task->syscall_stack != 0)
        free_frames((uint64_t)virt_to_phys((task->syscall_stack - KERNEL_STACK_SIZE)), KERNEL_STACK_SIZE / PAGE_SIZE);
    remove_task(task);
}

[[noreturn]] void process_exit()
{
    uint64_t rax = 0;
    __asm__("movq %%rax,%0" ::"r"(rax) :);
    write_serial_string("Kernel thread exit, Code: ");
    write_serial_dec(rax);
    write_serial_string("\n");
    kill_thread(get_current_task());
    open_interrupt;
    while (true)
        __asm__ volatile("hlt");
}

static uint64_t push_slice(tcb_t task, uint64_t ustack, const uint8_t *slice, uint64_t len)
{
    if (task == NULL || task->parent_group == NULL || task->parent_group->pagedir == NULL) return 0;

    uint64_t tmp_stack = ustack;
    tmp_stack -= len;
    tmp_stack -= (tmp_stack % 0x08);
    if (!copy_to_user_pagedir(task->parent_group->pagedir, (void *)tmp_stack, slice, len)) return 0;
    return tmp_stack;
}

static bool push_user_strings(tcb_t task, uint64_t &stack, char *const *strings, size_t count, uint64_t *addresses)
{
    // Linux programs may reuse the complete argv string range for their
    // process title. Store strings in ascending argv/envp order, without
    // per-string padding, so that range ends before the environment begins.
    for (size_t index = count; index != 0;)
    {
        --index;
        if (!strings[index]) return false;
        size_t length = strlen(strings[index]) + 1;
        if (stack < length) return false;
        stack -= length;
        if (!copy_to_user_pagedir(task->parent_group->pagedir, (void *)stack, strings[index], length)) return false;
        addresses[index] = stack;
    }
    return true;
}

static void fill_aux_random(uint8_t random_bytes[16], tcb_t task, uint64_t sp)
{
    (void)task;
    (void)sp;
    // Preserve compatibility startup without inventing cryptographic readiness.
    // Strong entropy is preferred; low-entropy boot is reported by rng_init().
    get_random_bytes(random_bytes, 16);
}

static uint64_t push_auxv(tcb_t task, uint64_t tmp_stack, uint64_t *tmp, uint64_t type, uint64_t value)
{
    tmp[0] = type;
    tmp[1] = value;
    return push_slice(task, tmp_stack, (const uint8_t *)tmp, 2 * sizeof(uint64_t));
}

static uint64_t build_user_stack(tcb_t task, uint64_t sp, uint64_t entry_point, uint64_t link_start, uint8_t *link_data,
                                 size_t link_size, uint64_t *ep)
{
    uint64_t env_i  = 0;
    int      argv_i = 0;
    bool     ok     = true;

    char *parsed_argv[EXECVE_VECTOR_MAX + 1];
    char **argv = task->argv;
    int argc = (int)task->argc;
    bool argv_owned_by_parser = false;
    char *build_cmdline = NULL;
    if (argv == NULL || argc <= 0)
    {
        build_cmdline = strdup(task->parent_group->cmdline);
        argc = cmd_parse_limit(build_cmdline, parsed_argv, ' ', EXECVE_VECTOR_MAX);
        argv = parsed_argv;
        argv_owned_by_parser = true;
    }
    if (argc < 0)
    {
        if (build_cmdline != NULL) free(build_cmdline);
        return 0;
    }
    if (argc > (int)EXECVE_VECTOR_MAX) argc = (int)EXECVE_VECTOR_MAX;
    if (CONFIG_TRACE_LINUX_ABI)
    {
        write_serial_fmt("[busybox-debug] build_user_stack proc=%s pid=%llu argc=%d argv_source=%s cmdline=%s\n",
                         task->parent_group ? task->parent_group->name : "(null)",
                         task->parent_group ? (unsigned long long)task->parent_group->pid : 0ULL,
                         argc,
                         argv_owned_by_parser ? "cmdline" : "tcb",
                         task->parent_group && task->parent_group->cmdline ? task->parent_group->cmdline : "(null)");
        if (argv != NULL)
        {
            for (int i = 0; i < argc && argv[i] != NULL; i++)
            {
                write_serial_fmt("[busybox-debug] build_user_stack argv[%d]=%s\n", i, argv[i]);
            }
        }
    }

    char **envp = task->parent_group->envp ? task->parent_group->envp : current_user->envp;

    uint64_t tmp_stack = sp;
    const char *executable = task->parent_group->exe_path ? task->parent_group->exe_path : task->name;
    tmp_stack          = push_slice(task, tmp_stack, (const uint8_t *)executable, strlen(executable) + 1);
    ok                 = tmp_stack != 0;
    uint64_t aux_execfn = tmp_stack;
    static const char platform[] = "x86_64";
    if (ok) tmp_stack = push_slice(task, tmp_stack, (const uint8_t *)platform, sizeof(platform));
    ok = ok && tmp_stack != 0;
    uint64_t aux_platform_ptr = tmp_stack;

    size_t env_limit = 0;
    if (envp != NULL) env_limit = task->parent_group->envp ? task->parent_group->envc : current_user->envc;

    uint64_t *envps = (uint64_t *)calloc(env_limit + 1, sizeof(uint64_t));
    uint64_t *argvps = (uint64_t *)calloc((size_t)argc + 1, sizeof(uint64_t));
    if (envps == NULL || argvps == NULL)
    {
        free(envps);
        free(argvps);
        free(link_data);
        if (argv_owned_by_parser)
        {
            cmd_free(argv, argc);
            free(build_cmdline);
        }
        return 0;
    }

    if (ok && envp != NULL) ok = push_user_strings(task, tmp_stack, envp, env_limit, envps);
    if (ok) env_i = env_limit;
    if (ok) ok = push_user_strings(task, tmp_stack, argv, (size_t)argc, argvps);
    if (ok) argv_i = argc;
    uint8_t aux_random[16];
    fill_aux_random(aux_random, task, sp);
    if (ok) tmp_stack = push_slice(task, tmp_stack, aux_random, sizeof(aux_random));
    ok = ok && tmp_stack != 0;
    uint64_t aux_random_ptr = tmp_stack;

    uint64_t total_length = 2 * sizeof(uint64_t) + 24 * 2 * sizeof(uint64_t) + (env_i + 0) * sizeof(uint64_t) +
                            sizeof(uint64_t) + (argv_i + 0) * sizeof(uint64_t) + sizeof(uint64_t) + sizeof(uint64_t);
    tmp_stack -= (tmp_stack - total_length) % 0x10;

    // push auxv
    uint8_t *tmp = (uint8_t *)malloc(2 * sizeof(uint64_t));
    if (tmp == NULL)
    {
        free(envps);
        free(argvps);
        free(link_data);
        if (argv_owned_by_parser)
        {
            cmd_free(argv, argc);
            free(build_cmdline);
        }
        return 0;
    }
    memset(tmp, 0, 2 * sizeof(uint64_t));
    uint64_t *aux_tmp = (uint64_t *)tmp;
    const LinuxAbiIds ids = linux_task_abi_ids(*task->parent_group, task->linux_credential);
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_NULL, 0);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_SECURE, 0);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_EXECFN, aux_execfn);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_CLKTCK, 100);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_PLATFORM, aux_platform_ptr);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_HWCAP, 0);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_EGID, ids.gid.effective);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_GID, ids.gid.real);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_EUID, ids.uid.effective);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_UID, ids.uid.real);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_FLAGS, 0);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_BASE, task->parent_group->aux_base);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_RANDOM, aux_random_ptr);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_ENTRY,
                                  task->parent_group->aux_entry ? task->parent_group->aux_entry : entry_point);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_PHNUM, task->parent_group->aux_phnum);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_PHENT, task->parent_group->aux_phent);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_PHDR, task->parent_group->aux_phdr);
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_auxv(task, tmp_stack, aux_tmp, AT_PAGESZ, PAGE_SIZE);
    ok = ok && tmp_stack != 0;

    memset(aux_tmp, 0, 2 * sizeof(uint64_t));

    if (ok) tmp_stack = push_slice(task, tmp_stack, tmp, sizeof(uint64_t));
    ok = ok && tmp_stack != 0;

    if (ok) tmp_stack = push_slice(task, tmp_stack, (const uint8_t *)envps, env_i * sizeof(uint64_t));
    ok = ok && tmp_stack != 0;
    *ep = tmp_stack;

    if (ok) tmp_stack = push_slice(task, tmp_stack, tmp, sizeof(uint64_t));
    ok = ok && tmp_stack != 0;
    if (ok) tmp_stack = push_slice(task, tmp_stack, (const uint8_t *)argvps, argv_i * sizeof(uint64_t));
    ok = ok && tmp_stack != 0;

    uint64_t argc_value = (uint64_t)argv_i;
    if (ok) tmp_stack = push_slice(task, tmp_stack, (const uint8_t *)&argc_value, sizeof(argc_value));
    ok = ok && tmp_stack != 0;

    free(tmp);
    free(envps);
    free(argvps);
    free(link_data);
    if (argv_owned_by_parser)
    {
        cmd_free(argv, argc);
        free(build_cmdline);
    }

    if (ok) task->parent_group->aux_execfn = aux_execfn;
    return ok ? tmp_stack : 0;
}

// Architectural reset image for a fresh Linux executable. Restored only in the
// final IRQ-disabled handoff: stack/VFS preparation and C cleanup can use SSE.
// Fork and clone resume their saved user images through separate entry paths.
static void switch_task_to_user_mode(tcb_t task)
{
    if (task == NULL || task->parent_group == NULL)
    {
        write_serial_string("switch_to_user_mode: invalid current task\n");
        process_exit();
    }

    // Stack construction uses per-call buffers and an explicit target page
    // directory. A global mutex here could be orphaned if its owner is killed,
    // preventing every subsequent application from starting.
    uint64_t rsp = task->user_stack_top;
    page_directory_t *target_dir  = task->parent_group->pagedir;

    // 鏋勫缓鐢ㄦ埛鏍堝苟鑾峰彇 argc 鍜?argv
    uint64_t ep;
    rsp = build_user_stack(task, rsp, task->main, 0, NULL, 0, &ep);
    if (rsp == 0)
    {
        write_serial_string("build_user_stack failed\n");
        process_exit();
    }

    uint64_t argc = 0;
    if (!copy_from_user_pagedir(task->parent_group->pagedir, &argc, (const void *)rsp, sizeof(argc)))
    {
        write_serial_string("user stack argc fetch failed\n");
        process_exit();
    }
    char   **argv = (char **)(rsp + sizeof(uint64_t));
    uint64_t entry_rdx = task->parent_group->linux_abi ? 0 : ep;

    task->context0.rflags = 0x202;
    task->context0.rsp    = rsp;
    task->context0.rdi    = argc;
    task->context0.rsi    = (uint64_t)argv;
    task->context0.rdx    = entry_rdx;
    uint64_t func         = task->main;

    bool need_stdio = task->parent_group->file_open == NULL || queue_get(task->parent_group->file_open, 0) == NULL;
    if (need_stdio)
    {
        char *new_path = (char *)malloc(strlen("/dev/") + 10);
        sprintf(new_path, "/dev/stdio");
        vfs_node_t stdio        = vfs_open(new_path);
        if (stdio != NULL)
        {
            stdio->refcount       += 3;
            fd_file_handle *stdout = (fd_file_handle *)calloc(1, sizeof(fd_file_handle));
            stdout->node           = stdio;
            stdout->offset         = 0;
            stdout->flags          = O_WRONLY;
            fd_file_handle *stdin  = (fd_file_handle *)calloc(1, sizeof(fd_file_handle));
            stdin->node            = stdio;
            stdin->offset          = 0;
            stdin->flags           = O_RDONLY;
            fd_file_handle *stderr = (fd_file_handle *)calloc(1, sizeof(fd_file_handle));
            stderr->node           = stdio;
            stderr->offset         = 0;
            stderr->flags          = O_WRONLY;
            stdin->fd              = queue_enqueue_lowest(task->parent_group->file_open, stdin);
            stdout->fd             = queue_enqueue_lowest(task->parent_group->file_open, stdout);
            stderr->fd             = queue_enqueue_lowest(task->parent_group->file_open, stderr);
        }
        else
        {
            write_serial_string("Warning: /dev/stdio not available for user task bootstrap.\n");
        }
        free(new_path);
    }

    /*
     * All operations that can allocate, fault in pages, or touch VFS state
     * are complete. Keep interrupts disabled only for the final address-space
     * and iret handoff.
     */
    close_interrupt;
    // Successful exec abandons its dispatcher stack. Stack/stdio preparation
    // and old-image cleanup are complete; finish that boundary before iret,
    // including a protected exit requested while preparing the new image.
    // Initial task entry has no syscall boundary, so leave is a no-op there.
    kernel_boundary_leave(task);
    page_directory_t *current_dir = get_current_directory();
    if (target_dir != NULL && current_dir != target_dir)
    {
        switch_page_directory(target_dir);
    }

    write_kgsbase((uint64_t)get_current_cpu());
    write_gsbase(0);

    initialize_fpu_context(&task->fpu_context);
    __asm__ volatile("test %9, %9\n"
                     "jz 1f\n"
                     "mov %11, %%eax\n"
                     "test %%eax, %%eax\n"
                     "jz 2f\n"
                     "xor %%edx, %%edx\n"
                     "xrstor64 %10\n"
                     "jmp 1f\n"
                     "2: fxrstor64 %10\n"
                     "1:\n"
                     "mov %0, %%es\n"
                     "mov %0, %%ds\n"
                     "pushq %5\n"
                     "pushq %1\n"
                     "pushq %2\n"
                     "pushq %3\n"
                     "pushq %4\n"
                     "mov %6, %%rdi\n"
                     "mov %7, %%rsi\n"
                     "mov %8, %%rdx\n"
                     "iretq\n"
                     :
                     : "r"((uint64_t)SELECTOR_USER_DS), "r"(rsp), "r"(task->context0.rflags),
                       "r"((uint64_t)SELECTOR_USER_CS), "r"(func), "r"((uint64_t)SELECTOR_USER_DS),
                       "r"(argc),
                       "r"((uint64_t)argv),
                       "r"(entry_rdx), "r"(uint64_t(task->parent_group->linux_abi)),
                       "m"(task->fpu_context), "m"(fpu_xsave_mask)
                     : "rax", "rdx", "cc", "memory");
}

void switch_to_user_mode()
{
    switch_task_to_user_mode(get_current_task());
}



void jump_to_message(uint64_t tcb)
{
    close_interrupt;
    uint64_t rsp_value = get_current_task()->user_stack_top;
    if (rsp_value > MESSAGE_THREAD_STACK_HEADROOM) rsp_value -= MESSAGE_THREAD_STACK_HEADROOM;
    rsp_value &= ~0xFULL;
    rsp_value -= sizeof(uint64_t);
    *(uint64_t *)rsp_value = 0;
    uint64_t *rsp = (uint64_t *)rsp_value;

    get_current_task()->context0.rflags = 0 << 12 | 0b10 | 1 << 9;
    uint64_t func                       = get_current_task()->main;

    // Message threads enter user mode through the same syscall path.
    write_kgsbase((uint64_t)get_current_cpu());
    write_gsbase(0);
	
    __asm__ volatile("mov %0, %%es\n"
                     "mov %0, %%ds\n"
                     "pushq %5\n"      // SS
                     "pushq %1\n"      // RSP
                     "pushq %2\n"      // RFLAGS
                     "pushq %3\n"      // CS
                     "pushq %4\n"      // RIP
                     "mov %6, %%rdi\n" // arg1
                     "iretq\n"
                     :
                     : "r"((uint64_t)GET_SEL(4 * 8, SA_RPL3)), "r"((uint64_t)rsp),
                       "r"(get_current_task()->context0.rflags), "r"((uint64_t)SELECTOR_USER_CS), "r"(func),
                       "r"((uint64_t)SELECTOR_USER_DS),
                       "r"(tcb)
                     : "memory");
}

size_t envp_length(char **envp)
{
    size_t count = 0;
    while (envp && envp[count] != NULL)
    {
        count++;
    }
    return count;
}

char **copy_envp(char **envp)
{
    size_t count = 0;
    while (envp && envp[count] != NULL)
    {
        count++;
    }
    char **new_envp = (char **)malloc((count + 1) * sizeof(char *));
    if (!new_envp) return NULL;
    for (size_t i = 0; i < count; i++)
    {
        new_envp[i] = strdup(envp[i]);
        if (!new_envp[i])
        {
            for (size_t j = 0; j < i; j++)
            {
                free(new_envp[j]);
            }
            free(new_envp);
            return NULL;
        }
    }
    new_envp[count] = NULL;
    return new_envp;
}

static int copy_exec_string_from_user(page_directory_t *pagedir, char **out, const char *src, size_t *total_bytes,
                                      size_t maximum = EXECVE_STRING_MAX)
{
    if (out == NULL) return -EINVAL;
    *out = NULL;
    if (pagedir == NULL || src == NULL) return -EFAULT;

    char *tmp = (char *)malloc(maximum);
    if (tmp == NULL) return -ENOMEM;

    for (size_t offset = 0; offset < maximum;)
    {
        // Never cross a user page until its preceding page proved not to
        // contain NUL. Long shell scripts otherwise translate every byte,
        // and a terminator at the end of a mapped page must remain valid.
        size_t chunk = PAGE_SIZE - (((uint64_t)src + offset) & (PAGE_SIZE - 1));
        if (chunk > maximum - offset) chunk = maximum - offset;
        if (!copy_from_user_pagedir(pagedir, tmp + offset, src + offset, chunk))
        {
            free(tmp);
            return -EFAULT;
        }
        for (size_t index = 0; index < chunk; ++index)
        {
            if (tmp[offset + index] != '\0') continue;
            size_t used = offset + index + 1;
            if (total_bytes != NULL)
            {
                if (used > EXECVE_TOTAL_STRING_MAX || *total_bytes > EXECVE_TOTAL_STRING_MAX - used)
                {
                    free(tmp);
                    return -E2BIG;
                }
            }
            // Keep only the actual bytes, rather than 128 KiB for every short
            // argument or environment variable in the committed process.
            char *owned = (char *)malloc(used);
            if (!owned) { free(tmp); return -ENOMEM; }
            memcpy(owned, tmp, used);
            free(tmp);
            if (total_bytes) *total_bytes += used;
            *out = owned;
            return 0;
        }
        offset += chunk;
    }

    free(tmp);
    return maximum == EXECVE_PATH_MAX ? -ENAMETOOLONG : -E2BIG;
}

static int copy_exec_string_vector_from_user(page_directory_t *pagedir, char **user_vec, char ***out_vec,
                                             size_t *out_count, size_t maximum = EXECVE_VECTOR_MAX,
                                             size_t *combined_bytes = NULL)
{
    if (out_vec == NULL || out_count == NULL) return -EINVAL;
    *out_vec = NULL;
    *out_count = 0;
    if (user_vec == NULL) return 0;

    char **vec = (char **)calloc(maximum + 1, sizeof(char *));
    if (vec == NULL) return -ENOMEM;

    size_t total_bytes = 0;
    size_t *budget = combined_bytes ? combined_bytes : &total_bytes;
    for (size_t i = 0; i < maximum; i++)
    {
        char *user_str = NULL;
        if (!copy_from_user_pagedir(pagedir, &user_str, &user_vec[i], sizeof(user_str)))
        {
            free_envp(vec);
            return -EFAULT;
        }
        if (user_str == NULL)
        {
            *out_vec = vec;
            *out_count = i;
            return 0;
        }

        int ret = copy_exec_string_from_user(pagedir, &vec[i], user_str, budget);
        if (ret < 0)
        {
            free_envp(vec);
            return ret;
        }
    }

    char *extra = NULL;
    if (copy_from_user_pagedir(pagedir, &extra, &user_vec[maximum], sizeof(extra)) && extra == NULL)
    {
        *out_vec = vec;
        *out_count = maximum;
        return 0;
    }

    free_envp(vec);
    return -E2BIG;
}

static int build_exec_cmdline(char *const *argv, size_t argc, char **out)
{
    *out = NULL;
    size_t capacity = 1;
    for (size_t index = 0; index < argc; ++index)
    {
        size_t length = strlen(argv[index]);
        if (length > EXECVE_STRING_MAX || capacity > 2 * EXECVE_TOTAL_STRING_MAX + 4 * EXECVE_VECTOR_MAX ||
            2 * length + 4 > 2 * EXECVE_TOTAL_STRING_MAX + 4 * EXECVE_VECTOR_MAX - capacity) return -E2BIG;
        capacity += 2 * length + 4; // Quotes, escapes, separator and final NUL.
    }
    char *command = (char *)malloc(capacity);
    if (!command) return -ENOMEM;
    char *cursor = command;
    command[0] = '\0';
    for (size_t index = 0; index < argc; ++index)
    {
        if (!append_cmdline_arg(command, capacity, &cursor, argv[index]))
        {
            free(command);
            return -E2BIG;
        }
    }
    *out = command;
    return 0;
}

static char **copy_kernel_string_vector(char **argv, size_t argc)
{
    if (argv == NULL || argc == 0) return NULL;

    char **copy = (char **)calloc(argc + 1, sizeof(char *));
    if (copy == NULL) return NULL;

    for (size_t i = 0; i < argc; i++)
    {
        if (argv[i] == NULL)
        {
            free_envp(copy);
            return NULL;
        }
        copy[i] = strdup(argv[i]);
        if (copy[i] == NULL)
        {
            free_envp(copy);
            return NULL;
        }
    }
    copy[argc] = NULL;
    return copy;
}

static char *dup_trimmed_slice(const char *start, const char *end)
{
    while (start < end && (*start == ' ' || *start == '\t')) start++;
    while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) end--;
    if (end <= start) return NULL;

    size_t len = (size_t)(end - start);
    char  *out = (char *)malloc(len + 1);
    if (out == NULL) return NULL;
    memcpy(out, start, len);
    out[len] = '\0';
    return out;
}

int rewrite_shebang_exec(vfs_node_t *node, char **norm_path, char ***argv, size_t *argc, const char *fallback)
{
    if (node == NULL || *node == NULL || norm_path == NULL || *norm_path == NULL || argv == NULL || argc == NULL)
        return 0;

    char header[EXECVE_PATH_MAX];
    memset(header, 0, sizeof(header));
    size_t got = vfs_read(*node, header, 0, sizeof(header) - 1);
    if (got < 2 || header[0] != '#' || header[1] != '!')
    {
        if (!fallback) return 0;
        snprintf(header, sizeof(header), "#!%s\n", fallback);
        got = strlen(header);
    }

    char *line_end = header + 2;
    char *limit = header + got;
    while (line_end < limit && *line_end != '\n') line_end++;

    char *cursor = header + 2;
    while (cursor < line_end && (*cursor == ' ' || *cursor == '\t')) cursor++;
    char *interp_start = cursor;
    while (cursor < line_end && *cursor != ' ' && *cursor != '\t' && *cursor != '\r') cursor++;
    char *interp = dup_trimmed_slice(interp_start, cursor);
    if (interp == NULL) return -ENOEXEC;

    char *interp_arg = dup_trimmed_slice(cursor, line_end);
    size_t old_argc = *argc;
    size_t extra = interp_arg != NULL ? 3 : 2;
    if (old_argc > EXECVE_VECTOR_MAX - extra)
    {
        free(interp);
        free(interp_arg);
        return -E2BIG;
    }

    char **new_argv = (char **)calloc(old_argc + extra + 1, sizeof(char *));
    if (new_argv == NULL)
    {
        free(interp);
        free(interp_arg);
        return -ENOMEM;
    }

    size_t out_i = 0;
    new_argv[out_i++] = strdup(interp);
    if (new_argv[out_i - 1] == NULL)
    {
        free_envp(new_argv);
        free(interp);
        free(interp_arg);
        return -ENOMEM;
    }
    if (interp_arg != NULL)
    {
        new_argv[out_i++] = interp_arg;
        interp_arg = NULL;
    }
    new_argv[out_i++] = strdup(*norm_path);
    if (new_argv[out_i - 1] == NULL)
    {
        free_envp(new_argv);
        free(interp);
        free(interp_arg);
        return -ENOMEM;
    }
    for (size_t i = 1; i < old_argc; i++)
    {
        new_argv[out_i++] = strdup((*argv)[i]);
        if (new_argv[out_i - 1] == NULL)
        {
            free_envp(new_argv);
            free(interp);
            free(interp_arg);
            return -ENOMEM;
        }
    }
    new_argv[out_i] = NULL;

    vfs_node_t interp_node = vfs_open(interp);
    if (interp_node == NULL)
    {
        free_envp(new_argv);
        free(interp);
        return -ENOENT;
    }

    if (get_current_task() != NULL && get_current_task()->parent_group != NULL &&
        get_current_task()->parent_group->linux_abi)
    {
        write_serial_fmt("[busybox-debug] shebang %s -> %s argc=%llu\n",
                         *norm_path,
                         interp,
                         (unsigned long long)out_i);
    }

    vfs_close(*node);
    *node = interp_node;
    free(*norm_path);
    *norm_path = interp;
    free_envp(*argv);
    *argv = new_argv;
    *argc = out_i;
    return 0;
}

//from cops但契合xj380

static constexpr uint64_t CLONE_VM_FLAG             = 0x00000100;//呃呃呃呃呃呃呃呃·
static constexpr uint64_t CLONE_FS_FLAG             = 0x00000200;
static constexpr uint64_t CLONE_FILES_FLAG          = 0x00000400;
static constexpr uint64_t CLONE_SIGHAND_FLAG        = 0x00000800;
static constexpr uint64_t CLONE_VFORK_FLAG          = 0x00004000;
static constexpr uint64_t CLONE_THREAD_FLAG         = 0x00010000;
static constexpr uint64_t CLONE_SETTLS_FLAG         = 0x00080000;
static constexpr uint64_t CLONE_PARENT_SETTID_FLAG  = 0x00100000;
static constexpr uint64_t CLONE_CHILD_CLEARTID_FLAG = 0x00200000;
static constexpr uint64_t CLONE_CHILD_SETTID_FLAG   = 0x01000000;
static constexpr uint64_t CLONE_NEWUSER_FLAG       = 0x10000000;
static constexpr uint64_t CLONE_NEWPID_FLAG        = 0x20000000;
static constexpr uint64_t CLONE_NEWNET_FLAG        = 0x40000000;
static constexpr uint64_t CLONE_SUPPORTED_NAMESPACE_FLAGS = CLONE_NEWUSER_FLAG | CLONE_NEWPID_FLAG | CLONE_NEWNET_FLAG;
static constexpr uint64_t CLONE_UNSUPPORTED_NAMESPACE_FLAGS = 0x00000080 | 0x00020000 | 0x02000000 | 0x04000000 |
                                                              0x08000000;

static bool clone_requests_unsupported_namespace(uint64_t flags)
{
    return (flags & CLONE_UNSUPPORTED_NAMESPACE_FLAGS) != 0;
}

static int clone_namespace_flags_error(uint64_t flags, bool vfork)
{
    if (clone_requests_unsupported_namespace(flags)) return -ENOSYS;
    if (!(flags & CLONE_SUPPORTED_NAMESPACE_FLAGS)) return 0;
    // A namespace transition always starts a separate process with its own
    // address space, descriptor table and filesystem context.
    constexpr uint64_t supported = CLONE_SUPPORTED_NAMESPACE_FLAGS | 0xff | CLONE_SETTLS_FLAG |
        CLONE_PARENT_SETTID_FLAG | CLONE_CHILD_SETTID_FLAG | CLONE_CHILD_CLEARTID_FLAG;
    if (vfork || (flags & ~supported) || (flags & 0xff) != SIGCHLD) return -EINVAL;
    // A new network scope has no standalone privileged creation interface.
    if ((flags & CLONE_NEWNET_FLAG) && !(flags & CLONE_NEWUSER_FLAG)) return -EPERM;
    return 0;
}

static inline bool clone_tls_is_valid(uint64_t flags, uint64_t tls)
{
    // FS base is installed by the scheduler before the child reaches user
    // mode. With four-level paging it must be in the canonical lower half.
    return !(flags & CLONE_SETTLS_FLAG) || (tls >> 47) == 0;
}

static inline const fpu_context_t *syscall_entry_fpu(const X64_REGS *registers)
{
    // handler.S preserves the aligned user FPU image below the GPR frame.
    // Kernel execution and timer switches may overwrite live registers and
    // the scheduler's TCB image, not this image.
    return entry_fpu_context(registers);
}

// Clone state is private to the preparing caller. No pointers to its register
// frame survive publication, and the preparation ticket pins the directory.
struct ThreadCloneState
{
    X64_REGS registers;
    uint64_t flags, stack, tls;
    int *parent_tid, *child_tid;
    fpu_context_t user_fpu;
};

static size_t
prepare_application_thread(void *entry, void *arguments, int argc, char *name,
                            pcb_t process, char *cwd, bool message, uint64_t argument,
                            const ThreadCloneState *clone);

static void prepare_clone_context(tcb_t task, const ThreadCloneState *clone, tcb_t creator)
{
    task->context0.rip    = clone->registers.rcx;
    task->context0.rflags = clone->registers.r11;
    task->context0.cs     = clone->registers.cs;
    task->context0.ss     = clone->registers.ss;
    task->context0.es     = clone->registers.es;
    task->context0.ds     = clone->registers.ds;
    task->context0.rax    = 0;//子进程返回零
    task->context0.rdi    = clone->registers.rdi;
    task->context0.rsi    = clone->registers.rsi;
    task->context0.rdx    = clone->registers.rdx;
    task->context0.r9     = clone->registers.r9;
    task->context0.r8     = clone->registers.r8;
    task->context0.r10    = clone->registers.r10;
    task->context0.r11    = clone->registers.r11;
    task->context0.r12    = clone->registers.r12;
    task->context0.r13    = clone->registers.r13;
    task->context0.r14    = clone->registers.r14;
    task->context0.r15    = clone->registers.r15;
    task->context0.rbx    = clone->registers.rbx;
    task->context0.rbp    = clone->registers.rbp;
    task->context0.rsp    = clone->stack != 0 ? clone->stack : clone->registers.rsp;
    task->context0.rcx    = clone->registers.rcx;

    task->user_stack = clone->stack ? clone->stack : creator->user_stack;
    task->user_stack_top = clone->stack ? clone->stack : creator->user_stack_top;
    task->fs = (clone->flags & CLONE_SETTLS_FLAG) ? 0 : creator->fs;
    task->fs_base = (clone->flags & CLONE_SETTLS_FLAG) ? clone->tls : creator->fs_base;
    task->user_gs_base = creator->user_gs_base;
    memcpy(task->actions, creator->actions, sizeof(task->actions));
    task->blocked = creator->blocked;
    task->linux_no_new_privs = __atomic_load_n(&creator->linux_no_new_privs, __ATOMIC_ACQUIRE);
    task->linux_seccomp = creator->linux_seccomp;
    task->linux_seccomp_filters = __atomic_load_n(&creator->linux_seccomp_filters, __ATOMIC_ACQUIRE);
    seccomp_filter_ref(task->linux_seccomp);
}

uint64_t thread_clone(struct X64_REGS *reg, uint64_t flags, uint64_t stack, int *parent_tid, int *child_tid,
                      uint64_t tls)
{
    if (reg == NULL) return SYSCALL_FAULT_(EINVAL);
    if ((flags & CLONE_THREAD_FLAG) == 0)
        return process_fork(reg, (flags & CLONE_VFORK_FLAG) != 0, stack, flags, parent_tid, child_tid, tls);
    if (int error = clone_namespace_flags_error(flags, false)) return uint64_t(error);
    const uint64_t required = CLONE_VM_FLAG | CLONE_FS_FLAG | CLONE_FILES_FLAG | CLONE_SIGHAND_FLAG;
    if ((flags & required) != required) return SYSCALL_FAULT_(EINVAL);
    tcb_t creator = get_current_task();
    if (!creator || !creator->parent_group || !creator->parent_group->pagedir) return SYSCALL_FAULT_(EFAULT);
    if (scheduler_disable_depth()) return SYSCALL_FAULT_(EWOULDBLOCK);
    if (((flags & CLONE_PARENT_SETTID_FLAG) && !parent_tid) ||
        ((flags & (CLONE_CHILD_SETTID_FLAG | CLONE_CHILD_CLEARTID_FLAG)) && !child_tid))
        return SYSCALL_FAULT_(EFAULT);
    if ((stack && check_user_overflow(stack, 1)) || !clone_tls_is_valid(flags, tls))
        return SYSCALL_FAULT_(EINVAL);
    creator->fs_base = read_fsbase();
    creator->user_gs_base = read_gsbase();
    ThreadCloneState clone = {*reg, flags, stack, tls, parent_tid, child_tid, {}};
    memcpy(&clone.user_fpu, syscall_entry_fpu(reg), sizeof(clone.user_fpu));
    bool was_interrupt_enabled = are_interrupts_enabled();
    if (!no_interrupt) open_interrupt;
    uint64_t result = prepare_application_thread((void *)reg->rcx, NULL, 0, creator->name,
                                                  creator->parent_group, nullptr, false, 0, &clone);
    restore_runtime_state(0, was_interrupt_enabled);
    return result;
}

// The caller owns the process's exclusive preparation ticket. Thread creation,
// another exec commit, collection and the TID reaper cannot alter its thread
// list while the old image drains. All waits and cleanup run outside spin locks.
static void quiesce_exec_threads(pcb_t process, tcb_t survivor)
{
    spin_lock(&process->thread_queue->lock);
    queue_foreach(process->thread_queue, node)
    {
        tcb_t thread = static_cast<tcb_t>(node->data);
        if (thread && thread != survivor) task_request_termination(thread);
    }
    spin_unlock(&process->thread_queue->lock);

    for (;;)
    {
        bool ready = true;
        queue_foreach(process->thread_queue, node)
        {
            tcb_t thread = static_cast<tcb_t>(node->data);
            if (!thread || thread == survivor) continue;
            TaskStatus status = __atomic_load_n(&thread->status, __ATOMIC_ACQUIRE);
            if ((status != DEATH && status != OUT) || thread->kernel_boundary_depth ||
                thread->kernel_operation_depth ||
                __atomic_load_n(&thread->kernel_operation_pinned, __ATOMIC_ACQUIRE) ||
                scheduler_task_referenced(thread))
            {
                ready = false;
                break;
            }
        }
        if (ready) break;
        scheduler_sleep_ns(1000000ULL);
    }

    queue_foreach(process->thread_queue, node)
    {
        tcb_t thread = static_cast<tcb_t>(node->data);
        if (!thread) continue;
        if (thread == survivor)
        {
            // The old image's TLS/TID address is invalid after exec. The new
            // program will publish its own set_tid_address during startup.
            thread->clear_child_tid = 0;
            thread->tid_directory = NULL;
            continue;
        }
        serial_task_quiescent_exit(thread);
        block_access_abandon_owner(thread, thread->tid);
        installer::jobs_abandon_worker(thread, thread->tid);
        process_release_wait_claims(thread);
        fd_operation_thread_exit(thread);
        procfs_operation_thread_exit(thread);
        xnet_thread_release(thread);
        permissions_thread_exit(thread);
        futex_thread_exit(thread);
        // Procfs copies immutable IDs while holding this queue lock. Leave
        // the survivor's reference in place for the next image.
        spin_lock(&process->thread_queue->lock);
        LinuxCredential *credential = thread->linux_credential;
        thread->linux_credential = NULL;
        spin_unlock(&process->thread_queue->lock);
        linux_credential_release(credential);
        // The entire old address space is retired after publication. Keep no
        // stale TLS directory or per-thread stack teardown aimed at the new one.
        thread->clear_child_tid = 0;
        thread->tid_directory = NULL;
        thread->owns_user_stack = false;
        thread->user_stack = 0;
        thread->user_stack_top = 0;
    }
}

static int exec_image_error(uint64_t entry, bool linux_abi, const LinuxCredential *credential)
{
    if (entry == 0) return -ENOENT;
    if (int64_t(entry) < 0) return int(int64_t(entry));
    // The loader has resolved any shebang interpreter and classified the
    // private image. A namespaced caller must stay within the Linux ABI.
    if (!linux_abi && linux_credential_user_namespace(credential)) return -EPERM;
    return 0;
}

// The initial stack has a lazy page reservation, but it also needs a VMA.
// glibc locates the main thread's stack in /proc/self/maps for pthread_getattr_np.
// Build this record while the exec image is still private.
static bool register_linux_exec_stack(pcb_t image, uint64_t base)
{
    vma_t *stack = vma_alloc();
    if (!stack) return false;
    stack->vm_start = base;
    stack->vm_end   = base + BIG_USER_STACK;
    stack->vm_flags = VMA_READ | VMA_WRITE | VMA_ANON | VMA_INITIAL_STACK;
    stack->vm_type  = VMA_TYPE_ANON;
    stack->vm_name  = strdup("[stack]");
    if (!stack->vm_name || vma_insert(&image->vma_manager, stack) != 0)
    {
        vma_free(stack);
        return false;
    }
    return true;
}

uint64_t process_execve(char *path, char **argv, char **envp)
{
    bool is_sti                = are_interrupts_enabled();
    uint64_t scheduler_depth = scheduler_disable_depth();

    if (path == NULL) return (uint64_t)-EINVAL;

    tcb_t current_task = get_current_task();
    if (current_task == NULL || current_task->parent_group == NULL || current_task->parent_group->pagedir == NULL)
        return (uint64_t)-EFAULT;
    if (!no_interrupt) open_interrupt;

    page_directory_t *caller_pagedir = current_task->parent_group->pagedir;
    page_directory_t *old_page_dir = caller_pagedir;
    char  *kpath = NULL;
    char **kargv = NULL;
    char **kenvp = NULL;
    size_t kargc = 0;
    size_t kenvc = 0;
    char **new_task_argv = NULL;
    char **new_process_argv = NULL;
    char *new_exe_path = NULL;

    int copy_ret = copy_exec_string_from_user(caller_pagedir, &kpath, path, NULL, EXECVE_PATH_MAX);
    if (copy_ret < 0)
    {
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)copy_ret;
    }
    size_t exec_bytes = 0;
    copy_ret = copy_exec_string_vector_from_user(caller_pagedir, argv, &kargv, &kargc, EXECVE_VECTOR_MAX, &exec_bytes);
    if (copy_ret < 0)
    {
        free(kpath);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)copy_ret;
    }
    copy_ret = copy_exec_string_vector_from_user(caller_pagedir, envp, &kenvp, &kenvc,
                                                ENVIRONMENT_COUNT_MAX, &exec_bytes);
    if (copy_ret < 0)
    {
        free(kpath);
        free_envp(kargv);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)copy_ret;
    }

    pcb_t process = current_task->parent_group;

    char      *norm_path = vfs_cwd_path_build(kpath);
    if (norm_path == NULL)
    {
        free(kpath);
        free_envp(kargv);
        free_envp(kenvp);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)-ENOMEM;
    }
    vfs_node_t node      = vfs_open(norm_path);
    if (CONFIG_TRACE_LINUX_ABI && process != NULL && process->linux_abi)
    {
        write_serial_fmt("[busybox-debug] execve request path=%s argv0=%s open=%s\n",
                         norm_path,
                         (kargv != NULL && kargv[0] != NULL) ? kargv[0] : "(null)",
                         node == NULL ? "miss" : "hit");
    }
    if (node == NULL)
    {
        free(norm_path);
        free(kpath);
        free_envp(kargv);
        free_envp(kenvp);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)-ENOENT;
    }
    PermissionTerminalLaunchScope console_host(kargc == 1 && kargv &&
                                               !strcmp(kargv[0], "-xj380sys-terminal-app-mode"));
    int shebang_ret = rewrite_shebang_exec(&node, &norm_path, &kargv, &kargc);
    if (shebang_ret < 0)
    {
        vfs_close(node);
        free(norm_path);
        free(kpath);
        free_envp(kargv);
        free_envp(kenvp);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)shebang_ret;
    }

    char executable_directory[4096];
    int directory_error = permissions_executable_directory(node, executable_directory, sizeof(executable_directory));
    if (directory_error < 0)
    {
        vfs_close(node);
        free(norm_path);
        free(kpath);
        free_envp(kargv);
        free_envp(kenvp);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)directory_error;
    }

    // ELF reads can wait for filesystem mutexes. Stage the image privately with
    // scheduling available; only the final publication needs serialization.
    page_directory_t *new_page_dir = clone_page_directory(get_kernel_pagedir(), false);
    if (new_page_dir == NULL)
    {
        vfs_close(node);
        free(norm_path);
        free(kpath);
        free_envp(kargv);
        free_envp(kenvp);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)-ENOMEM;
    }

    char *new_cmdline = NULL;
    int cmdline_error = build_exec_cmdline(kargv, kargc, &new_cmdline);
    if (cmdline_error)
    {
        vfs_close(node);
        free(norm_path);
        free(kpath);
        free_envp(kargv);
        free_envp(kenvp);
        free_page_directory(new_page_dir);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)cmdline_error;
    }
    if (kargc > 0)
    {
        new_task_argv = copy_kernel_string_vector(kargv, kargc);
        if (new_task_argv == NULL)
        {
            vfs_close(node);
            free(norm_path);
            free(kpath);
            free(new_cmdline);
            free_envp(kargv);
            free_envp(kenvp);
            free_page_directory(new_page_dir);
            restore_runtime_state(scheduler_depth, is_sti);
            return (uint64_t)-ENOMEM;
        }
        new_process_argv = copy_kernel_string_vector_owned(kargv, kargc);
        if (new_process_argv == NULL)
        {
            vfs_close(node);
            free(norm_path);
            free(kpath);
            free(new_cmdline);
            free_envp(new_task_argv);
            free_envp(kargv);
            free_envp(kenvp);
            free_page_directory(new_page_dir);
            restore_runtime_state(scheduler_depth, is_sti);
            return (uint64_t)-ENOMEM;
        }
    }
    new_exe_path = vfs_get_fullpath(node);
    if (new_exe_path == NULL)
    {
        vfs_close(node);
        free(norm_path);
        free(kpath);
        free(new_cmdline);
        free_envp(new_task_argv);
        free_envp(new_process_argv);
        free_envp(kargv);
        free_envp(kenvp);
        free_page_directory(new_page_dir);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)-ENOMEM;
    }

    char **new_envp = NULL;
    size_t new_envc = 0;
    if (envp != NULL)
    {
        new_envp = kenvp;
        new_envc = kenvc;
        kenvp = NULL;
    }
    else if (process->linux_abi)
    {
        // Linux permits NULL envp as an empty environment. Native legacy
        // callers retain their account-default convention below.
        new_envp = (char **)calloc(1, sizeof(char *));
    }
    else
    {
        new_envp = environment_for_user(process->permission_user.name, &new_envc);
    }
    if (new_envp == NULL)
    {
        vfs_close(node);
        free(norm_path);
        free(kpath);
        free(new_cmdline);
        free_envp(new_task_argv);
        free_envp(new_process_argv);
        free(new_exe_path);
        free_envp(kargv);
        free_envp(kenvp);
        free_page_directory(new_page_dir);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)-ENOMEM;
    }

    lock_queue *new_virt_queue = queue_init();
    if (new_virt_queue == NULL)
    {
        vfs_close(node);
        free(norm_path);
        free(kpath);
        free(new_cmdline);
        free_envp(new_task_argv);
        free_envp(new_process_argv);
        free(new_exe_path);
        free_envp(kargv);
        free_envp(kenvp);
        free_envp(new_envp);
        free_page_directory(new_page_dir);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)-ENOMEM;
    }
    struct process_control_block image;
    memset(&image, 0, sizeof(image));
    image.pagedir = new_page_dir;
    image.virt_queue = new_virt_queue;
    image.mmap_start = USER_MMAP_START;
    image.permission_user = process->permission_user;
    get_thread_name_from_filepath(norm_path, image.name);

    const bool trace_desktop_exec = !strcmp(image.name, "codex") || !strcmp(image.name, "ChatGPT");
    if (trace_desktop_exec)
        try_write_serial_fmt("[desktop-exec] stage=load-start pid=%llu app=%s boot-ms=%llu\n",
                             (unsigned long long)process->pid, image.name, (unsigned long long)(bootNanoTime() / 1000000));
    write_serial_fmt("execve process name :%s \n", image.name);
    uint64_t e_entry = (uint64_t)parse_elf_file(norm_path, &image);
    if (trace_desktop_exec)
        try_write_serial_fmt("[desktop-exec] stage=load-done pid=%llu app=%s boot-ms=%llu entry=%lld\n",
                             (unsigned long long)process->pid, image.name, (unsigned long long)(bootNanoTime() / 1000000),
                             (long long)e_entry);
    console_host.finish();
    int exec_ret = exec_image_error(e_entry, image.linux_abi, current_task->linux_credential);
    if (!exec_ret && !image.linux_abi && (linux_process_scope(process) || linux_process_net_scope(process)))
        exec_ret = -EPERM;
    if (exec_ret)
    {
        free_owned_pointer_queue(new_virt_queue);
        vma_manager_exit_cleanup(&image.vma_manager);
        free_page_directory(new_page_dir);
        vfs_close(node);
        free(norm_path);
        free(kpath);
        free(new_cmdline);
        free_envp(new_task_argv);
        free_envp(new_process_argv);
        free(new_exe_path);
        free_envp(kargv);
        free_envp(new_envp);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)exec_ret;
    }
    uint64_t stack = page_reserve_process_user_range(&image, BIG_USER_STACK);
    if (stack == 0 || (image.linux_abi && !register_linux_exec_stack(&image, stack)))
    {
        free_owned_pointer_queue(new_virt_queue);
        vma_manager_exit_cleanup(&image.vma_manager);
        free_page_directory(new_page_dir);
        vfs_close(node);
        free(norm_path);
        free(kpath);
        free(new_cmdline);
        free_envp(new_task_argv);
        free_envp(new_process_argv);
        free(new_exe_path);
        free_envp(kargv);
        free_envp(new_envp);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)-ENOMEM;
    }
    ProcessPreparation *exec_pin = process_preparation_acquire(process);
    bool image_current = exec_pin != NULL && exec_pin->directory == old_page_dir;
    if (image_current)
    {
        quiesce_exec_threads(process, current_task);
        ime_process_exit(process);
    }
    // Publish the complete image together with its page directory. No VFS or
    // blocking lock acquisition is allowed inside this short commit section.
    close_interrupt;
    disable_scheduler();
    spin_lock(&create_thread_lock);
    if (!image_current || process->pagedir != old_page_dir)
    {
        // Another thread committed exec while this image was being prepared.
        // Discard only our private image; never roll back the newer process.
        spin_unlock(&create_thread_lock);
        scheduler_restore_depth(scheduler_depth);
        if (!no_interrupt) open_interrupt;
        process_preparation_release(exec_pin);
        free_owned_pointer_queue(new_virt_queue);
        vma_manager_exit_cleanup(&image.vma_manager);
        free_page_directory(new_page_dir);
        vfs_close(node);
        free(norm_path);
        free(kpath);
        free(new_cmdline);
        free_envp(new_task_argv);
        free_envp(new_process_argv);
        free(new_exe_path);
        free_envp(kargv);
        free_envp(new_envp);
        restore_runtime_state(scheduler_depth, is_sti);
        return (uint64_t)-EAGAIN;
    }
    /*
     * This is the exec image publication point. Keep it short and nonblocking:
     * staging used private state so other tasks could run; here the PCB begins
     * naming the new image. Do not move ELF/VFS work or heap allocation under
     * create_thread_lock or this scheduler-disabled section.
     */
    permissions_process_exec(process, executable_directory);
    __atomic_store_n(&process->identity_exec_committed, true, __ATOMIC_RELEASE);
    // A surviving worker takes the namespace leader's Linux TID. Keep
    // its kernel TID stable for scheduler and operation-ticket ownership.
    spin_lock(&process->thread_queue->lock);
    auto *retired_tid = current_task->linux_tid_identity;
    current_task->linux_tid_identity = nullptr;
    spin_unlock(&process->thread_queue->lock);
    bool was_vfork = process->vfork;
    lock_queue *old_virt_queue = process->virt_queue;
    vma_manager_t old_vma_manager = process->vma_manager;
    process->virt_queue = new_virt_queue;
    process->vma_manager = image.vma_manager;
    memcpy(current_task->name, image.name, sizeof(image.name));
    memcpy(process->name, image.name, sizeof(image.name));
    process->brk_start = USER_BRK_START;
    process->brk_end = USER_BRK_END;
    process->brk_current = USER_BRK_START;
    process->mmap_start = image.mmap_start;
    task_fs_exec_abi(current_task, image.linux_abi);
    process->linux_abi = image.linux_abi;
    signal_exec_process(process);
    process->load_start = image.load_start;
    process->aux_phdr = image.aux_phdr;
    process->aux_phent = image.aux_phent;
    process->aux_phnum = image.aux_phnum;
    process->aux_base = image.aux_base;
    process->aux_entry = image.aux_entry;
    process->aux_execfn = image.aux_execfn;
    process->elf_file = image.elf_file;
    process->elf_size = image.elf_size;
    xnet_process_release(process);
    if (OpenXJ380Audio_ReleaseProcess) OpenXJ380Audio_ReleaseProcess(process);
    process->pagedir = new_page_dir;
    exec_pin->directory = new_page_dir;
    switch_page_directory(new_page_dir);
    process->vfork = false;
    char **old_envp = process->envp;
    char  *old_cmdline = process->cmdline;
    char **old_process_argv = process->argv;
    char *old_exe_path = process->exe_path;
    process->cmdline = new_cmdline;
    process->argv = new_process_argv;
    process->argc = kargc;
    process->exe_path = new_exe_path;
    process->envp = new_envp;
    process->envc = new_envc;
    new_cmdline = NULL;
    new_process_argv = NULL;
    new_exe_path = NULL;
    new_envp = NULL;
    spin_unlock(&create_thread_lock);
    scheduler_restore_depth(scheduler_depth);
    if (!no_interrupt) open_interrupt;
    linux_pid_identity_release(retired_tid);
#if defined(XJ380)
    // Resource reclamation may free memory; keep it outside the image commit lock.
    OpenXJ380Socket_NotifyProcessImage(OPENXJ380_PROCESS_EXEC, process, old_page_dir);
#endif
    if (old_cmdline != NULL) free(old_cmdline);
    if (old_process_argv != NULL) free_envp(old_process_argv);
    free(old_exe_path);
    if (old_envp != NULL) free_envp(old_envp);
    close_exec_file_descriptors(process);
    vma_manager_exit_cleanup(&old_vma_manager);
    if (!was_vfork) free_page_directory(old_page_dir);

    vfs_close(node);

    free_owned_pointer_queue(old_virt_queue);

    // Keep the published queue object valid for concurrent senders. Detach
    // old messages under its lock and reclaim detached nodes after unlocking.
    // Replacing/destroying this queue here lets a concurrent sender retain a
    // freed queue pointer; freeing a published message before detaching also
    // races with queue consumers.
    lock_queue *ipc_queue = process->ipc_queue;
    spin_lock(&ipc_queue->lock);
    lock_node *old_messages = ipc_queue->head;
    ipc_queue->head = NULL;
    ipc_queue->tail = NULL;
    ipc_queue->rr_cursor = NULL;
    ipc_queue->size = 0;
    spin_unlock(&ipc_queue->lock);
    while (old_messages != NULL)
    {
        lock_node *next = old_messages->next;
        free(old_messages->data);
        free(old_messages);
        old_messages = next;
    }

    free(norm_path);
    free(kpath);
    free_envp(kargv);

    if (current_task->argv != NULL) free_envp(current_task->argv);
    current_task->argv = new_task_argv;
    current_task->argc = kargc;
    new_task_argv = NULL;

    current_task->user_stack     = stack;
    current_task->user_stack_top = stack + BIG_USER_STACK;
    current_task->owns_user_stack = true;
    current_task->main           = e_entry;
    current_task->hasfscr        = false;
    current_task->winnum         = 0;
    current_task->fs             = GET_SEL(4 * 8, SA_RPL3);
    current_task->fs_base        = 0;
    current_task->user_gs_base   = 0;
    // Old-image cleanup is complete. Release only this fork's caller, without
    // consuming another thread's child-exit record or allocating a message.
    vfork_completion_exec(process);
    process_preparation_release(exec_pin);
    close_interrupt;
    __asm__ __volatile__("movq %0, %%fs\n\t" ::"r"(task_user_fs_selector(current_task)));
    write_fsbase(0);
    scheduler_restore_depth(scheduler_depth);
    if (!no_interrupt) open_interrupt;
    if (trace_desktop_exec)
        try_write_serial_fmt("[desktop-exec] stage=user-entry pid=%llu app=%s boot-ms=%llu\n",
                             (unsigned long long)process->pid, image.name, (unsigned long long)(bootNanoTime() / 1000000));
    switch_task_to_user_mode(current_task);
    return (uint64_t)-(EAGAIN);
}

static void close_exec_file_descriptors(pcb_t process)
{
    while (fd_file_handle *handle = fd_detach_matching(process, 0, size_t(-1), true)) fd_retire_handle(handle);
}

static void free_fd_handle_queue(lock_queue *queue)
{
    if (queue == NULL) return;
    while (true)
    {
        fd_file_handle *handle = fd_detach_first(queue);
        if (handle == NULL) break;
        fd_retire_handle(handle);
    }
    queue_destroy(queue);
}

static size_t *alloc_fd_table_ref(void)
{
    size_t *refs = (size_t *)malloc(sizeof(size_t));
    if (refs != NULL) *refs = 1;
    return refs;
}

static void fd_table_ref(pcb_t pcb)
{
    if (pcb == NULL || pcb->file_open_shared_refs == NULL) return;
    __atomic_fetch_add(pcb->file_open_shared_refs, 1, __ATOMIC_SEQ_CST);
}

static bool fd_table_unref(pcb_t pcb)
{
    if (pcb == NULL || pcb->file_open_shared_refs == NULL) return true;
    size_t old = __atomic_fetch_sub(pcb->file_open_shared_refs, 1, __ATOMIC_SEQ_CST);
    if (old <= 1)
    {
        free(pcb->file_open_shared_refs);
        pcb->file_open_shared_refs = NULL;
        return true;
    }
    pcb->file_open_shared_refs = NULL;
    return false;
}

class ForkFileTable
{
    lock_queue *table_ = NULL;
    size_t *references_ = NULL;

public:
    ~ForkFileTable()
    {
        // Every caller restores runtime state before returning. Failed drafts
        // may close files and must not inherit syscall-entry IRQ masking.
        FileIoSyscallScope io(SYS_CLOSE);
        fd_discard_file_table(table_);
        free(references_);
    }
    int prepare(pcb_t source)
    {
        FileIoSyscallScope io(SYS_CLOSE);
        int error = fd_clone_file_table(source, &table_);
        if (error) return error;
        references_ = alloc_fd_table_ref();
        return references_ ? 0 : -ENOMEM;
    }
    lock_queue *take_table() { lock_queue *table = table_; table_ = NULL; return table; }
    size_t *take_references() { size_t *references = references_; references_ = NULL; return references; }
};

static void close_process_file_table(pcb_t pcb)
{
    xnet_process_release(pcb);
    if (pcb == NULL) return;
    lock_queue *file_open = fd_detach_process_table(pcb);
    if (!file_open) return;
    bool close_fd_table = fd_table_unref(pcb);

    if (!close_fd_table) return;

    while (true)
    {
        fd_file_handle *handle = fd_detach_first(file_open);
        if (handle == NULL) break;
        fd_retire_handle(handle);
    }
    queue_destroy(file_open);
}

static void free_owned_pointer_queue(lock_queue *queue)
{
    if (queue == NULL) return;
    while (true)
    {
        void *ptr = queue_dequeue(queue);
        if (ptr == NULL) break;
        free(ptr);
    }
    queue_destroy(queue);
}

static void free_partial_process(pcb_t pcb, bool owns_pagedir)
{
    if (pcb == NULL) return;
    screen_capture_process_exit(pcb);

    if (pcb->parent_task != NULL && pcb->parent_task->child_pcb != NULL && pcb->child_index != (size_t)-1)
        queue_remove_data(pcb->parent_task->child_pcb, pcb);
    if (pcb_group_queue != NULL && pcb->queue_index != (size_t)-1)
        queue_remove_data(pcb_group_queue, pcb);

    // A failed fork may already have appeared in a lazy /proc snapshot.
    // Withdraw it before retiring observers, then wait outside creator locks.
    procfs_on_exit_task(pcb);

    if (pcb->thread_queue) queue_destroy(pcb->thread_queue);
    if (pcb->child_pcb) queue_destroy(pcb->child_pcb);
    if (fd_table_unref(pcb)) free_fd_handle_queue(pcb->file_open);
    free_owned_pointer_queue(pcb->virt_queue);
    free_owned_pointer_queue(pcb->ipc_queue);
    vma_manager_exit_cleanup(&pcb->vma_manager);
    if (owns_pagedir) free_page_directory(pcb->pagedir);
    free_tty(pcb->tty);
    free(pcb->cmdline);
    free_envp(pcb->argv);
    free(pcb->exe_path);
    free(pcb->xtttp_stc);
    vfork_completion_reap(pcb);
    process_release_linux_pids(pcb);
    free(pcb);
}

static void free_fork_task(tcb_t task)
{
    if (task == NULL) return;
    seccomp_filter_unref(task->linux_seccomp);
    task->linux_seccomp = NULL;
    linux_credential_release(task->linux_credential);
    linux_pid_identity_release(task->linux_tid_identity);
    task_fs_release(task);
    if (task->kernel_stack != 0)
        free_frames((uint64_t)virt_to_phys((task->kernel_stack - KERNEL_STACK_SIZE)), KERNEL_STACK_SIZE / PAGE_SIZE);
    if (task->syscall_stack != 0)
        free_frames((uint64_t)virt_to_phys((task->syscall_stack - KERNEL_STACK_SIZE)), KERNEL_STACK_SIZE / PAGE_SIZE);
    free(task);
}

static void init_fork_child_context(tcb_t child, const struct X64_REGS *frame, uint64_t user_stack)
{
    child->context0.rip    = frame->rcx;
    child->context0.rflags = frame->r11;
    child->context0.cs     = frame->cs;
    child->context0.ss     = frame->ss;
    child->context0.es     = frame->es;
    child->context0.ds     = frame->ds;
    child->context0.rax    = 0;
    child->context0.rdi    = frame->rdi;
    child->context0.rsi    = frame->rsi;
    child->context0.rdx    = frame->rdx;
    child->context0.r9     = frame->r9;
    child->context0.r8     = frame->r8;
    child->context0.r10    = frame->r10;
    child->context0.r11    = frame->r11;
    child->context0.r12    = frame->r12;
    child->context0.r13    = frame->r13;
    child->context0.r14    = frame->r14;
    child->context0.r15    = frame->r15;
    child->context0.rbx    = frame->rbx;
    child->context0.rbp    = frame->rbp;
    child->context0.rsp    = user_stack == 0 ? frame->rsp : user_stack;
    child->context0.rcx    = frame->rcx;
}

static void set_child_user_stack_bounds(tcb_t child, tcb_t parent, uint64_t user_stack)
{
    if (child == NULL || parent == NULL) return;

    if (user_stack == 0)
    {
        child->user_stack     = parent->user_stack;
        child->user_stack_top = parent->user_stack_top;
        return;
    }

    uint64_t stack_top = (user_stack + PAGE_SIZE - 1) & PAGE_MASK;
    if (stack_top < user_stack || stack_top < BIG_USER_STACK)
    {
        child->user_stack     = parent->user_stack;
        child->user_stack_top = parent->user_stack_top;
        return;
    }

    child->user_stack     = stack_top - BIG_USER_STACK;
    child->user_stack_top = stack_top;
}

// Both queue locks are held; storage and capacity are already prepared.
static size_t publish_process_node(lock_queue *queue, pcb_t process, lock_node *node)
{
    size_t index = queue->next_index++;
    *node = {process, NULL, queue->tail, index};
    if (queue->tail) queue->tail->next = node;
    else queue->head = node;
    queue->tail = node;
    if (!queue->rr_cursor) queue->rr_cursor = node;
    ++queue->size;
    return index;
}

// Fork prepares a complete private child with the source image pinned. The
// creation lock covers only validation and allocation-free publication.
size_t add_task_preallocated(tcb_t task, lock_node *prepared);

static lock_queue *copy_fork_lazy_queue(lock_queue *source)
{
    // MmOperationScope excludes reservation writers; the parent preparation
    // pin excludes exec/collection. Do not allocate under source->lock.
    if (source == NULL) return NULL;
    lock_queue *copy = queue_init();
    if (copy == NULL) return NULL;
    for (lock_node *entry = source->head; entry; entry = entry->next)
    {
        auto *page = static_cast<mm_virtual_page_t *>(malloc(sizeof(mm_virtual_page_t)));
        if (page == NULL || entry->data == NULL)
        {
            free(page);
            free_owned_pointer_queue(copy);
            return NULL;
        }
        *page = *static_cast<mm_virtual_page_t *>(entry->data);
        if (queue_enqueue_id(copy, page, entry->index) == size_t(-1))
        {
            free(page);
            free_owned_pointer_queue(copy);
            return NULL;
        }
    }
    copy->next_index = source->next_index;
    return copy;
}

class ForkRuntimeScope
{
    bool interrupts;

public:
    ForkRuntimeScope() : interrupts(are_interrupts_enabled())
    {
        if (!no_interrupt) open_interrupt;
    }
    ~ForkRuntimeScope() { restore_runtime_state(0, interrupts); }
    ForkRuntimeScope(const ForkRuntimeScope &) = delete;
    ForkRuntimeScope &operator=(const ForkRuntimeScope &) = delete;
};

static int prepare_linux_user_namespace(tcb_t creator, pcb_t native_identity, LinuxCredential *&result)
{
    if (creator->linux_credential)
        return linux_credential_new_user_namespace(creator->linux_credential, result);
    const auto principal = permissions_linux_session_principal(*native_identity);
    const auto ids = permissions_linux_legacy_ids(*native_identity);
    if (!principal.value || !ids.uid.value) return -EPERM;
    auto *initial = linux_credential_create(linux_legacy_kernel_ids(ids), principal);
    if (!initial) return -ENOMEM;
    int error = linux_credential_new_user_namespace(initial, result);
    linux_credential_release(initial);
    return error;
}

uint64_t process_unshare_user_namespace(uint64_t flags)
{
    if (flags != CLONE_NEWUSER_FLAG) return uint64_t(-EINVAL);
    tcb_t task = get_current_task();
    pcb_t process = task ? task->parent_group : NULL;
    if (!process || !process->linux_abi || task->task_level != TASK_APPLICATION_LEVEL) return uint64_t(-ENOSYS);
    if (scheduler_disable_depth()) return uint64_t(-EDEADLK);
    ForkRuntimeScope runtime;
    KernelOperationScope operation;
    ProcessPreparation *pin = process_preparation_acquire(process);
    if (!pin) return uint64_t(-EAGAIN);
    ProcessPreparationGuard guard(pin);

    // The preparation ticket excludes new threads and exec. Require the
    // single Linux group leader and an exclusive FS context (the implicit
    // CLONE_FS unshare must not affect a peer). We support no other flags.
    if (task_fs_is_restricted(task)) return uint64_t(-EPERM);
    if (!task_fs_is_exclusive(task) || !process->file_open_shared_refs ||
        __atomic_load_n(process->file_open_shared_refs, __ATOMIC_ACQUIRE) != 1 ||
        process->vfork || size_t(linux_thread_tid(task, nullptr)) != process->pid)
        return uint64_t(-EINVAL);
    lock_queue *queue = process->thread_queue;
    bool single = true;
    spin_lock(&queue->lock);
    queue_foreach(queue, node)
    {
        tcb_t other = static_cast<tcb_t>(node->data);
        if (!other || other == task) continue;
        TaskStatus state = __atomic_load_n(&other->status, __ATOMIC_ACQUIRE);
        if (state != DEATH && state != OUT)
        {
            single = false;
            break;
        }
    }
    spin_unlock(&queue->lock);
    if (!single) return uint64_t(-EINVAL);
    LinuxCredential *replacement = NULL;
    int error = prepare_linux_user_namespace(task, process, replacement);
    if (error) return uint64_t(error);
    // Procfs pins or reads the old/new credential under the same lock.
    spin_lock(&queue->lock);
    LinuxCredential *previous = task->linux_credential;
    task->linux_credential = replacement;
    spin_unlock(&queue->lock);
    linux_credential_release(previous);
    return 0;
}

struct ForkProcessDraft
{
    pcb_t process = NULL;
    tcb_t task = NULL;
    ProcessPreparation *pin = NULL;
    lock_node *global_node = NULL, *family_node = NULL, *group_node = NULL, *schedule_node = NULL;
    page_directory_t *parent_directory = NULL;
    int *parent_tid = NULL, *child_tid = NULL;
    int old_parent_tid = 0, old_child_tid = 0;
    VforkCompletion *completion;
    bool owns_directory, pinned = false, group_linked = false, published = false, retained = false;
    bool completion_bound = false;
    bool image_prepared = false, wrote_parent_tid = false, wrote_child_tid = false;

    explicit ForkProcessDraft(bool vfork, VforkCompletion *completion)
        : completion(completion), owns_directory(!vfork) {}
    ForkProcessDraft(const ForkProcessDraft &) = delete;
    ForkProcessDraft &operator=(const ForkProcessDraft &) = delete;

    ~ForkProcessDraft()
    {
        if (retained) return;
        if (published)
        {
            process_preparation_release(pin);
            return;
        }
        if (completion_bound) vfork_completion_unbind(completion, process);
        // Failed publication has withdrawn both process-list links. Undo user
        // stores before releasing either image, including aliased vfork TIDs.
        if (wrote_parent_tid || wrote_child_tid)
        {
            MmOperationScope memory;
            if (wrote_child_tid)
                copy_to_user_pagedir(process->pagedir, child_tid, &old_child_tid, sizeof(old_child_tid));
            if (wrote_parent_tid)
                copy_to_user_pagedir(parent_directory, parent_tid, &old_parent_tid, sizeof(old_parent_tid));
        }
        if (group_linked && !queue_detach_preallocated(process->thread_queue, group_node))
            return; // Retain uncertain linkage rather than freeing a linked TCB.
#if defined(XJ380)
        if (image_prepared)
            OpenXJ380Socket_NotifyProcessImage(OPENXJ380_PROCESS_FORK_ABORT, process, NULL);
#endif
        if (pinned) process_preparation_release(pin);
        else free(pin);
        free_fork_task(task);
        free_partial_process(process, owns_directory);
        free(global_node);
        free(family_node);
        free(group_node);
        free(schedule_node);
    }
};

static uint64_t prepare_fork_process(tcb_t parent_task, const X64_REGS *frame, const X64_REGS *entry,
                                     bool is_vfork, uint64_t user_stack, uint64_t clone_flags,
                                     int *parent_tid, int *child_tid, uint64_t tls, VforkCompletion *completion)
{
    pcb_t parent = parent_task->parent_group;
    const bool new_user = (clone_flags & CLONE_NEWUSER_FLAG) != 0;
    const bool sandbox_trace = new_user && parent && parent->linux_abi && !strcmp(parent->name, "ChatGPT");
    auto trace_failure = [&](const char *stage, int error) -> uint64_t
    {
        if (sandbox_trace)
            try_write_serial_fmt("[codex-sandbox] clone-fail pid=%llu stage=%s error=%d\n",
                                 (unsigned long long)parent->pid, stage, error);
        return uint64_t(error);
    };
    if (clone_flags & CLONE_SUPPORTED_NAMESPACE_FLAGS)
    {
        if (!parent->linux_abi || parent_task->task_level != TASK_APPLICATION_LEVEL)
            return trace_failure("abi-eligibility", -ENOSYS);
        if (new_user && task_fs_is_restricted(parent_task)) return uint64_t(-EPERM);
        // A same-user-namespace PID clone (including a confined zygote)
        // requires authority in that namespace, never in the initial one.
        auto *credential = parent_task->linux_credential;
        if (!new_user && !linux_credential_has_capability(credential, linux_credential_user_namespace(credential),
                                                          LINUX_MAP_ADMIN_CAPABILITY))
            return trace_failure("pid-namespace-authority", -EPERM);
    }
    ProcessPreparation *parent_pin = process_preparation_acquire(parent);
    if (parent_pin == NULL) return trace_failure("parent-preparation", -EAGAIN);
    ProcessPreparationGuard parent_guard(parent_pin);
    if (!parent->child_pcb) return trace_failure("parent-child-list", -EFAULT);
    ForkFileTable files;
    if (!(clone_flags & CLONE_FILES_FLAG))
    {
        int error = files.prepare(parent);
        if (error) return trace_failure("file-table-copy", error);
    }
    ForkProcessDraft draft(is_vfork, completion);
    draft.parent_directory = parent_pin->directory;
    draft.parent_tid = parent_tid;
    draft.child_tid = child_tid;
    draft.process = static_cast<pcb_t>(calloc(1, sizeof(process_control_block)));
    draft.pin = static_cast<ProcessPreparation *>(calloc(1, sizeof(ProcessPreparation)));
    draft.global_node = static_cast<lock_node *>(malloc(sizeof(lock_node)));
    draft.family_node = static_cast<lock_node *>(malloc(sizeof(lock_node)));
    draft.group_node = static_cast<lock_node *>(malloc(sizeof(lock_node)));
    draft.schedule_node = static_cast<lock_node *>(malloc(sizeof(lock_node)));
    pcb_t child = draft.process;
    if (child)
    {
        child->queue_index = child->child_index = size_t(-1);
        child->parent_task = parent;
    }
    if (!child || !draft.pin || !draft.global_node || !draft.family_node || !draft.group_node ||
        !draft.schedule_node) return trace_failure("draft-allocation", -ENOMEM);

    permissions_process_init(child, parent);
    draft.task = alloc_zeroed_tcb();
    tcb_t task = draft.task;
    if (!task) return trace_failure("task-allocation", -ENOMEM);
    child->linux_abi = parent->linux_abi;
    task->parent_group = child;
    task->task_level = TASK_APPLICATION_LEVEL;
    task->status = CREATE;
    int error = task_fs_inherit(task, parent_task, (clone_flags & CLONE_FS_FLAG) != 0);
    if (error) return trace_failure("filesystem-context-copy", error);
    if (new_user)
    {
        // A peer may have narrowed the shared context while we copied it.
        if (task_fs_is_restricted(task)) return uint64_t(-EPERM);
        error = prepare_linux_user_namespace(parent_task, child, task->linux_credential);
        if (sandbox_trace)
        {
            const LinuxAbiIds ids = linux_task_abi_ids(*parent, parent_task->linux_credential);
            LinuxCredential *credential = parent_task->linux_credential;
            try_write_serial_fmt("[codex-sandbox] namespace-credential pid=%llu uid=%u gid=%u session=%u credential=%u scoped=%u error=%d\n",
                                 (unsigned long long)parent->pid, ids.uid.effective, ids.gid.effective,
                                 parent->linux_session_principal != 0, credential != nullptr,
                                 linux_credential_user_namespace(credential) != nullptr, error);
        }
        if (error) return trace_failure("user-namespace-credential", error);
    }
    else
    {
        LinuxCredential *credential = parent_task->linux_credential;
        if (!linux_credential_retain(credential)) return uint64_t(-EOVERFLOW);
        task->linux_credential = credential;
    }

    child->pid = alloc_pid();
    child->linux_net_scope = parent->linux_net_scope;
    if (clone_flags & CLONE_NEWNET_FLAG)
    {
        error = linux_net_scope_reserve(child->linux_net_scope);
        if (error) return trace_failure("network-scope", error);
    }
    auto *parent_scope = linux_process_scope(parent);
    error = (clone_flags & CLONE_NEWPID_FLAG) ?
        linux_pid_namespace_create(parent_scope, child->pid, child->linux_pid_identity) :
        linux_pid_identity_reserve(parent_scope, child->pid, child->linux_pid_identity);
    if (error) return trace_failure("pid-identity", error);
    if (!process_inherit_identity(child, parent)) return trace_failure("group-session-identity", -EOVERFLOW);
    const int parent_view = linux_process_pid(child, parent_scope);
    const int child_view = linux_process_pid(child, linux_process_scope(child));
    strcpy(child->name, parent->name);
    child->task_level = TASK_APPLICATION_LEVEL;
    child->status = START;
    child->vfork = is_vfork;
    child->ppid = parent->pid;
    if (!child->linux_abi) child->umask = task_fs_umask(parent_task);
    child->notify_pcor_pipe_read_fd = child->notify_pcor_pipe_write_fd = -1;
    signal_fork_process(child, parent);
    child->load_start = parent->load_start;
    child->aux_phdr = parent->aux_phdr;
    child->aux_phent = parent->aux_phent;
    child->aux_phnum = parent->aux_phnum;
    child->aux_base = parent->aux_base;
    child->aux_entry = parent->aux_entry;
    child->aux_execfn = parent->aux_execfn;
    child->elf_size = parent->elf_size;
    {
        // Keep the page tables, VMA list, lazy reservations and allocation
        // cursors in one snapshot. Allocation/copy can be preempted throughout.
        MmOperationScope memory;
        const bool trace_desktop_fork = !is_vfork && !strcmp(parent->name, "ChatGPT");
        const uint64_t before = trace_desktop_fork ? bootNanoTime() : 0;
        child->pagedir = is_vfork ? parent_pin->directory : clone_pinned_user_directory(parent_pin->directory);
        if (trace_desktop_fork)
        {
            const uint64_t now = bootNanoTime();
            try_write_serial_fmt("[desktop-fork] parent=%llu child=%llu page-copy-ms=%llu boot-ms=%llu ok=%u\n",
                                 (unsigned long long)parent->pid, (unsigned long long)child->pid,
                                 (unsigned long long)((now - before) / 1000000), (unsigned long long)(now / 1000000),
                                 child->pagedir != nullptr);
        }
        if (!child->pagedir || !vma_manager_clone(&parent->vma_manager, &child->vma_manager))
            return uint64_t(-ENOMEM);
        child->virt_queue = copy_fork_lazy_queue(parent->virt_queue);
        if (!child->virt_queue) return uint64_t(-ENOMEM);
        child->brk_start = parent->brk_start;
        child->brk_end = parent->brk_end;
        child->brk_current = parent->brk_current;
        child->mmap_start = parent->mmap_start;
        child->linux_rlimit_data_current = parent->linux_rlimit_data_current;
        child->linux_rlimit_data_max = parent->linux_rlimit_data_max;
        child->linux_rlimit_data_initialized = parent->linux_rlimit_data_initialized;
    }
    child->cmdline = strdup(parent->cmdline ? parent->cmdline : "");
    child->argv = copy_kernel_string_vector_owned(parent->argv, parent->argc);
    child->argc = parent->argc;
    child->exe_path = parent->exe_path ? strdup(parent->exe_path) : NULL;
    child->thread_queue = queue_init();
    child->child_pcb = queue_init();
    if (clone_flags & CLONE_FILES_FLAG)
    {
        child->file_open = parent->file_open;
        child->file_open_shared_refs = parent->file_open_shared_refs;
        fd_table_ref(child);
    }
    else
    {
        child->file_open = files.take_table();
        child->file_open_shared_refs = files.take_references();
    }
    child->ipc_queue = queue_init();
    child->tty = alloc_default_tty();
    child->xtttp_stc = static_cast<xtttp_dtt *>(calloc(1, sizeof(xtttp_dtt)));
    if (!child->cmdline || (parent->argc && !child->argv) || (parent->exe_path && !child->exe_path) ||
        !child->thread_queue || !child->child_pcb || !child->file_open || !child->file_open_shared_refs ||
        !child->ipc_queue || !child->tty || !child->xtttp_stc) return uint64_t(-ENOMEM);

    task->cpu_id = get_current_cpu()->processor_id;
    set_child_user_stack_bounds(task, parent_task, user_stack);
    uint64_t physical = alloc_frames(KERNEL_STACK_SIZE / PAGE_SIZE);
    if (!physical) return uint64_t(-ENOMEM);
    task->kernel_stack = uint64_t(phys_to_virt(physical)) + KERNEL_STACK_SIZE;
    physical = alloc_frames(KERNEL_STACK_SIZE / PAGE_SIZE);
    if (!physical) return uint64_t(-ENOMEM);
    task->syscall_stack = uint64_t(phys_to_virt(physical)) + KERNEL_STACK_SIZE;
    task->main = parent_task->main;
    task->user_info = &child->permission_user;
    strcpy(task->name, parent_task->name);
    init_fork_child_context(task, frame, user_stack);
    // The original syscall-entry FPU image remains on the parent's stack even
    // if timer preemption refreshes its TCB with a kernel-mode context.
    memcpy(&task->fpu_context, syscall_entry_fpu(entry), sizeof(task->fpu_context));
    memcpy(task->actions, parent_task->actions, sizeof(task->actions));
    task->blocked = parent_task->blocked;
    task->linux_no_new_privs = __atomic_load_n(&parent_task->linux_no_new_privs, __ATOMIC_ACQUIRE);
    task->linux_seccomp = parent_task->linux_seccomp;
    task->linux_seccomp_filters = __atomic_load_n(&parent_task->linux_seccomp_filters, __ATOMIC_ACQUIRE);
    seccomp_filter_ref(task->linux_seccomp);
    const bool set_tls = (clone_flags & CLONE_SETTLS_FLAG) != 0;
    task->fs = set_tls ? 0 : parent_task->fs;
    task->fs_base = set_tls ? tls : parent_task->fs_base;
    task->user_gs_base = parent_task->user_gs_base;
    task->tid = child->pid;
    {
        MmOperationScope memory;
        if (clone_flags & CLONE_PARENT_SETTID_FLAG)
        {
            if (!copy_from_user_pagedir(parent_pin->directory, &draft.old_parent_tid, parent_tid, sizeof(parent_view)) ||
                !copy_to_user_pagedir(parent_pin->directory, parent_tid, &parent_view, sizeof(parent_view)))
                return uint64_t(-EFAULT);
            draft.wrote_parent_tid = true;
        }
        if (clone_flags & CLONE_CHILD_SETTID_FLAG)
        {
            if (!copy_from_user_pagedir(child->pagedir, &draft.old_child_tid, child_tid, sizeof(child_view)) ||
                !copy_to_user_pagedir(child->pagedir, child_tid, &child_view, sizeof(child_view)))
                return uint64_t(-EFAULT);
            draft.wrote_child_tid = true;
        }
    }
    if (clone_flags & CLONE_CHILD_CLEARTID_FLAG)
    {
        task->clear_child_tid = uint64_t(child_tid);
        task->tid_directory = child->pagedir;
    }
    task->group_index = queue_enqueue_preallocated(child->thread_queue, task, draft.group_node, NULL, NULL);
    if (task->group_index == size_t(-1)) return uint64_t(-EOVERFLOW);
    draft.group_linked = true;
#if defined(XJ380)
    int image_result = OpenXJ380Socket_NotifyProcessImage(OPENXJ380_PROCESS_FORK, parent, child);
    if (image_result < 0) return uint64_t(image_result);
    draft.image_prepared = true;
#endif
    screen_capture_process_inherit(parent, child);

    error = vfork_completion_bind(completion, child);
    if (error) return uint64_t(error);
    draft.completion_bound = completion != NULL;
    spin_lock(&create_thread_lock);
    spin_lock(&pcb_group_queue->lock);
    spin_lock(&parent->child_pcb->lock);
    if (!linux_pid_namespace_accepts_tasks(linux_process_scope(child)))
        error = -ENOMEM;
    else if (parent->pagedir != parent_pin->directory || parent->status == DEATH || parent->status == OUT ||
        parent->status == ZOMBIE || process_termination_requested(parent) ||
        __atomic_load_n(&parent->fd_cleanup_state, __ATOMIC_ACQUIRE) != 0)
        error = -ESRCH;
    else if (pcb_group_queue->next_index == size_t(-1) || parent->child_pcb->next_index == size_t(-1))
        error = -EOVERFLOW;
    else
    {
        preparation_link(draft.pin, child, true);
        draft.pinned = true;
        child->child_index = publish_process_node(parent->child_pcb, child, draft.family_node);
        child->queue_index = publish_process_node(pcb_group_queue, child, draft.global_node);
    }
    spin_unlock(&parent->child_pcb->lock);
    spin_unlock(&pcb_group_queue->lock);
    if (!error)
    {
        if (add_task_preallocated(task, draft.schedule_node) == size_t(-1))
        {
            bool family_detached = queue_detach_preallocated(parent->child_pcb, draft.family_node);
            bool global_detached = queue_detach_preallocated(pcb_group_queue, draft.global_node);
            if (family_detached) child->child_index = size_t(-1);
            if (global_detached) child->queue_index = size_t(-1);
            draft.retained = !family_detached || !global_detached;
            error = draft.retained ? -EIO : -EAGAIN;
        }
        else
            draft.published = true; // Never dereference the runnable TCB again.
    }
    spin_unlock(&create_thread_lock);
    if (draft.retained)
    {
        spin_lock(&preparation_lock);
        draft.pin->cleaning = true;
        draft.pin->owner = NULL;
        spin_unlock(&preparation_lock);
        kill_proc_deferred(child, -EIO);
    }
    if (error) return uint64_t(error);
    // The construction pin protects the PCB and excludes exec while procfs
    // observes it. The cached parent-visible PID survives immediate child exit/collection.
    procfs_on_new_task(child);
    return static_cast<uint64_t>(parent_view);
}

uint64_t process_fork(struct X64_REGS *reg, bool is_vfork, uint64_t user_stack, uint64_t clone_flags,
                      int *parent_tid, int *child_tid, uint64_t tls)
{
    if (reg == NULL) return uint64_t(-EINVAL);
    if (int error = clone_namespace_flags_error(clone_flags, is_vfork)) return uint64_t(error);
    if (scheduler_disable_depth()) return uint64_t(-EDEADLK);
    tcb_t parent_task = get_current_task();
    if (!parent_task || !parent_task->parent_group) return uint64_t(-EFAULT);
    if ((clone_flags & CLONE_PARENT_SETTID_FLAG) && !parent_tid) return uint64_t(-EFAULT);
    if ((clone_flags & (CLONE_CHILD_SETTID_FLAG | CLONE_CHILD_CLEARTID_FLAG)) && !child_tid)
        return uint64_t(-EFAULT);
    if (!clone_tls_is_valid(clone_flags, tls)) return uint64_t(-EINVAL);

    X64_REGS frame = *reg;
    parent_task->user_gs_base = read_gsbase();
    uint64_t fs_base = read_fsbase();
    if (fs_base || !parent_task->fs_base) parent_task->fs_base = fs_base;
    ForkRuntimeScope runtime;
    KernelOperationScope operation;
    VforkCompletionScope completion(is_vfork);
    if (!completion.valid()) return uint64_t(-ENOMEM);
    uint64_t pid = prepare_fork_process(parent_task, &frame, reg, is_vfork, user_stack, clone_flags,
                                        parent_tid, child_tid, tls, completion.get());
    if (int64_t(pid) < 0) return pid;
    write_serial_fmt("FORK PID: %d\n", pid);
    if (!is_vfork) return pid;

    // Both preparations have been released. The private completion owns no
    // borrowed child pointer; its owner unwinds on protected cancellation.
    int status = vfork_completion_wait(completion.get());
    return status ? uint64_t(status) : pid;
}

size_t create_kernel_thread(void *_start, void *args, char *name, pcb_t pcb)
{
    bool is_sti                = are_interrupts_enabled();
    uint64_t scheduler_depth = scheduler_disable_depth();
    if (!no_interrupt) open_interrupt;

    spin_lock(&create_thread_lock);
    close_interrupt;
    disable_scheduler();
    pcb_t target_group = pcb == NULL ? kernel_group : pcb;
    if (_start == NULL || name == NULL || target_group == NULL || target_group->thread_queue == NULL)
    {
        spin_unlock(&create_thread_lock);
        restore_runtime_state(scheduler_depth, is_sti);
        return (size_t)-EINVAL;
    }
    if (linux_process_scope(target_group))
    {
        spin_unlock(&create_thread_lock);
        restore_runtime_state(scheduler_depth, is_sti);
        return (size_t)-EPERM;
    }

    tcb_t new_task = alloc_zeroed_tcb();
    if (new_task == NULL)
    {
        spin_unlock(&create_thread_lock);
        restore_runtime_state(scheduler_depth, is_sti);
        return (size_t)-ENOMEM;
    }

    new_task->task_level = TASK_KERNEL_LEVEL;
    new_task->cpu_id     = get_current_cpu()->processor_id;
    strncpy(new_task->name, name, sizeof(new_task->name) - 1);
    new_task->parent_group = target_group;

    uint64_t kernel_stack_phys = alloc_frames(KERNEL_STACK_SIZE / PAGE_SIZE);
    if (kernel_stack_phys == 0)
    {
        free(new_task);
        spin_unlock(&create_thread_lock);
        restore_runtime_state(scheduler_depth, is_sti);
        return (size_t)-ENOMEM;
    }
    uint64_t kernel_stack     = (uint64_t)phys_to_virt(kernel_stack_phys);
    new_task->context0.rflags = 0x202;
    new_task->context0.rip    = (uint64_t)_start;
    new_task->context0.rsp    = kernel_stack + KERNEL_STACK_SIZE; // 璁剧疆涓婁笅鏂?
    new_task->kernel_stack    = kernel_stack + KERNEL_STACK_SIZE; // 鏍?6瀛楄妭瀵归綈
    new_task->context0.cs     = 0x8;
    new_task->context0.ss     = 0x10;
    new_task->context0.es     = 0x10;
    new_task->context0.ds     = 0x10;
    new_task->fs              = 0x10;
    new_task->status          = CREATE;
    new_task->main            = (uint64_t)_start;
    initialize_fpu_context(&new_task->fpu_context);

    new_task->winnum  = 0;
    new_task->hasfscr = false;

    new_task->user_info = &root_user;

    uint64_t *stack_top = (uint64_t *)new_task->kernel_stack;
    PUSH_STACK(stack_top, 0);
    PUSH_STACK(stack_top, 0);
    PUSH_STACK(stack_top, (uint64_t)process_exit);
    new_task->context0.rsp = (uint64_t)stack_top;
    new_task->context0.rdi = (uint64_t)args; // first argument in rdi

    new_task->fs_base = (uint64_t)new_task;

    new_task->str_cwd = "/";
    new_task->cwd     = rootdir;
    new_task->window_count = 0;

    new_task->group_index = queue_enqueue(target_group->thread_queue, new_task);
    if (new_task->group_index == (size_t)-1)
    {
        free_frames(kernel_stack_phys, KERNEL_STACK_SIZE / PAGE_SIZE);
        free(new_task);
        spin_unlock(&create_thread_lock);
        restore_runtime_state(scheduler_depth, is_sti);
        return (size_t)-ENOMEM;
    }
    new_task->tid = alloc_tid();

    add_task(new_task);
    spin_unlock(&create_thread_lock);
    restore_runtime_state(scheduler_depth, is_sti);
    return new_task->tid;
}


size_t add_task_preallocated(tcb_t task, lock_node *prepared);

static void cleanup_thread_draft(ProcessPreparation *pin)
{
    tcb_t task = pin->draft;
    vfs_node_t cwd_node = pin->opened_cwd;
    char *cwd = pin->cwd;
    char **arguments = pin->arguments;
    lock_node *group_node = pin->group_node, *schedule_node = pin->schedule_node;
    // Withdraw ownership before interruptible cleanup. A killed cleanup owner
    // cannot make the reaper repeat frees already performed on this stack.
    pin->draft = NULL;
    pin->opened_cwd = NULL;
    pin->cwd = NULL;
    pin->arguments = NULL;
    pin->group_node = pin->schedule_node = NULL;
    if (task)
    {
        if (task->owns_user_stack) free_user_stack_mapping(task);
        if (task->syscall_stack)
            free_frames((uint64_t)virt_to_phys(task->syscall_stack - KERNEL_STACK_SIZE),
                        KERNEL_STACK_SIZE / PAGE_SIZE);
        if (task->kernel_stack)
            free_frames((uint64_t)virt_to_phys(task->kernel_stack - KERNEL_STACK_SIZE),
                        KERNEL_STACK_SIZE / PAGE_SIZE);
        seccomp_filter_unref(task->linux_seccomp);
        task->linux_seccomp = NULL;
        linux_credential_release(task->linux_credential);
        linux_pid_identity_release(task->linux_tid_identity);
        task_fs_release(task);
        free(task);
    }
    if (cwd_node) vfs_close(cwd_node);
    free(cwd);
    free_envp(arguments);
    free(group_node);
    free(schedule_node);
}

static size_t prepare_application_thread(void *entry, void *arguments, int argc, char *name,
                                         pcb_t process, char *cwd, bool message, uint64_t argument,
                                         const ThreadCloneState *clone = nullptr)
{
    bool was_interrupt_enabled = are_interrupts_enabled();
    uint64_t scheduler_depth = scheduler_disable_depth();
    // A nonzero inherited depth is a precondition failure: ownership of cwd
    // and arguments has not transferred. The caller must restore its scope
    // before disposing them; freeing here would violate allocator invariants.
    if (scheduler_depth) return (size_t)-EWOULDBLOCK;
    if (!no_interrupt) open_interrupt;
    tcb_t creator = get_current_task();
    pcb_t origin = creator ? creator->parent_group : NULL;
    bool denied = !clone && (native_launch_task_is_restricted(creator) || linux_process_scope(process) ||
                            linux_process_scope(origin) || linux_process_net_scope(process) ||
                            linux_process_net_scope(origin));
    ProcessPreparation *pin = !denied && entry && name && (cwd || clone) ? process_preparation_acquire(process) : NULL;
    if (!pin)
    {
        free(cwd);
        free_envp(static_cast<char **>(arguments));
        restore_runtime_state(scheduler_depth, was_interrupt_enabled);
        return denied ? (size_t)-EPERM : (size_t)-EINVAL;
    }
    if (pin->draft || pin->cwd || pin->arguments)
    {
        free(cwd);
        free_envp(static_cast<char **>(arguments));
        process_preparation_release(pin);
        restore_runtime_state(scheduler_depth, was_interrupt_enabled);
        return (size_t)-EBUSY;
    }
    pin->cwd = cwd;
    pin->arguments = static_cast<char **>(arguments);
    pin->draft = alloc_zeroed_tcb();
    pin->group_node = static_cast<lock_node *>(malloc(sizeof(lock_node)));
    pin->schedule_node = static_cast<lock_node *>(malloc(sizeof(lock_node)));
    int error = !pin->draft || !pin->group_node || !pin->schedule_node ? -ENOMEM : 0;
    tcb_t task = pin->draft;
    if (!error && clone)
    {
        LinuxCredential *credential = creator->linux_credential;
        if (!linux_credential_retain(credential)) error = -EOVERFLOW;
        else task->linux_credential = credential;
    }
    if (!error)
    {
        task->parent_group = process;
        task->task_level = TASK_APPLICATION_LEVEL;
        task->status = CREATE;
        strncpy(task->name, name, sizeof(task->name) - 1);
        if (clone) error = task_fs_inherit(task, creator, true);
        else
        {
            pin->opened_cwd = vfs_open(cwd);
            error = pin->opened_cwd ? task_fs_initialize(task, pin->opened_cwd) : -ENOENT;
            if (!error)
            {
                vfs_node_t opened_cwd = pin->opened_cwd;
                pin->opened_cwd = nullptr;
                vfs_close(opened_cwd); // The draft now holds a separate pin.
            }
        }
    }
    if (!error)
    {
        uint64_t stack = alloc_frames(KERNEL_STACK_SIZE / PAGE_SIZE);
        if (!stack) error = -ENOMEM;
        else task->kernel_stack = (uint64_t)phys_to_virt(stack) + KERNEL_STACK_SIZE;
    }
    if (!error)
    {
        uint64_t stack = alloc_frames(KERNEL_STACK_SIZE / PAGE_SIZE);
        if (!stack) error = -ENOMEM;
        else task->syscall_stack = (uint64_t)phys_to_virt(stack) + KERNEL_STACK_SIZE;
    }
    if (!error && !clone)
    {
        task->user_stack = page_reserve_process_user_range(process, BIG_USER_STACK);
        if (!task->user_stack) error = -ENOMEM;
        else
        {
            task->user_stack_top = task->user_stack + BIG_USER_STACK;
            task->owns_user_stack = true;
        }
    }
    if (!error && message && !ensure_message_entry_stub(pin->directory)) error = -ENOMEM;
    size_t tid = 0;
    size_t result_tid = 0;
    if (!error)
    {
        uint64_t trampoline = message ? (uint64_t)jump_to_message : (uint64_t)switch_to_user_mode;
        auto *top = reinterpret_cast<uint64_t *>(task->kernel_stack);
        *--top = 0;
        *--top = 0;
        *--top = trampoline;
        task->context0.rflags = 0x202;
        task->context0.rip = trampoline;
        task->context0.rsp = reinterpret_cast<uint64_t>(top);
        task->context0.cs = 8;
        task->context0.ss = task->context0.es = task->context0.ds = 0x10;
        task->context0.rdi = argument;
        task->main = reinterpret_cast<uint64_t>(entry);
        task->argv = static_cast<char **>(arguments);
        task->argc = argc;
        task->user_info = &process->permission_user;
        task->eevdf_slice = message ? 0 : 1000000ULL;
        if (message && creator && creator->parent_group == process)
        {
            task->fs = creator->fs;
            task->fs_base = creator->fs_base;
        }
        else if (message) task->fs_base = reinterpret_cast<uint64_t>(task);
        if (clone)
        {
            prepare_clone_context(task, clone, creator);
            memcpy(&task->fpu_context, &clone->user_fpu, sizeof(task->fpu_context));
        }
        else initialize_fpu_context(&task->fpu_context);
        tid = alloc_tid();
        task->tid = tid;
        result_tid = tid;
        if (tid == size_t(-1)) error = -EOVERFLOW;
    }
    bool wrote_parent_tid = false, wrote_child_tid = false;
    if (!error && clone)
    {
        auto *scope = linux_process_scope(process);
        error = linux_pid_identity_reserve(scope, tid, task->linux_tid_identity);
        int value = linux_thread_tid(task, scope);
        result_tid = static_cast<size_t>(value);
        if (!error && (clone->flags & CLONE_PARENT_SETTID_FLAG))
        {
            wrote_parent_tid = copy_to_user_pagedir(pin->directory, clone->parent_tid, &value, sizeof(value));
            if (!wrote_parent_tid) error = -EFAULT;
        }
        if (!error && (clone->flags & CLONE_CHILD_SETTID_FLAG))
        {
            wrote_child_tid = copy_to_user_pagedir(pin->directory, clone->child_tid, &value, sizeof(value));
            if (!wrote_child_tid) error = -EFAULT;
        }
        if (!error && (clone->flags & CLONE_CHILD_CLEARTID_FLAG))
        {
            task->clear_child_tid = (uint64_t)clone->child_tid;
            task->tid_directory = pin->directory;
        }
    }
    if (!error)
    {
        spin_lock(&create_thread_lock);
        if (!linux_pid_namespace_accepts_tasks(linux_process_scope(process)))
            error = -ENOMEM;
        else if (process->pagedir != pin->directory || process->status == DEATH || process->status == OUT ||
            process->status == ZOMBIE || process_termination_requested(process) ||
            __atomic_load_n(&process->fd_cleanup_state, __ATOMIC_ACQUIRE) != 0)
            error = -ESRCH;
        else
        {
            size_t index = queue_enqueue_preallocated(process->thread_queue, task, pin->group_node, NULL, NULL);
            if (index == size_t(-1)) error = -EOVERFLOW;
            else
            {
                task->group_index = index;
                if (add_task_preallocated(task, pin->schedule_node) == size_t(-1))
                {
                    if (!queue_detach_preallocated(process->thread_queue, pin->group_node))
                    {
                        // Retain uncertain linkage instead of freeing a linked TCB.
                        spin_lock(&preparation_lock);
                        pin->cleaning = true;
                        pin->owner = NULL;
                        spin_unlock(&preparation_lock);
                        spin_unlock(&create_thread_lock);
                        restore_runtime_state(scheduler_depth, was_interrupt_enabled);
                        return (size_t)-EIO;
                    }
                    error = -EAGAIN;
                }
                else
                {
                    // Another CPU can already run/exit the TCB. Clear private
                    // ownership without dereferencing that published TCB again.
                    pin->draft = NULL;
                    pin->group_node = pin->schedule_node = NULL;
                    pin->cwd = NULL;
                    pin->arguments = NULL;
                }
            }
        }
        spin_unlock(&create_thread_lock);
    }
    if (error)
    {
        if (clone)
        {
            int zero = 0;
            if (wrote_parent_tid) copy_to_user_pagedir(pin->directory, clone->parent_tid, &zero, sizeof(zero));
            if (wrote_child_tid) copy_to_user_pagedir(pin->directory, clone->child_tid, &zero, sizeof(zero));
        }
        cleanup_thread_draft(pin);
    }
    else
    {
        free(cwd);
        if (!message && !clone) procfs_on_new_task(process);
    }
    process_preparation_release(pin);
    restore_runtime_state(scheduler_depth, was_interrupt_enabled);
    return error ? size_t(error) : result_tid;
}

size_t create_user_thread(void *entry, void *arguments, int argc, char *name, pcb_t process, char *cwd)
{
    return prepare_application_thread(entry, arguments, argc, name, process, cwd, false, 0);
}

size_t create_message_thread(void *entry, char *name, pcb_t process, char *cwd, uint64_t argument)
{
    return prepare_application_thread(entry, NULL, 0, name, process, cwd, true, argument);
}

pcb_t create_process_group(const char *name, pcb_t parent, page_directory_t *directory, char *cmdline)
{
    return create_process_group_with_credentials(name, parent, directory, cmdline, XPCS_SESSION);
}

pcb_t create_process_group_with_credentials(const char *name, pcb_t parent, page_directory_t *directory,
                                           char *cmdline, ProcessCredentialSource source)
{
    ProcessPreparation *pin = NULL;
    pcb_t process = create_process_group_prepared(name, parent, directory, cmdline, source, &pin);
    process_preparation_release(pin);
    return process;
}


pcb_t create_process_group_prepared(const char *name, pcb_t parent, page_directory_t *directory,
                                     char *cmdline, ProcessCredentialSource source, ProcessPreparation **out_pin)
{
    if (!out_pin) return NULL;
    *out_pin = NULL;
    pcb_t parent_group = parent ? parent : kernel_group;
    ProcessPreparation *parent_pin = parent_group == kernel_group ? NULL : process_preparation_acquire(parent_group);
    if (!parent_group || (parent_group != kernel_group && !parent_pin)) return NULL;
    if (linux_process_scope(parent_group) || linux_process_net_scope(parent_group))
    {
        process_preparation_release(parent_pin);
        return NULL;
    }
    auto *pcb = static_cast<pcb_t>(calloc(1, sizeof(struct process_control_block)));
    auto *pin = static_cast<ProcessPreparation *>(calloc(1, sizeof(ProcessPreparation)));
    auto *global_node = static_cast<lock_node *>(malloc(sizeof(lock_node)));
    auto *family_node = static_cast<lock_node *>(malloc(sizeof(lock_node)));
    bool global_linked = false, pinned = false, identity_prepared = false;
    if (pcb)
    {
        pcb->queue_index = pcb->child_index = size_t(-1);
        pcb->parent_task = parent_group;
        pcb->pagedir = directory ? directory : get_kernel_pagedir();
        pcb->pid = alloc_pid();
        identity_prepared = process_inherit_identity(pcb, parent_group);
        pcb->ppid = parent_group->pid;
        pcb->status = START;
        pcb->task_level = TASK_APPLICATION_LEVEL;
        pcb->notify_pcor_pipe_read_fd = pcb->notify_pcor_pipe_write_fd = -1;
        strncpy(pcb->name, name ? name : "", sizeof(pcb->name) - 1);
        permissions_process_init(pcb, parent, source);
        pcb->thread_queue = queue_init();
        pcb->child_pcb = queue_init();
        pcb->file_open = queue_init();
        pcb->file_open_shared_refs = alloc_fd_table_ref();
        pcb->virt_queue = queue_init();
        pcb->ipc_queue = queue_init();
        pcb->tty = alloc_default_tty();
        UserInfo *user = &pcb->permission_user;
        if (source == XPCS_INHERIT && parent)
        {
            pcb->envp = parent->envp ? copy_envp(parent->envp) :
                environment_for_user(user->name, &pcb->envc);
            if (parent->envp) pcb->envc = envp_length(pcb->envp);
        }
        else
        {
            pcb->envp = environment_for_user(user->name, &pcb->envc);
        }
        pcb->cmdline = strdup(cmdline ? cmdline : "");
        pcb->xtttp_stc = static_cast<xtttp_dtt *>(calloc(1, sizeof(xtttp_dtt)));
        pcb->brk_start = USER_BRK_START;
        pcb->brk_end = USER_BRK_END;
        pcb->brk_current = pcb->brk_start;
        pcb->mmap_start = USER_MMAP_START;
    }
    bool ready = identity_prepared && pin && global_node && family_node && parent_group->child_pcb &&
                 pcb->thread_queue && pcb->child_pcb && pcb->file_open && pcb->file_open_shared_refs &&
                 pcb->virt_queue && pcb->ipc_queue && pcb->tty && pcb->envp && pcb->cmdline && pcb->xtttp_stc;
    if (ready)
    {
        // Complete every field before public lists can name this child. Its
        // construction pin precedes both publications, including rollback.
        spin_lock(&create_thread_lock);
        spin_lock(&pcb_group_queue->lock);
        spin_lock(&parent_group->child_pcb->lock);
        if (parent_group->status != DEATH && parent_group->status != OUT && parent_group->status != ZOMBIE &&
            pcb_group_queue->next_index != size_t(-1) && parent_group->child_pcb->next_index != size_t(-1))
        {
            preparation_link(pin, pcb, true);
            pinned = true;
            pcb->child_index = publish_process_node(parent_group->child_pcb, pcb, family_node);
            pcb->queue_index = publish_process_node(pcb_group_queue, pcb, global_node);
            global_linked = true;
        }
        spin_unlock(&parent_group->child_pcb->lock);
        spin_unlock(&pcb_group_queue->lock);
        spin_unlock(&create_thread_lock);
    }
    if (global_linked)
    {
        process_preparation_release(parent_pin);
        *out_pin = pin;
        return pcb;
    }
    if (pinned) process_preparation_release(pin);
    else free(pin);
    free(global_node);
    free(family_node);
    if (pcb)
    {
        free_envp(pcb->envp);
        pcb->envp = NULL;
        free_partial_process(pcb, false);
    }
    process_preparation_release(parent_pin);
    return NULL;
}

extern "C" uint64_t switch_to_kernel_stack()
{
    return get_current_task()->syscall_stack;
}

bool       smp_scheduler_lock = true;
extern volatile int scheduler_is_ready;

void process_setup()
{
    pcb_group_queue     = queue_init();
    pcb_t kernel_pcb    = (pcb_t)calloc(1, sizeof(struct process_control_block));
    kernel_pcb->pid     = alloc_pid();
    kernel_pcb->pagedir = get_kernel_pagedir();
    strcpy(kernel_pcb->name, "XSK System");
    kernel_pcb->parent_task  = kernel_pcb;
    kernel_pcb->status       = RUNNING;
    kernel_pcb->queue_index  = queue_enqueue(pcb_group_queue, kernel_pcb);
    kernel_pcb->thread_queue = queue_init();
    kernel_pcb->child_pcb    = queue_init();
    kernel_pcb->xtttp_stc    = (xtttp_dtt *)calloc(1,sizeof(xtttp_dtt));
    kernel_pcb->file_open    = queue_init();
    kernel_pcb->file_open_shared_refs = alloc_fd_table_ref();
    kernel_pcb->virt_queue   = queue_init();
    kernel_pcb->ipc_queue    = queue_init();
    kernel_pcb->mmap_start   = USER_MMAP_START;

    kernel_pcb->child_index = 0;

    kernel_group = kernel_pcb;

    smp_scheduler_lock = false;
    __atomic_fetch_add(&scheduler_is_ready, 1, __ATOMIC_RELEASE);

    write_serial_fmt("Setup process <%s> PID:%zu\n", kernel_pcb->name, kernel_pcb->pid);
}
EXPORT_SYMBOL(create_kernel_thread);
