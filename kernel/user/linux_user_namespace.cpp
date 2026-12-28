// SPDX-License-Identifier: Apache-2.0
#include <user/linux_user_namespace.h>
#include <user/linux_id_map_input.h>
#include "linux_user_namespace_internal.h"
#include <cpu/lock.h>
#include <errno.h>
#include <mm/alloc/alloc.h>

// Each published range stays at the same address until its namespace dies.
// Readers acquire the ready bit; writers hold the namespace lock.
struct LinuxNamespaceIdRange
{
    LinuxIdRange range;
    bool ready;
};

struct LinuxUserNamespace
{
    LinuxUserNamespace *parent;
    LinuxSessionPrincipal principal;
    LinuxLegacyIds owner;
    uint32_t references;
    unsigned depth;
    spin_t lock;
    LinuxNamespaceIdRange uid, gid;
    bool setgroups_denied;
};

struct LinuxIdMapFile
{
    LinuxUserNamespace *target;
    LinuxCredential *opener;
    LinuxIdMapFileKind kind;
};

static constexpr unsigned maximum_user_namespace_depth = 32;

template <typename KernelId>
static LinuxIdMap<KernelId> published_id_map(const LinuxNamespaceIdRange &range)
{
    LinuxIdMap<KernelId> map;
    if (__atomic_load_n(&range.ready, __ATOMIC_ACQUIRE))
        LinuxIdMap<KernelId>::validate(&range.range, 1, map);
    return map;
}

static LinuxIdMap<LinuxKernelUid> namespace_uid_map(const LinuxUserNamespace *space)
{
    return space ? published_id_map<LinuxKernelUid>(space->uid) : linux_initial_uid_map;
}

static LinuxIdMap<LinuxKernelGid> namespace_gid_map(const LinuxUserNamespace *space)
{
    return space ? published_id_map<LinuxKernelGid>(space->gid) : linux_initial_gid_map;
}

static void publish_range(LinuxNamespaceIdRange &range, LinuxIdRange value)
{
    range.range = value;
    __atomic_store_n(&range.ready, true, __ATOMIC_RELEASE);
}

LinuxAbiIds linux_user_namespace_abi_ids(const LinuxUserNamespace *space, const LinuxKernelIds &ids)
{
    return {linux_map_id_slots(ids.uid, namespace_uid_map(space)),
            linux_map_id_slots(ids.gid, namespace_gid_map(space))};
}

