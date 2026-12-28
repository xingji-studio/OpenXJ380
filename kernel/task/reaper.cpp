#include "cpu/regio.h"
#include "krlibc.h"
#include "mm/heap.h"
#include "mm/page.h"
#include "proto.hpp"
#include "task/pcb.h"
#include "task/scheduler.h"
#include <cpu/longm.h>
#include <errno.h>
#include <fs/vfs/vfs.h>
#include <smp/smp.h>
#include <syscall/fd_lifetime.h>
#include <block_access.h>
#include <installer/jobs.h>
#include <procfs.h>
#include <task/linux_task_identity.h>
#include <task/termination.h>

extern bool no_interrupt; // 涓簍rue鏃朵唬琛ㄤ弗绂佸紑鍚腑鏂?

static bool process_is_current_on_any_cpu(pcb_t process)
{
    return process_has_kernel_operations(process) ||
           scheduler_process_referenced(process);
}

static pcb_t find_reapable_child(pcb_t parent)
{
    if (parent == NULL || parent->child_pcb == NULL) return NULL;

    pcb_t target = NULL;
    spin_lock(&parent->child_pcb->lock);
    for (lock_node *node = parent->child_pcb->head; node != NULL; node = node->next)
    {
        pcb_t child = (pcb_t)node->data;
        // A Linux child adopted while alive can become a zombie only after
        // its original parent has been collected. The kernel is its reaper;
        // leave zombies belonging to ordinary parents available to waitpid.
        if (child != NULL && (child->status == DEATH || (parent == kernel_group && child->status == ZOMBIE)) &&
            !child->wait_owner && (!linux_process_scope(child) ||
                                  __atomic_load_n(&child->fd_cleanup_state, __ATOMIC_ACQUIRE) == 2) &&
            child->fd_cleanup_state != 3 && child->fd_cleanup_state != 4 && !process_is_current_on_any_cpu(child))
        {
            __atomic_store_n(&child->wait_owner, get_current_task(), __ATOMIC_RELEASE);
            __atomic_store_n(&child->status, WAIT, __ATOMIC_RELEASE);
            target = child;
            break;
        }
    }
    spin_unlock(&parent->child_pcb->lock);
    return target;
}

void reaper_thread()
{
    while (true)
    {
        if (!no_interrupt)
        {
            open_interrupt;
        }
        block_access_reap_abandoned();
        installer::jobs_reap_abandoned();
        process_reap_wait_claims();
        reap_quiesced_thread_tids();
        reap_quiesced_file_descriptors();
        fd_reap_abandoned_operations();
        procfs_reap_retired();
        pcb_t target = find_reapable_child(kernel_group);
        if (target != NULL)
        {
            process_complete_wait(target);
            scheduler_yield();
        }
        else
        {
            // Every reclamation scan has returned and released its locks.
            // An empty pass is idle work, not a permanently runnable thread.
            scheduler_sleep_ns(10000000ULL);
        }
    }
}

void init_reaper()
{
    create_kernel_thread((void *)reaper_thread, NULL, "Process Reaper", NULL);
}
