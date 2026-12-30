#pragma once
// SPDX-License-Identifier: Apache-2.0
#include <efi/bios_boot.h>
#include <stdint.h>

// Never accept the eight-byte tag alone as permission to replace code.
// Both the selection UI and the final preflight use this same predicate.
extern "C" {
extern const uint8_t _binary_out_dual_mbr_bin_start[], _binary_out_dual_mbr_bin_end[];
extern const uint8_t _binary_out_dual_stage_bin_start[], _binary_out_dual_stage_bin_end[];
}

inline bool bios_code_available(const uint8_t *sector)
{
    const auto *code = _binary_out_dual_mbr_bin_start;
    if (uintptr_t(_binary_out_dual_mbr_bin_end) - uintptr_t(code) != XJ_BIOS_CODE_BYTES ||
        uintptr_t(_binary_out_dual_stage_bin_end) - uintptr_t(_binary_out_dual_stage_bin_start) != XJ_BIOS_STAGE_BYTES)
        return false;
    bool blank = true;
    for (unsigned i = 0; i < XJ_BIOS_CODE_BYTES; ++i)
        if (sector[i]) blank = false;
    if (blank) return true;
    // Only an installed bootstrap has an ESP and an empty installer file list.
    const auto *header = reinterpret_cast<const XJ_BIOS_HEADER *>(sector);
    if (header->block_bytes != 512 || !header->esp_lba || !header->esp_blocks || header->stage_lba < header->esp_lba ||
        header->stage_lba - header->esp_lba >= header->esp_blocks)
        return false;
    for (unsigned i = 0; i < XJ_BIOS_CODE_BYTES; ++i)
    {
        if (i >= __builtin_offsetof(XJ_BIOS_HEADER, stage_lba) && i < __builtin_offsetof(XJ_BIOS_HEADER, files))
            continue;
        if (i >= __builtin_offsetof(XJ_BIOS_HEADER, stage_sum) && i < sizeof(XJ_BIOS_HEADER)) continue;
        if (sector[i] != code[i]) return false;
    }
    return true;
}
