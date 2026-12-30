#pragma once
// SPDX-License-Identifier: Apache-2.0
// Original XJ380 boot/root binding format. GUIDs use their GPT on-disk bytes;
// the ext4 UUID uses its raw superblock bytes. No native struct is serialized.

typedef __UINT8_TYPE__ XJ_ROOT_U8;
typedef __UINT32_TYPE__ XJ_ROOT_U32;
typedef __UINT64_TYPE__ XJ_ROOT_U64;

#define XJ_ROOT_BINDING_SIZE 96U
#define XJ_ROOT_BINDING_VERSION 1U
#define XJ_ROOT_BINDING_FAT32_VERSION 2U
#define XJ_ROOT_FILESYSTEM_FAT32 1U
#define XJ_ROOT_FILESYSTEM_EXT4 2U
#define XJ_ROOT_BINDING_DISK_GUID_OFFSET 16U
#define XJ_ROOT_BINDING_ROOT_GUID_OFFSET 32U
#define XJ_ROOT_BINDING_ESP_GUID_OFFSET 48U
#define XJ_ROOT_BINDING_EXT4_UUID_OFFSET 64U
#define XJ_ROOT_BINDING_KERNEL_BYTES_OFFSET 80U
#define XJ_ROOT_BINDING_KERNEL_CRC32C_OFFSET 88U
#define XJ_ROOT_BINDING_DESCRIPTOR_CRC32C_OFFSET 92U

typedef struct XJ_ROOT_BINDING
{
    XJ_ROOT_U8 bytes[XJ_ROOT_BINDING_SIZE];
} XJ_ROOT_BINDING;

static inline XJ_ROOT_U32 xj_root_binding_le32(const XJ_ROOT_U8 *bytes)
{
    return (XJ_ROOT_U32)bytes[0] | ((XJ_ROOT_U32)bytes[1] << 8) | ((XJ_ROOT_U32)bytes[2] << 16) |
           ((XJ_ROOT_U32)bytes[3] << 24);
}

static inline XJ_ROOT_U64 xj_root_binding_le64(const XJ_ROOT_U8 *bytes)
{
    return (XJ_ROOT_U64)xj_root_binding_le32(bytes) | ((XJ_ROOT_U64)xj_root_binding_le32(bytes + 4) << 32);
}

// Reflected Castagnoli CRC, with an unfinalized state for streaming file reads.
static inline XJ_ROOT_U32 xj_root_binding_crc32c_update(XJ_ROOT_U32 state, const void *buffer, __SIZE_TYPE__ size)
{
    const XJ_ROOT_U8 *bytes = (const XJ_ROOT_U8 *)buffer;
    for (__SIZE_TYPE__ i = 0; i < size; ++i)
    {
        state ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            state = (state >> 1) ^ ((0U - (state & 1U)) & 0x82f63b78U);
    }
    return state;
}

static inline XJ_ROOT_U32 xj_root_binding_crc32c(const void *buffer, __SIZE_TYPE__ size)
{
    return xj_root_binding_crc32c_update(0xffffffffU, buffer, size) ^ 0xffffffffU;
}

static inline const XJ_ROOT_U8 *xj_root_binding_disk_guid(const XJ_ROOT_BINDING *binding)
{
    return binding->bytes + XJ_ROOT_BINDING_DISK_GUID_OFFSET;
}

static inline const XJ_ROOT_U8 *xj_root_binding_root_guid(const XJ_ROOT_BINDING *binding)
{
    return binding->bytes + XJ_ROOT_BINDING_ROOT_GUID_OFFSET;
}

static inline const XJ_ROOT_U8 *xj_root_binding_esp_guid(const XJ_ROOT_BINDING *binding)
{
    return binding->bytes + XJ_ROOT_BINDING_ESP_GUID_OFFSET;
}

static inline const XJ_ROOT_U8 *xj_root_binding_ext4_uuid(const XJ_ROOT_BINDING *binding)
{
    return binding->bytes + XJ_ROOT_BINDING_EXT4_UUID_OFFSET;
}

static inline XJ_ROOT_U64 xj_root_binding_kernel_bytes(const XJ_ROOT_BINDING *binding)
{
    return xj_root_binding_le64(binding->bytes + XJ_ROOT_BINDING_KERNEL_BYTES_OFFSET);
}

// Version 1 keeps the original ext4 UUID. Version 2 uses a FAT32 volume ID
// followed by twelve zero bytes, preserving the 96-byte boot-config ABI.
static inline XJ_ROOT_U32 xj_root_binding_filesystem(const XJ_ROOT_BINDING *binding)
{
    return xj_root_binding_le32(binding->bytes + 8) == XJ_ROOT_BINDING_FAT32_VERSION ?
        XJ_ROOT_FILESYSTEM_FAT32 : XJ_ROOT_FILESYSTEM_EXT4;
}

static inline XJ_ROOT_U32 xj_root_binding_fat32_id(const XJ_ROOT_BINDING *binding)
{
    return xj_root_binding_le32(binding->bytes + 64);
}

static inline XJ_ROOT_U32 xj_root_binding_kernel_crc32c(const XJ_ROOT_BINDING *binding)
{
    return xj_root_binding_le32(binding->bytes + XJ_ROOT_BINDING_KERNEL_CRC32C_OFFSET);
}

