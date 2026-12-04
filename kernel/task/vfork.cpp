// SPDX-License-Identifier: Apache-2.0
#include <task/vfork.h>
#include <task/pcb.h>
#include <task/futex.h>
#include <task/scheduler.h>
#include <task/termination.h>
#include <syscall/signal.h>
#include <cpu/lock.h>
#include <mm/heap.h>
#include <errno.h>

namespace
{
struct DirectoryBorrow
{
    page_directory_t *directory;
    size_t references;
    bool retired;
    DirectoryBorrow *next;
};

static spin_t completion_lock = SPIN_INIT;
static DirectoryBorrow *borrowed_directories;
}

struct VforkCompletion
{
    process_control_block *child;
    size_t child_pid;
    tcb_t owner;
    DirectoryBorrow *borrow;
    VforkCompletion *next;
    uint32_t references, completed;
    bool claimed;
};

namespace
{
static VforkCompletion *completions;

static DirectoryBorrow *release_directory_borrow_locked(DirectoryBorrow *borrow)
{
    if (--borrow->references != 0) return nullptr;
    DirectoryBorrow **entry = &borrowed_directories;
    while (*entry != borrow) entry = &(*entry)->next;
    *entry = borrow->next;
    return borrow;
}

static void release_completion(VforkCompletion *completion)
{
    if (__atomic_sub_fetch(&completion->references, 1U, __ATOMIC_ACQ_REL) == 0) free(completion);
}

// All allocation/free, futex notification and directory destruction happen
// outside this metadata gate. Neither the parent nor wait4 consumes messages.
static void finish_child(process_control_block *child, bool detach)
{
    if (!child) return;
    VforkCompletion *completion = nullptr;
    DirectoryBorrow *retired = nullptr;
    bool notify = false;
    spin_lock(&completion_lock);
    VforkCompletion **link = &completions;
    while (*link && ((*link)->child != child || (*link)->child_pid != child->pid)) link = &(*link)->next;
    completion = *link;
    if (completion)
    {
        if (!completion->claimed)
        {
            completion->claimed = true;
            notify = true;
        }
        if (detach)
        {
            // Transfer the registry's child reference to this notifier.
            *link = completion->next;
            completion->next = nullptr;
            retired = release_directory_borrow_locked(completion->borrow);
            completion->borrow = nullptr;
        }
        else if (notify)
            __atomic_add_fetch(&completion->references, 1U, __ATOMIC_RELAXED);
        else
            completion = nullptr;
    }
    spin_unlock(&completion_lock);
    if (!completion) return;
    // The notifier's independent reference keeps this word valid even when
    // the parent sees completion and disposes its owner before wake returns.
    if (notify) futex_notify_kernel(&completion->completed);
    if (retired)
    {
        if (retired->retired) free_page_directory(retired->directory);
        free(retired);
    }
    release_completion(completion);
}
}

VforkCompletion *vfork_completion_create()
{
    auto *completion = static_cast<VforkCompletion *>(calloc(1, sizeof(VforkCompletion)));
    if (completion)
    {
        completion->owner = get_current_task();
        completion->references = 1;
    }
    return completion;
}

int vfork_completion_bind(VforkCompletion *completion, process_control_block *child)
{
    if (!completion) return 0;
    if (!child || !child->pagedir) return -EINVAL;
    auto *candidate = static_cast<DirectoryBorrow *>(calloc(1, sizeof(DirectoryBorrow)));
    if (!candidate) return -ENOMEM;
    spin_lock(&completion_lock);
    if (completion->child)
    {
        spin_unlock(&completion_lock);
        free(candidate);
        return -EINVAL;
    }
    DirectoryBorrow *borrow = borrowed_directories;
    while (borrow && borrow->directory != child->pagedir) borrow = borrow->next;
    if (!borrow)
    {
        borrow = candidate;
        candidate = nullptr;
        borrow->directory = child->pagedir;
        borrow->next = borrowed_directories;
        borrowed_directories = borrow;
    }
    ++borrow->references;
    completion->borrow = borrow;
    completion->child = child;
    completion->child_pid = child->pid;
    __atomic_add_fetch(&completion->references, 1U, __ATOMIC_RELAXED);
    completion->next = completions;
    completions = completion;
    spin_unlock(&completion_lock);
    free(candidate);
    return 0;
}

void vfork_completion_unbind(VforkCompletion *completion, process_control_block *child)
{
    if (!completion || !child) return;
    DirectoryBorrow *retired = nullptr;
    bool detached = false;
    spin_lock(&completion_lock);
    VforkCompletion **link = &completions;
    while (*link && *link != completion) link = &(*link)->next;
    if (*link == completion && completion->child == child && completion->child_pid == child->pid)
    {
        *link = completion->next;
        completion->next = nullptr;
        retired = release_directory_borrow_locked(completion->borrow);
        completion->borrow = nullptr;
        completion->child = nullptr;
        completion->child_pid = 0;
        detached = true;
    }
    spin_unlock(&completion_lock);
    if (retired)
    {
        if (retired->retired) free_page_directory(retired->directory);
        free(retired);
    }
    if (detached) release_completion(completion);
}

int vfork_completion_wait(VforkCompletion *completion)
{
    if (!completion || !completion->owner || !completion->child) return -EINVAL;
    tcb_t owner = completion->owner;
    while (__atomic_load_n(&completion->completed, __ATOMIC_ACQUIRE) == 0)
    {
        // Ordinary handlers stay pending until the child detaches its image.
        // Fatal cancellation unwinds the owner; the child still owns its mm lease.
        uint64_t kill_bit = owner->parent_group->linux_abi ? (1ULL << (SIGKILL - 1)) : SIGMASK(SIGKILL);
        if (__atomic_load_n(&owner->kernel_exit_pending, __ATOMIC_ACQUIRE) ||
            (__atomic_load_n(&owner->signal, __ATOMIC_ACQUIRE) & kill_bit)) return -EINTR;
        int status = futex_wait_kernel(&completion->completed, 0, ~0ULL);
        if (__atomic_load_n(&completion->completed, __ATOMIC_ACQUIRE)) break;
        // Allocation failure and an ordinary pending signal must not turn an
        // incomplete vfork into success or a runnable retry loop.
        if (status == -ENOMEM || status == -EINTR || status == -EWOULDBLOCK)
            scheduler_sleep_ns(1000000ULL);
    }
    return 0;
}

void vfork_completion_dispose(VforkCompletion *completion)
{
    if (!completion) return;
    spin_lock(&completion_lock);
    completion->owner = nullptr;
    spin_unlock(&completion_lock);
    release_completion(completion);
}

void vfork_completion_exec(process_control_block *child)
{
    finish_child(child, true);
}

void vfork_completion_exit(process_control_block *child)
{
    finish_child(child, false);
}

void vfork_completion_reap(process_control_block *child)
{
    finish_child(child, true);
}

bool vfork_defer_directory_free(page_directory_t *directory)
{
    bool deferred = false;
    spin_lock(&completion_lock);
    for (DirectoryBorrow *borrow = borrowed_directories; borrow; borrow = borrow->next)
    {
        if (borrow->directory != directory) continue;
        borrow->retired = true;
        deferred = true;
        break;
    }
    spin_unlock(&completion_lock);
    return deferred;
}
