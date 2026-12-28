// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <user/linux_credentials.h>

int linux_user_namespace_create(LinuxUserNamespace *parent, LinuxSessionPrincipal principal, LinuxLegacyIds owner,
                                LinuxUserNamespace *&child);
bool linux_user_namespace_retain(LinuxUserNamespace *space);
void linux_user_namespace_release(LinuxUserNamespace *space);
LinuxAbiIds linux_user_namespace_abi_ids(const LinuxUserNamespace *space, const LinuxKernelIds &ids);

bool linux_credential_has_map_authority(const LinuxCredential *credential, const LinuxUserNamespace *space,
                                        LinuxSessionPrincipal principal, LinuxLegacyIds owner);
