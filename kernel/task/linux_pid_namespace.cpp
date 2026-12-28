// SPDX-License-Identifier: Apache-2.0
#include <task/linux_pid_namespace.h>

#include <cpu/lock.h>
#include <errno.h>
#include <mm/alloc/alloc.h>

static constexpr unsigned maximum_namespace_depth = 32;
static constexpr uint32_t maximum_pid = 0x7fffffff;

struct LinuxPidNamespace
{
    uint32_t references;
    LinuxPidNamespace *parent;
    unsigned depth;
    uint32_t next_id; // INT32_MAX + 1 denotes exhaustion.
    bool closed;     // Both mutable fields use reservation_lock.
};

struct LinuxPidIdentity
{
    uint32_t references;
    LinuxPidNamespace *scope;
    int32_t global_id;
    int32_t local_ids[maximum_namespace_depth]; // One number per noninitial ancestor and own scope.
};

static spin_t reservation_lock = SPIN_INIT;

static bool retain(uint32_t &references)
{
    uint32_t count = __atomic_load_n(&references, __ATOMIC_RELAXED);
    while (count && count != uint32_t(-1))
    {
        if (__atomic_compare_exchange_n(&references, &count, count + 1, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

static void release_scope(LinuxPidNamespace *scope)
{
    while (scope && __atomic_sub_fetch(&scope->references, 1, __ATOMIC_ACQ_REL) == 0)
    {
        auto *parent = scope->parent;
        free(scope);
        scope = parent;
    }
}

bool linux_pid_identity_retain(LinuxPidIdentity *identity)
{
    return !identity || retain(identity->references);
}

void linux_pid_identity_release(LinuxPidIdentity *identity)
{
    if (!identity || __atomic_sub_fetch(&identity->references, 1, __ATOMIC_ACQ_REL) != 0) return;
    release_scope(identity->scope);
    free(identity);
}

LinuxPidNamespace *linux_pid_identity_scope(const LinuxPidIdentity *identity)
{
    return identity ? identity->scope : nullptr;
}

static int validate_global_id(uint64_t id)
{
    if (!id) return -EINVAL;
    return id <= maximum_pid ? 0 : -EOVERFLOW;
}

void linux_pid_namespace_close(LinuxPidNamespace *scope)
{
    if (!scope) return;
    spin_lock(&reservation_lock);
    scope->closed = true;
    spin_unlock(&reservation_lock);
}

static bool accepts_tasks_locked(const LinuxPidNamespace *scope)
{
    for (auto *space = scope; space; space = space->parent)
        if (space->closed) return false;
    return true;
}

bool linux_pid_namespace_accepts_tasks(const LinuxPidNamespace *scope)
{
    if (!scope) return true;
    spin_lock(&reservation_lock);
    bool accepts = accepts_tasks_locked(scope);
    spin_unlock(&reservation_lock);
    return accepts;
}

int linux_pid_identity_reserve(LinuxPidNamespace *scope, uint64_t global_id, LinuxPidIdentity *&identity)
{
    identity = nullptr;
    int error = validate_global_id(global_id);
    if (error || !scope) return error;

    auto *draft = static_cast<LinuxPidIdentity *>(malloc(sizeof(LinuxPidIdentity)));
    if (!draft) return -ENOMEM;
    if (!retain(scope->references))
    {
        free(draft);
        return -EOVERFLOW;
    }
    *draft = {1, scope, static_cast<int32_t>(global_id), {}};

    // One lock orders reservations for overlapping ancestry paths. Reserve
    // no IDs until all scopes can satisfy the request. The bounded commit
    // needs no allocations and cannot fail after this preflight.
    spin_lock(&reservation_lock);
    if (!accepts_tasks_locked(scope)) error = -ENOMEM;
    for (auto *space = scope; !error && space; space = space->parent)
    {
        if (space->next_id <= maximum_pid) continue;
        error = -EOVERFLOW;
        break;
    }
    if (!error)
    {
        for (auto *space = scope; space; space = space->parent)
            draft->local_ids[space->depth - 1] = static_cast<int32_t>(space->next_id++);
    }
    spin_unlock(&reservation_lock);

    if (error) linux_pid_identity_release(draft);
    else identity = draft;
    return error;
}

int linux_pid_namespace_create(LinuxPidNamespace *parent, uint64_t global_id, LinuxPidIdentity *&leader)
{
    leader = nullptr;
    int error = validate_global_id(global_id);
    if (error) return error;
    const unsigned depth = parent ? parent->depth + 1 : 1;
    if (depth > maximum_namespace_depth) return -EUSERS;

    auto *scope = static_cast<LinuxPidNamespace *>(malloc(sizeof(LinuxPidNamespace)));
    if (!scope) return -ENOMEM;
    if (parent && !retain(parent->references))
    {
        free(scope);
        return -EOVERFLOW;
    }
    *scope = {1, parent, depth, 1, false};
    // Only the returned leader can make this new scope visible to a caller.
    // Its initial reservation must include the ancestors and local ID 1.
    error = linux_pid_identity_reserve(scope, global_id, leader);
    release_scope(scope);
    return error;
}

int32_t linux_pid_identity_project(const LinuxPidIdentity *identity, const LinuxPidNamespace *observer,
                                   uint64_t initial_id)
{
    if (!observer)
    {
        if (identity) return identity->global_id;
        return initial_id <= maximum_pid ? static_cast<int32_t>(initial_id) : 0;
    }
    if (!identity) return 0;

    auto *scope = identity->scope;
    while (scope && scope->depth > observer->depth) scope = scope->parent;
    return scope == observer ? identity->local_ids[observer->depth - 1] : 0;
}
