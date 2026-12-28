// SPDX-License-Identifier: Apache-2.0
#include <net/linux_net_scope.h>
#include <errno.h>
#include <task/pcb.h>

static LinuxNetScope next_net_scope = 1;

int linux_net_scope_reserve(LinuxNetScope &scope)
{
    auto id = __atomic_load_n(&next_net_scope, __ATOMIC_RELAXED);
    while (id != LinuxNetScope(-1))
    {
        if (__atomic_compare_exchange_n(&next_net_scope, &id, id + 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        {
            scope = id;
            return 0;
        }
    }
    return -EOVERFLOW;
}

LinuxNetScope linux_process_net_scope(const process_control_block *process)
{
    return process ? process->linux_net_scope : 0;
}

LinuxNetScope linux_net_scope_current()
{
    auto *task = get_current_task();
    return linux_process_net_scope(task ? task->parent_group : nullptr);
}
