// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "linux_id_map.h"

struct process_control_block;
struct LinuxCredential;
struct LinuxUserNamespace;

// A boot-local authenticated login instance, independent of role and UID/GID.
// Zero carries no authority; equal names from two logins are distinct owners.
struct LinuxSessionPrincipal
{
    uint64_t value;
};

struct LinuxLegacyIds
{
    LinuxKernelUid uid;
    LinuxKernelGid gid;
};

// The caller retains the application PCB. Both values describe the same
// native permission state, even when another thread changes its role.
LinuxLegacyIds permissions_linux_legacy_ids(const process_control_block &process);

template <typename Id>
struct LinuxIdSlots
{
    Id real, effective, saved, filesystem;
};

struct LinuxKernelIds
{
    LinuxIdSlots<LinuxKernelUid> uid;
    LinuxIdSlots<LinuxKernelGid> gid;
};

struct LinuxAbiIds
{
    LinuxIdSlots<uint32_t> uid, gid;
};

struct LinuxCapabilitySets
{
    uint64_t effective, permitted, inheritable;
};

// CAP_SYS_CHROOT authorizes only the scoped root operation below.
inline constexpr uint64_t LINUX_SYS_CHROOT_CAPABILITY = 1ULL << 18;
// Scoped CAP_SYS_ADMIN: restricted ID maps and PID namespace creation.
inline constexpr uint64_t LINUX_MAP_ADMIN_CAPABILITY = 1ULL << 21;

constexpr LinuxKernelIds linux_legacy_kernel_ids(LinuxLegacyIds ids)
{
    return {{ids.uid, ids.uid, ids.uid, ids.uid}, {ids.gid, ids.gid, ids.gid, ids.gid}};
}

template <typename KernelId>
constexpr LinuxIdSlots<uint32_t> linux_map_id_slots(const LinuxIdSlots<KernelId> &ids,
                                                    const LinuxIdMap<KernelId> &map)
{
    return {map.to_userspace(ids.real), map.to_userspace(ids.effective),
            map.to_userspace(ids.saved), map.to_userspace(ids.filesystem)};
}

constexpr LinuxAbiIds linux_initial_abi_ids(const LinuxKernelIds &ids)
{
    return {linux_map_id_slots(ids.uid, linux_initial_uid_map), linux_map_id_slots(ids.gid, linux_initial_gid_map)};
}

// Kernel-only initial namespace storage. No userspace entry installs it.
LinuxCredential *linux_credential_create(const LinuxKernelIds &ids, LinuxSessionPrincipal principal = {});
// Retain/read require a live owner or the lock protecting its reference.
// A null reference denotes legacy IDs.
bool linux_credential_retain(LinuxCredential *credential);
bool linux_credential_read(const LinuxCredential *credential, LinuxKernelIds &ids);
LinuxAbiIds linux_credential_abi_ids(const LinuxCredential &credential);
// Translate a target's canonical IDs through the pinned reader's namespace.
LinuxAbiIds linux_credential_project_abi_ids(const LinuxCredential *reader, const LinuxKernelIds &ids);
// The final release can free memory; do it outside spin locks.
void linux_credential_release(LinuxCredential *credential);

// Internal constructors. Output receives one reference on success and is null
// on failure. The creator/original reference must remain live for the call.
int linux_credential_new_user_namespace(const LinuxCredential *creator, LinuxCredential *&child);
LinuxUserNamespace *linux_credential_user_namespace(const LinuxCredential *credential); // Borrowed.
// Initial credentials have no scoped capabilities. The check requires one
// capability bit and the exact noninitial namespace that owns the operation.
bool linux_credential_capabilities(const LinuxCredential *credential, LinuxCapabilitySets &sets);
bool linux_credential_has_capability(const LinuxCredential *credential, const LinuxUserNamespace *space,
                                     uint64_t capability);
// A successful reduction returns one owned reference, even on a no-op.
int linux_credential_reduce_capabilities(const LinuxCredential *original, const LinuxCapabilitySets &requested,
                                         LinuxCredential *&replacement);

inline LinuxAbiIds linux_task_abi_ids(const process_control_block &process, const LinuxCredential *credential)
{
    if (credential) return linux_credential_abi_ids(*credential);
    return linux_initial_abi_ids(linux_legacy_kernel_ids(permissions_linux_legacy_ids(process)));
}

inline bool linux_task_can_chroot(const process_control_block &process, const LinuxCredential *credential)
{
    if (auto *space = linux_credential_user_namespace(credential))
        return linux_credential_has_capability(credential, space, LINUX_SYS_CHROOT_CAPABILITY);
    return linux_task_abi_ids(process, credential).uid.effective == 0;
}

LinuxSessionPrincipal permissions_linux_session_principal(const process_control_block &process);