#ifdef XJ_DUAL_BOOT
// Version 3 keeps the original 96-byte ABI. The first 16-byte field is
// the MBR disk signature padded with zeros. The next two fields are
// {one-based slot, first LBA, sector count, type}, all little-endian u32.
#define XJ_ROOT_BINDING_MBR_VERSION 3U
static inline int xj_root_binding_is_mbr(const XJ_ROOT_BINDING *binding)
{
    return binding && xj_root_binding_le32(binding->bytes + 8) == XJ_ROOT_BINDING_MBR_VERSION;
}

static inline int xj_root_binding_mbr_fields_valid(const XJ_ROOT_BINDING *binding)
{
    const XJ_ROOT_U8 *root = binding->bytes + 32, *esp = binding->bytes + 48;
    const XJ_ROOT_U32 r = xj_root_binding_le32(root), e = xj_root_binding_le32(esp);
    const XJ_ROOT_U64 rs = xj_root_binding_le32(root + 4), es = xj_root_binding_le32(esp + 4);
    const XJ_ROOT_U64 rn = xj_root_binding_le32(root + 8), en = xj_root_binding_le32(esp + 8);
    if (!xj_root_binding_le32(binding->bytes + 16) || !r || r > 4 || !e || e > 4 || r == e ||
        !rs || !es || !rn || !en || rs + rn > (1ULL << 32) || es + en > (1ULL << 32) ||
        (rs < es + en && es < rs + rn) ||
        xj_root_binding_le32(root + 12) != 0x83 || xj_root_binding_le32(esp + 12) != 0xef)
        return 0;
    for (unsigned i = 20; i < 32; ++i) if (binding->bytes[i]) return 0;
    for (unsigned i = 64; i < 80; ++i) if (binding->bytes[i]) return 1;
    return 0;
}

// Only call with a validated descriptor. Check both slots, including type.
// The kernel additionally validates every MBR range and disk uniqueness.
static inline int xj_root_binding_matches_mbr(const XJ_ROOT_BINDING *binding, const XJ_ROOT_U8 sector[512])
{
    if (!xj_root_binding_is_mbr(binding) || sector[510] != 0x55 || sector[511] != 0xaa ||
        xj_root_binding_le32(sector + 440) != xj_root_binding_le32(binding->bytes + 16)) return 0;
    for (unsigned i = 32; i <= 48; i += 16)
    {
        const XJ_ROOT_U8 *field = binding->bytes + i;
        const XJ_ROOT_U32 n = xj_root_binding_le32(field);
        if (!n || n > 4) return 0;
        const XJ_ROOT_U8 *slot = sector + 446 + 16 * (n - 1);
        if (slot[4] != xj_root_binding_le32(field + 12) ||
            xj_root_binding_le32(slot + 8) != xj_root_binding_le32(field + 4) ||
            xj_root_binding_le32(slot + 12) != xj_root_binding_le32(field + 8)) return 0;
    }
    return 1;
}

#endif
static inline int xj_root_binding_valid(const XJ_ROOT_BINDING *binding)
{
    static const XJ_ROOT_U8 magic[8] = {'X', 'J', 'R', 'O', 'O', 'T', '0', '1'};
    if (!binding) return 0;
    for (unsigned i = 0; i < sizeof(magic); ++i)
        if (binding->bytes[i] != magic[i]) return 0;
    const XJ_ROOT_U32 version = xj_root_binding_le32(binding->bytes + 8);
#ifdef XJ_DUAL_BOOT
    if (version == XJ_ROOT_BINDING_MBR_VERSION)
        return xj_root_binding_le32(binding->bytes + 12) == XJ_ROOT_BINDING_SIZE &&
               xj_root_binding_kernel_bytes(binding) && xj_root_binding_mbr_fields_valid(binding) &&
               xj_root_binding_crc32c(binding->bytes, 92) == xj_root_binding_le32(binding->bytes + 92);
#endif
    if ((version != XJ_ROOT_BINDING_VERSION && version != XJ_ROOT_BINDING_FAT32_VERSION) ||
        xj_root_binding_le32(binding->bytes + 12) != XJ_ROOT_BINDING_SIZE ||
        xj_root_binding_kernel_bytes(binding) == 0)
        return 0;
    if (version == XJ_ROOT_BINDING_FAT32_VERSION)
    {
        if (!xj_root_binding_fat32_id(binding)) return 0;
        for (unsigned i = 68; i < 80; ++i) if (binding->bytes[i]) return 0;
    }
    return xj_root_binding_crc32c(binding->bytes, XJ_ROOT_BINDING_DESCRIPTOR_CRC32C_OFFSET) ==
           xj_root_binding_le32(binding->bytes + XJ_ROOT_BINDING_DESCRIPTOR_CRC32C_OFFSET);
}

static inline int xj_root_binding_kernel_matches(const XJ_ROOT_BINDING *binding, const void *kernel,
                                               __SIZE_TYPE__ kernel_size)
{
    return xj_root_binding_valid(binding) && kernel &&
           xj_root_binding_kernel_bytes(binding) == (XJ_ROOT_U64)kernel_size &&
           xj_root_binding_kernel_crc32c(binding) == xj_root_binding_crc32c(kernel, kernel_size);
}
