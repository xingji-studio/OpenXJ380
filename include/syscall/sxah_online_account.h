#pragma once
// SPDX-License-Identifier: Apache-2.0

#include <stdint.h>

// Private control-center ABI. The kernel checks the caller and the local session.
#define SXAH_ONLINE_ACCOUNT      128956723895689218ULL
#define SXAH_ONLINE_VERSION      1U
#define SXAH_ONLINE_LOAD         1U
#define SXAH_ONLINE_SAVE         2U
#define SXAH_ONLINE_INSTALLATION 3U
#define SXAH_ONLINE_CLEAR        4U
#define SXAH_ONLINE_AVATAR_LOAD  5U
#define SXAH_ONLINE_AVATAR_SAVE  6U

// Also embedded in the on-disk snapshot. The revision serializes token
// rotation across control-center instances for the same local account.
struct SxahOnlineAccount
{
    uint32_t size, version;
    uint64_t revision, registered_at;
    uint8_t  installation[16];
    char     refresh[128], subject[32], username[512], device[40];
};

// Separate, disposable cache. A failed image write must never damage a
// rotating refresh credential or change the session.dat layout.
#define SXAH_AVATAR_SIZE 56U
struct SxahAvatarPixels
{
    uint8_t rgba[SXAH_AVATAR_SIZE * SXAH_AVATAR_SIZE * 4];
};

struct SxahOnlineAvatar
{
    uint32_t size, version;
    uint64_t revision;
    char subject[32], path[64]; // Empty path on SAVE clears the cached image.
    uint32_t digest, reserved;
    SxahAvatarPixels image;
};

#ifdef __cplusplus
static_assert(sizeof(SxahOnlineAccount) == 752, "Online account ABI");
static_assert(sizeof(SxahOnlineAvatar) == 12664, "Avatar cache ABI");
#endif
