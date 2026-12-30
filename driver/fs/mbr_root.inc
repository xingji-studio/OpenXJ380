// SPDX-License-Identifier: Apache-2.0
// Record a signature even when the slots are malformed. A second disk with
// the same signature must not make the first one look unique by failing a
// later check. The data-volume scanner keeps its existing tolerant policy.
struct MbrInventory
{
    uint32_t signature;
    bool     matches;
};
static MbrInventory mbr_disks[256];

static void inventory_mbr(const device_t &disk, size_t id, const uint8_t *sector)
{
    if (id >= 256 || disk.sector_size != 512 || !EFI_BC || !(EFI_BC->boot_flags & BOOT_FLAG_BOUND_ROOT) ||
        !xj_root_binding_is_mbr(&EFI_BC->root_binding))
        return;
    mbr_disks[id] = {xjmbr::read32(sector + 440), xjmbr::valid(sector, disk.size / 512) &&
                                                      xj_root_binding_matches_mbr(&EFI_BC->root_binding, sector)};
}

static int select_mbr_root(const XJ_ROOT_BINDING &binding, size_t &index)
{
    if (!EFI_BC || !(EFI_BC->boot_flags & BOOT_FLAG_ESP_KERNEL_VERIFIED) || !xj_root_binding_valid(&binding) ||
        memcmp(&binding, &EFI_BC->root_binding, sizeof(binding)))
        return -EINVAL;
    if (!partition_inventory_complete) return -EUCLEAN;
    size_t disk = 256;
    for (unsigned id = 0; id < 256; ++id)
    {
        if (mbr_disks[id].signature != xjmbr::read32(binding.bytes + 16)) continue;
        if (disk != 256) return -ENOTUNIQ;
        disk = id;
    }
    if (disk == 256) return -ENOENT;
    if (!mbr_disks[disk].matches) return -EUCLEAN;
    unsigned roots = 0, esps = 0;
    for (size_t i = 0; i < partition_num; ++i)
    {
        const auto &p = partitions[i];
        if (!p.is_used || p.type != p.MBR || p.vdisk_id != disk || p.sector_size != 512) continue;
        uint64_t count = p.ending_lba - p.starting_lba + 1;
        if (p.starting_lba == xjmbr::read32(binding.bytes + 36) && count == xjmbr::read32(binding.bytes + 40))
        {
            ++roots;
            index = i;
        }
        if (p.starting_lba == xjmbr::read32(binding.bytes + 52) && count == xjmbr::read32(binding.bytes + 56)) ++esps;
    }
    return roots == 1 && esps == 1 ? 0 : -EUCLEAN;
}
