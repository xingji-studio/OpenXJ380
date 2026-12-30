#pragma once
// SPDX-License-Identifier: Apache-2.0
// Optional BIOS extension starts immediately after acpi_rsdp. It is mutually
// exclusive with the EFI display catalogue and serial log.
#define BOOT_FLAG_BIOS              (1ULL << 14)
#define XJ_BIOS_STAGE_BYTES         32768U
#define XJ_BIOS_CODE_BYTES          440U
#define XJ_BIOS_BOOT_OFFSET(config) (__builtin_offsetof(config, acpi_rsdp) + sizeof(__UINT64_TYPE__))

typedef struct __attribute__((packed))
{
    __UINT32_TYPE__ block, bytes, crc;
} XJ_BIOS_FILE;

// Shared with boot/bios/mbr.asm. LBAs in the ISO file list are always 2 KiB.
typedef struct __attribute__((packed))
{
    unsigned char   jump[2], magic[8];
    __UINT16_TYPE__ block_bytes;
    __UINT64_TYPE__ stage_lba, esp_lba;
    __UINT32_TYPE__ esp_blocks;
    XJ_BIOS_FILE    files[3];
    unsigned char   media_id[16];
    __UINT16_TYPE__ stage_sum;
} XJ_BIOS_HEADER;
