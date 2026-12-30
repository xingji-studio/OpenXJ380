// SPDX-License-Identifier: Apache-2.0
// BIOS has no LoadedImage path. Bind the boot medium to one native driver
// registration using the per-image nonce and file descriptors from stage one.
// Included in block_source.cpp so the generation/registration lock stays private.
namespace {
XJ_BIOS_HEADER      bios_header;
BlockExtent         bios_extent;
XJ_INSTALLER_SOURCE bios_identity;
bool                bios_selected;
alignas(4096) uint8_t bios_sector[2048];

bool bios_medium(const BlockSourceHardware &h)
{
    if (bios_header.block_bytes == 512)
        return h.transport == XJ_INSTALLER_SOURCE_USB && h.block_size == 512 && h.usb_source_guard;
    return h.read_only && h.block_size == 2048 &&
           (h.transport == XJ_INSTALLER_SOURCE_AHCI || h.transport == XJ_INSTALLER_SOURCE_IDE);
}

int bios_recheck(const XJ_INSTALLER_SOURCE &source, BlockExtent *whole)
{
    if (memcmp(&source, &bios_identity, sizeof(source))) return -ESTALE;
    BlockExtent current;
    if (block_access_resolve(bios_extent.device, bios_extent.generation, &current) ||
        current.physical_generation != bios_extent.physical_generation ||
        current.physical_device != bios_extent.physical_device || current.bytes != bios_extent.bytes || current.start ||
        current.device != current.physical_device)
        return -ESTALE;
    SourceLock  lock;
    const auto &entry = source_devices[current.device];
    if (!entry.valid || entry.disconnected || entry.generation != current.generation || !bios_medium(entry.hardware))
        return -ESTALE;
    *whole = current;
    return 0;
}
} // namespace

// Use the driver's generation-bound registration, never a device name
// supplied by the installer or a presumed primary/secondary drive number.
bool installer_ide_disk(const BlockExtent &disk)
{
    if (disk.device >= kSourceDevices || disk.device != disk.physical_device || disk.start) return false;
    SourceLock  lock;
    const auto &entry = source_devices[disk.device];
    return entry.valid && !entry.disconnected && entry.generation == disk.generation &&
           entry.hardware.transport == XJ_INSTALLER_SOURCE_IDE && !entry.hardware.read_only &&
           entry.hardware.block_size == 512 && entry.hardware.bytes == disk.bytes;
}

int bios_source_begin(const XJ_BIOS_HEADER *header)
{
    if (!header || memcmp(header->magic, "XJBIOS01", 8) || header->esp_lba ||
        (header->block_bytes != 512 && header->block_bytes != 2048) ||
        xj_installer_bytes_zero(header->media_id, sizeof(header->media_id)))
        return -EINVAL;
    bios_header = *header;
    return 0;
}

int bios_source_resolve(XJ_INSTALLER_SOURCE *source)
{
    if (!source || __atomic_load_n(&bios_selected, __ATOMIC_ACQUIRE) || !bios_header.block_bytes) return -EINVAL;
    uint64_t revision;
    {
        SourceLock lock;
        revision = source_revision;
    }
    unsigned matches = 0;
    for (unsigned id = 0; id < kSourceDevices; ++id)
    {
        SourceRegistration entry;
        {
            SourceLock lock;
            entry = source_devices[id];
        }
        const auto &h = entry.hardware;
        if (!entry.valid || entry.disconnected || !bios_medium(h)) continue;
        BlockExtent extent;
        if (block_access_resolve(id, entry.generation, &extent) || extent.physical_device != id || extent.start ||
            extent.bytes != h.bytes)
            return -ESTALE;
        DevfsBlockReference ref{};
        int                 error = devfs_retain_block(id, extent.generation, &ref);
        if (error) return error;
        if (ref.writable || ref.bytes != extent.bytes || ref.sector_size != h.block_size)
            error = -ESTALE;
        else if (vfs_read(ref.node, bios_sector, 0, h.block_size) != h.block_size)
            error = -EIO;
        if (vfs_close(ref.node) || error) return error ? error : -EIO;
        // The CD bootstrap addresses 2 KiB blocks, while byte zero of that
        // very same image holds the USB bootstrap with 512-byte addressing.
        auto *disk = reinterpret_cast<const XJ_BIOS_HEADER *>(bios_sector);
        if (memcmp(disk->magic, bios_header.magic, 8) || disk->block_bytes != 512 || disk->esp_lba ||
            memcmp(disk->media_id, bios_header.media_id, 16) ||
            memcmp(disk->files, bios_header.files, sizeof(disk->files)) || disk->stage_sum != bios_header.stage_sum ||
            disk->stage_lba != bios_header.stage_lba * (bios_header.block_bytes / 512))
            continue;
        if (++matches > 1) return -EEXIST;
        bios_extent                       = extent;
        bios_identity.status              = XJ_INSTALLER_SOURCE_SUPPORTED;
        bios_identity.transport           = h.transport;
        bios_identity.flags               = h.read_only ? XJ_INSTALLER_SOURCE_READ_ONLY : 0;
        bios_identity.physical_block_size = bios_identity.volume_block_size = h.block_size;
        bios_identity.physical_bytes = bios_identity.volume_bytes = extent.bytes;
        bios_identity.volume_kind                                 = XJ_INSTALLER_VOLUME_WHOLE;
    }
    if (matches != 1) return -ENODEV;
    {
        SourceLock lock;
        if (source_revision != revision) return -ESTALE;
    }
    *source = bios_identity;
    __atomic_store_n(&bios_selected, true, __ATOMIC_RELEASE);
    return 0;
}
