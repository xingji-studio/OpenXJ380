// SPDX-License-Identifier: Apache-2.0
#include <user/auth.h>
#include <user/auth_crypto.h>
#include <syscall/xapi_user.h>
#include <syscall/file_io_scope.h>

uint64_t do_xapi_AuthBegin(uint64_t request, uint64_t output)
{
    XAuthBegin input = {};
    XAuthChallenge challenge = {};
    page_directory_t *directory = xapi_current_pagedir();
    if (!copy_from_user_pagedir(directory, &input, (void *)request, sizeof(input)) ||
        !copy_to_user_pagedir(directory, (void *)output, &challenge, sizeof(challenge)))
    {
        auth_erase(&input, sizeof(input));
        return (uint64_t)-EFAULT;
    }
    int error = user_auth_begin(&input, &challenge);
    auth_erase(&input, sizeof(input));
    if (!error && !copy_to_user_pagedir(directory, (void *)output, &challenge, sizeof(challenge))) error = -EFAULT;
    return (uint64_t)(int64_t)error;
}

uint64_t do_xapi_AuthFinish(uint64_t request, uint64_t output)
{
    XAuthRequest input = {};
    XAuthResult result = {};
    page_directory_t *directory = xapi_current_pagedir();
    if (!copy_from_user_pagedir(directory, &input, (void *)request, sizeof(input)) ||
        !copy_to_user_pagedir(directory, (void *)output, &result, sizeof(result))) return (uint64_t)-EFAULT;
    unsigned operation = 0;
    int error = user_auth_finish(&input, &result, &operation);
    if (!error && !copy_to_user_pagedir(directory, (void *)output, &result, sizeof(result))) error = -EFAULT;
    volatile uint8_t *erase = result.grant;
    for (size_t i = 0; i < sizeof(result.grant); ++i) erase[i] = 0;
    return (uint64_t)(int64_t)error;
}

uint64_t do_xapi_AccountInfo(uint64_t output)
{
    XAccountInfo info = {};
    int error = user_auth_account_info(&info);
    if (!error && !copy_to_user_pagedir(xapi_current_pagedir(), (void *)output, &info, sizeof(info))) error = -EFAULT;
    return (uint64_t)(int64_t)error;
}

extern spin_t create_thread_lock;

uint64_t do_sxah_OnlineAccount(uint64_t operation, uint64_t address)
{
    tcb_t task = get_current_task();
    if (!task || !task->parent_group || operation > SXAH_ONLINE_AVATAR_SAVE) return (uint64_t)-EACCES;
    // Only the installed control center and the trusted update checker can
    // request this fixed, session-owned record. Other applications must not
    // receive the rotating XINGJI refresh credential.
    spin_lock(&create_thread_lock);
    const char *path = task->parent_group->exe_path;
    bool trusted = path && (!strcmp(path, "/apps/system/ctrlmenu/ctrlmenu.elf") ||
                            !strcmp(path, "/apps/system/upchker.elf"));
    spin_unlock(&create_thread_lock);
    if (!trusted) return (uint64_t)-EACCES;
    page_directory_t *directory = xapi_current_pagedir();
    int error = -EFAULT;
    if (operation == SXAH_ONLINE_AVATAR_LOAD || operation == SXAH_ONLINE_AVATAR_SAVE)
    {
        // Keep the thumbnail off the kernel stack and outside spin locks.
        auto *avatar = (SxahOnlineAvatar *)malloc(sizeof(SxahOnlineAvatar));
        if (!avatar) return (uint64_t)-ENOMEM;
        if (copy_from_user_pagedir(directory, avatar, (void *)address, sizeof(*avatar)))
        {
            error = user_online_avatar((uint32_t)operation, avatar);
            if (!error && operation == SXAH_ONLINE_AVATAR_LOAD &&
                !copy_to_user_pagedir(directory, (void *)address, avatar, sizeof(*avatar))) error = -EFAULT;
        }
        free(avatar);
        return (uint64_t)(int64_t)error;
    }
    SxahOnlineAccount record = {};
    if (copy_from_user_pagedir(directory, &record, (void *)address, sizeof(record)))
    {
        error = user_online_account((uint32_t)operation, &record);
        if (!error && !copy_to_user_pagedir(directory, (void *)address, &record, sizeof(record))) error = -EFAULT;
    }
    auth_erase(&record, sizeof(record));
    return (uint64_t)(int64_t)error;
}