bool linux_user_namespace_retain(LinuxUserNamespace *space)
{
    if (!space) return true;
    uint32_t refs = __atomic_load_n(&space->references, __ATOMIC_RELAXED);
    while (refs && refs != uint32_t(-1))
    {
        if (__atomic_compare_exchange_n(&space->references, &refs, refs + 1, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

void linux_user_namespace_release(LinuxUserNamespace *space)
{
    while (space && __atomic_sub_fetch(&space->references, 1, __ATOMIC_ACQ_REL) == 0)
    {
        LinuxUserNamespace *parent = space->parent;
        free(space);
        space = parent;
    }
}

int linux_user_namespace_create(LinuxUserNamespace *parent, LinuxSessionPrincipal principal, LinuxLegacyIds owner,
                                LinuxUserNamespace *&child)
{
    child = nullptr;
    // Only the authenticated, non-root owner path exists here. Both owner
    // IDs have to be mapped in the parent before a child can be created.
    if (!principal.value || !owner.uid.value || (parent && parent->principal.value != principal.value) ||
        namespace_uid_map(parent).from_kernel(owner.uid) == LINUX_INVALID_ID ||
        namespace_gid_map(parent).from_kernel(owner.gid) == LINUX_INVALID_ID)
        return -EPERM;
    const unsigned depth = parent ? parent->depth + 1 : 1;
    if (depth > maximum_user_namespace_depth) return -EUSERS;

    auto *space = static_cast<LinuxUserNamespace *>(calloc(1, sizeof(LinuxUserNamespace)));
    if (!space) return -ENOMEM;
    if (!linux_user_namespace_retain(parent))
    {
        free(space);
        return -EOVERFLOW;
    }
    space->parent = parent;
    space->principal = principal;
    space->owner = owner;
    space->depth = depth;
    space->references = 1;
    space->setgroups_denied = parent && __atomic_load_n(&parent->setgroups_denied, __ATOMIC_ACQUIRE);
    child = space;
    return 0;
}

static bool may_write_maps(const LinuxUserNamespace *space, const LinuxCredential *credential)
{
    return space && linux_credential_has_map_authority(credential, space, space->principal, space->owner);
}

int linux_id_map_file_open(LinuxUserNamespace *target, LinuxIdMapFileKind kind, LinuxCredential *opener,
                           LinuxIdMapFile *&file)
{
    file = nullptr;
    if (kind != LinuxIdMapFileKind::UidMap && kind != LinuxIdMapFileKind::GidMap &&
        kind != LinuxIdMapFileKind::Setgroups)
        return -EINVAL;
    if (!may_write_maps(target, opener)) return -EPERM;
    auto *opened = static_cast<LinuxIdMapFile *>(malloc(sizeof(LinuxIdMapFile)));
    if (!opened) return -ENOMEM;
    if (!linux_credential_retain(opener))
    {
        free(opened);
        return -EOVERFLOW;
    }
    *opened = {target, opener, kind};
    file = opened;
    return 0;
}

void linux_id_map_file_close(LinuxIdMapFile *file)
{
    if (!file) return;
    linux_credential_release(file->opener);
    free(file);
}

static bool deny_request(const char *bytes, size_t count)
{
    return (count == 4 || (count == 5 && bytes[4] == '\n')) &&
        bytes[0] == 'd' && bytes[1] == 'e' && bytes[2] == 'n' && bytes[3] == 'y';
}

int linux_id_map_file_write(const LinuxIdMapFile *file, const LinuxCredential *writer, uint64_t offset,
                            const char *bytes, size_t count)
{
    if (!file || !writer || !may_write_maps(file->target, file->opener) || !may_write_maps(file->target, writer))
        return -EPERM;
    if (offset || !bytes || !count || count >= LINUX_ID_MAP_INPUT_LIMIT) return -EINVAL;
    LinuxUserNamespace *target = file->target;
    if (file->kind == LinuxIdMapFileKind::Setgroups)
    {
        if ((count == 5 || (count == 6 && bytes[5] == '\n')) &&
            bytes[0] == 'a' && bytes[1] == 'l' && bytes[2] == 'l' && bytes[3] == 'o' && bytes[4] == 'w')
            return -EPERM; // No re-enable or privileged allow path.
        if (!deny_request(bytes, count)) return -EINVAL;
        spin_lock(&target->lock);
        bool mapped = __atomic_load_n(&target->gid.ready, __ATOMIC_RELAXED);
        if (!mapped) __atomic_store_n(&target->setgroups_denied, true, __ATOMIC_RELEASE);
        spin_unlock(&target->lock);
        return mapped ? -EPERM : int(count);
    }

    LinuxIdMapInputRange range;
    size_t ranges;
    if (!linux_parse_id_map_input(bytes, count, &range, 1, ranges) || range.count != 1 ||
        range.local != range.parent)
        return -EINVAL;

    const bool uid = file->kind == LinuxIdMapFileKind::UidMap;
    const uint32_t canonical = uid ? namespace_uid_map(target->parent).to_kernel(range.parent).value :
                                     namespace_gid_map(target->parent).to_kernel(range.parent).value;
    // Never grant an ID the creator did not already possess. Parent-local
    // UID zero also requires an authority this implementation does not grant.
    if (canonical == LINUX_INVALID_ID || (uid && (!range.parent || !canonical)) ||
        canonical != (uid ? target->owner.uid.value : target->owner.gid.value))
        return -EPERM;

    LinuxNamespaceIdRange &destination = uid ? target->uid : target->gid;
    spin_lock(&target->lock);
    const bool permitted = !__atomic_load_n(&destination.ready, __ATOMIC_RELAXED) &&
        (uid || __atomic_load_n(&target->setgroups_denied, __ATOMIC_RELAXED));
    if (permitted) publish_range(destination, {range.local, canonical, 1});
    spin_unlock(&target->lock);
    return permitted ? int(count) : -EPERM;
}
