// SPDX-License-Identifier: Apache-2.0
#include <user/linux_credentials.h>
#include "linux_user_namespace_internal.h"
#include <errno.h>
#include <mm/alloc/alloc.h>

struct LinuxCredential
{
    uint32_t references;
    LinuxKernelIds ids;
    LinuxSessionPrincipal principal;
    LinuxUserNamespace *user_namespace;
    LinuxCapabilitySets capabilities; // Authority belongs to user_namespace only.
};

static LinuxCredential *allocate_credential(const LinuxKernelIds &ids, LinuxSessionPrincipal principal,
                                             LinuxUserNamespace *space, const LinuxCapabilitySets &capabilities)
{
    auto *credential = static_cast<LinuxCredential *>(malloc(sizeof(LinuxCredential)));
    if (credential) *credential = {1, ids, principal, space, capabilities};
    return credential;
}

LinuxCredential *linux_credential_create(const LinuxKernelIds &ids, LinuxSessionPrincipal principal)
{
    return allocate_credential(ids, principal, nullptr, {});
}

bool linux_credential_retain(LinuxCredential *credential)
{
    if (!credential) return true;
    uint32_t refs = __atomic_load_n(&credential->references, __ATOMIC_RELAXED);
    while (refs != 0 && refs != uint32_t(-1))
    {
        if (__atomic_compare_exchange_n(&credential->references, &refs, refs + 1, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

bool linux_credential_read(const LinuxCredential *credential, LinuxKernelIds &ids)
{
    if (!credential) return false;
    ids = credential->ids;
    return true;
}

void linux_credential_release(LinuxCredential *credential)
{
    if (!credential || __atomic_sub_fetch(&credential->references, 1, __ATOMIC_ACQ_REL) != 0) return;
    linux_user_namespace_release(credential->user_namespace);
    free(credential);
}

LinuxAbiIds linux_credential_abi_ids(const LinuxCredential &credential)
{
    return linux_credential_project_abi_ids(&credential, credential.ids);
}

LinuxAbiIds linux_credential_project_abi_ids(const LinuxCredential *reader, const LinuxKernelIds &ids)
{
    return linux_user_namespace_abi_ids(linux_credential_user_namespace(reader), ids);
}

LinuxUserNamespace *linux_credential_user_namespace(const LinuxCredential *credential)
{
    return credential ? credential->user_namespace : nullptr;
}

int linux_credential_new_user_namespace(const LinuxCredential *creator, LinuxCredential *&child)
{
    child = nullptr;
    if (!creator) return -EPERM;
    LinuxUserNamespace *space;
    const LinuxLegacyIds owner{creator->ids.uid.effective, creator->ids.gid.effective};
    int error = linux_user_namespace_create(creator->user_namespace, creator->principal, owner, space);
    if (error) return error;
    // Report only authority that is actually implemented in the new scope.
    // The creator gains no capability in its old namespace.
    constexpr uint64_t setup = LINUX_MAP_ADMIN_CAPABILITY | LINUX_SYS_CHROOT_CAPABILITY;
    const LinuxCapabilitySets initial{setup, setup, 0};
    child = allocate_credential(creator->ids, creator->principal, space, initial);
    if (child) return 0;
    linux_user_namespace_release(space);
    return -ENOMEM;
}

bool linux_credential_capabilities(const LinuxCredential *credential, LinuxCapabilitySets &sets)
{
    if (!credential || !credential->user_namespace) return false;
    sets = credential->capabilities;
    return true;
}

bool linux_credential_has_capability(const LinuxCredential *credential, const LinuxUserNamespace *space,
                                     uint64_t capability)
{
    return credential && space && credential->user_namespace == space && capability &&
        !(capability & (capability - 1)) && (credential->capabilities.effective & capability);
}

int linux_credential_reduce_capabilities(const LinuxCredential *original, const LinuxCapabilitySets &requested,
                                         LinuxCredential *&replacement)
{
    replacement = nullptr;
    if (!original || !original->user_namespace) return -EPERM;
    const LinuxCapabilitySets &current = original->capabilities;
    // Effective authority may be restored only from a bit still permitted.
    // There are no supported routes to grow either permanent set here.
    if ((requested.effective & ~requested.permitted) || (requested.permitted & ~current.permitted) ||
        (requested.inheritable & ~current.inheritable))
        return -EPERM;
    if (requested.effective == current.effective && requested.permitted == current.permitted &&
        requested.inheritable == current.inheritable)
    {
        auto *unchanged = const_cast<LinuxCredential *>(original);
        if (!linux_credential_retain(unchanged)) return -EOVERFLOW;
        replacement = unchanged;
        return 0;
    }
    LinuxUserNamespace *space = original->user_namespace;
    if (!linux_user_namespace_retain(space)) return -EOVERFLOW;
    replacement = allocate_credential(original->ids, original->principal, space, requested);
    if (replacement) return 0;
    linux_user_namespace_release(space);
    return -ENOMEM;
}

bool linux_credential_has_map_authority(const LinuxCredential *credential, const LinuxUserNamespace *space,
                                        LinuxSessionPrincipal principal, LinuxLegacyIds owner)
{
    return linux_credential_has_capability(credential, space, LINUX_MAP_ADMIN_CAPABILITY) &&
        principal.value != 0 && credential->principal.value == principal.value &&
        credential->ids.uid.effective.value == owner.uid.value &&
        credential->ids.gid.effective.value == owner.gid.value;
}
