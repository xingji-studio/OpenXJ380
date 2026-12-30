// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../../include/efi/boot_entropy.h"

typedef struct
{
    void *get_info;
    EFIAPI EFI_STATUS (*get_rng)(void *, EFI_GUID *, UINTN, UINT8 *);
} XJ_EFI_RNG;

typedef struct
{
    void *get_capability;
    void *get_event_log;
    void *hash_log_extend_event;
    EFIAPI EFI_STATUS (*submit_command)(void *, UINT32, UINT8 *, UINT32, UINT8 *);
} XJ_EFI_TCG2;

static int boot_tpm_seed(XJ_EFI_TCG2 *tpm, UINT8 *out)
{
    // TPM_ST_NO_SESSIONS, commandSize, TPM2_CC_GetRandom, bytesRequested (big endian).
    UINT8 command[12] = {0x80, 1, 0, 0, 0, 12, 0, 0, 1, 0x7b, 0, 0};
    UINT8 reply[12 + XJ_SEED_BYTES];
    unsigned done = 0;
    for (unsigned attempt = 0; attempt < 8 && done < XJ_SEED_BYTES; ++attempt)
    {
        command[11] = XJ_SEED_BYTES - done;
        xj_seed_erase(reply, sizeof(reply));
        EFI_STATUS status = tpm->submit_command(tpm, sizeof(command), command, sizeof(reply), reply);
        unsigned count = reply[11];
        // EFI success only confirms transport. Validate the TPM status and both lengths.
        int valid = status == EFI_SUCCESS && reply[0] == 0x80 && reply[1] == 1 &&
                    !(reply[2] | reply[3] | reply[4] | reply[6] | reply[7] | reply[8] | reply[9] | reply[10]) &&
                    count && count <= command[11] && reply[5] == 12 + count;
        if (valid)
            for (unsigned i = 0; i < count; ++i) out[done++] = reply[12 + i];
        xj_seed_erase(reply, sizeof(reply));
        if (!valid) return 0;
    }
    return done == XJ_SEED_BYTES;
}

static int boot_firmware_seed(struct EFI_BOOT_SERVICES *services, XJ_BOOT_ENTROPY *seed)
{
    EFI_GUID rng_id = {0x3152bca5, 0xeade, 0x433d, {0x86, 0x2e, 0xc0, 0x1c, 0xdc, 0x29, 0x1f, 0x44}};
    EFI_GUID tcg_id = {0x607f766c, 0x7455, 0x42be, {0x93, 0x0b, 0xe4, 0xd7, 0x6d, 0xb2, 0x72, 0x0f}};
    void *protocol = 0;
    xj_seed_erase(seed, sizeof(*seed));
    if (!services->LocateProtocol) return 0;
    seed->version = 1;
    seed->length = XJ_SEED_BYTES;
    seed->source = XJ_SEED_EFI;
    if (services->LocateProtocol(&rng_id, 0, &protocol) == EFI_SUCCESS && protocol)
    {
        XJ_EFI_RNG *rng = (XJ_EFI_RNG *)protocol;
        if (rng->get_rng && rng->get_rng(rng, 0, XJ_SEED_BYTES, seed->bytes) == EFI_SUCCESS &&
            xj_seed_valid(seed))
            return 1;
    }
    xj_seed_erase(seed->bytes, sizeof(seed->bytes));
    seed->source = XJ_SEED_TPM;
    protocol = 0;
    if (services->LocateProtocol(&tcg_id, 0, &protocol) == EFI_SUCCESS && protocol)
    {
        XJ_EFI_TCG2 *tpm = (XJ_EFI_TCG2 *)protocol;
        if (tpm->submit_command && boot_tpm_seed(tpm, seed->bytes) && xj_seed_valid(seed)) return 1;
    }
    xj_seed_erase(seed, sizeof(*seed));
    return 0;
}
