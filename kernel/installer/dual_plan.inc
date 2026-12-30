// SPDX-License-Identifier: Apache-2.0
// The firmware mode determines the default only for an unlabelled disk.
// Existing tables are never converted. A BIOS installation always allocates
// its own FAT volume inside the region confirmed by the operator.
static bool bios_session()
{
    return EFI_BC && (EFI_BC->boot_flags & BOOT_FLAG_BIOS);
}

static bool editable_mbr(const Table &t)
{
    return t.scheme == Scheme::Mbr && xjmbr::valid(t.mbr, t.bytes / 512);
}

static bool mbr_target(const Table &t)
{
    return t.scheme == Scheme::Mbr ||
           (t.scheme == Scheme::Empty && bios_session() && t.bytes / 512 <= xjmbr::MaxSectors);
}

static unsigned boot_flags(const Table &t, bool allocated)
{
    unsigned flags = (bios_session() || mbr_target(t)) ? XJ_INST_BOOT_REQUIRED : 0;
    if (mbr_target(t)) flags |= XJ_INST_BOOT_MBR;
    if (t.scheme != Scheme::Empty)
    {
        unsigned blank = 0;
        for (unsigned i = 1; i <= t.count; ++i)
        {
            Entry e{};
            if (!entry(t, i, e) && !e.occupied) ++blank;
        }
        if (blank < (allocated ? 1U : 2U)) flags |= XJ_INST_BOOT_NO_SLOT;
    }
    if (!bios_code_available(t.mbr)) return flags | XJ_INST_BOOT_FOREIGN;
    return flags | XJ_INST_BOOT_AVAILABLE;
}
