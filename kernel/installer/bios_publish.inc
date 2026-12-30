// SPDX-License-Identifier: Apache-2.0
static_assert(sizeof(XJ_BIOS_HEADER) == 86 && XJ_BIOS_STAGE_BYTES <= partition::MiB);
static_assert(sizeof(FactoryContext::source_buffer) >= XJ_BIOS_STAGE_BYTES);

static bool bios_firmware()
{
    return EFI_BC && (EFI_BC->boot_flags & BOOT_FLAG_BIOS);
}

static bool new_bios_volume(const FactoryContext *c)
{
    const auto &plan   = *c->options.partition;
    const auto &layout = c->layout;
    if (plan.reuse_esp || plan.separate_disk || c->options.filesystem != 2 ||
        c->options.esp_bytes != partition::DefaultEspBytes || layout.esp_last_lba + 1 != layout.root_first_lba ||
        layout.esp_first_lba < partition::Alignment || layout.root_first_lba > (1ULL << 48) ||
        !bios_code_available(plan.before.mbr))
        return false;

    // Every existing slot outside the selected interval must stay intact.
    for (unsigned i = 1; i <= plan.before.count; ++i)
    {
        partition::Entry old{};
        if (partition::entry(plan.before, i, old)) return false;
        if (!old.occupied) continue;
        if (i == plan.root_number)
        {
            const bool mbr = plan.before.scheme == partition::Scheme::Mbr;
            if (old.esp || layout.esp_first_lba != (mbr ? xjmbr::install_first(old.first) : old.first) ||
                layout.root_last_lba + 1 != (mbr ? xjmbr::install_end(old.last + 1) : old.last + 1))
                return false;
        }
        else if (i == plan.esp_number || (old.first <= layout.root_last_lba && old.last >= layout.esp_first_lba))
            return false;
    }
    return true;
}

static void mbr_identity(const PartitionInstall &plan, DiskIdentities &ids)
{
    ids = {};
    memcpy(ids.disk, plan.after.mbr + 440, 4);
    auto describe = [&plan](uint8_t *out, unsigned number) {
        const uint8_t *p = xjmbr::slot(plan.after.mbr, number - 1);
        out[0]           = uint8_t(number);
        memcpy(out + 4, p + 8, 8);
        out[12] = p[4];
    };
    describe(ids.root, plan.root_number);
    describe(ids.esp, plan.esp_number);
}

static bool bios_stage(FactoryContext *c)
{
    // The last MiB of the new partition is outside the FAT32 BPB. Do not
    // assume a free post-MBR gap or use a sector of a pre-existing ESP.
    uint64_t    offset = c->esp_reader.offset + c->esp_reader.bytes;
    const auto *stage  = _binary_out_dual_stage_bin_start;
    return offset + partition::MiB == c->root_reader.offset && write(c, offset, stage, XJ_BIOS_STAGE_BYTES) &&
           flush(c) && read(c, offset, c->source_buffer, XJ_BIOS_STAGE_BYTES) &&
           !memcmp(c->source_buffer, stage, XJ_BIOS_STAGE_BYTES);
}

static int publish_bios_code(FactoryContext *c)
{
    const auto &plan   = *c->options.partition;
    auto       *sector = c->gpt->mbr;
    auto       *back   = c->readback->mbr;
    if (!read(c, 0, sector, 512)) return -EIO;
    if (memcmp(sector, plan.after.mbr, 512)) return -ESTALE;
    memcpy(sector, _binary_out_dual_mbr_bin_start, XJ_BIOS_CODE_BYTES);
    XJ_BIOS_HEADER header;
    memcpy(&header, sector, sizeof(header));
    header.esp_lba    = c->layout.esp_first_lba;
    header.esp_blocks = uint32_t(c->layout.esp_last_lba - header.esp_lba + 1);
    header.stage_lba  = header.esp_lba + c->esp_reader.bytes / 512;
    const auto *stage = _binary_out_dual_stage_bin_start;
    header.stage_sum  = 0;
    for (unsigned i = 0; i < XJ_BIOS_STAGE_BYTES; i += 2)
        header.stage_sum += stage[i] | (uint16_t(stage[i + 1]) << 8);
    memcpy(sector, &header, sizeof(header));
    if (!write(c, 0, sector, 512) || !flush(c) || !read(c, 0, back, 512) || memcmp(back, sector, 512)) return -EIO;
    write_serial_fmt("FACTORY: BIOS verified stage=%llu esp=%llu sectors=%u\n", header.stage_lba, header.esp_lba,
                     header.esp_blocks);
    return 0;
}
