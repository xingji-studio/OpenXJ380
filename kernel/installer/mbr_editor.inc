// SPDX-License-Identifier: Apache-2.0
// Included in the opt-in partition editor. Never interpret MBR bytes as GPT
// entries. BIOS code publication is a separate, final installer operation.
static bool mbr_valid(const Table &t)
{
    return t.scheme == Scheme::Mbr && t.bytes % 512 == 0 && t.count == 4 && xjmbr::valid(t.mbr, t.bytes / 512) &&
           !equal(t.primary, "EFI PART", 8) && !equal(t.backup, "EFI PART", 8);
}

int initialize_mbr(uint64_t bytes, const uint8_t *identity, Table &t)
{
    if (!identity || bytes % 512 || bytes / 512 < 4096 || bytes / 512 > xjmbr::MaxSectors) return Invalid;
    zero(&t, sizeof(t));
    t.scheme = Scheme::Mbr;
    t.bytes  = bytes;
    t.count  = 4;
    t.first  = Alignment;
    t.last   = bytes / 512 - 1;
    put32(t.mbr + 440, get32(identity) ? get32(identity) : 1);
    t.mbr[510]    = 0x55;
    t.mbr[511]    = 0xaa;
    t.fingerprint = fingerprint(t);
    return 0;
}

static uint8_t mbr_type(Filesystem fs, bool esp)
{
    if (esp) return fs == Filesystem::Fat32 ? 0xef : 0;
    switch (fs)
    {
    case Filesystem::Ext4: return 0x83;
    case Filesystem::Fat32: return 0x0c;
    case Filesystem::Ntfs:
    case Filesystem::ExFat: return 7;
    default: return 0;
    }
}

static void mbr_chs(uint8_t *p, uint64_t lba)
{
    // Conventional translated geometry for legacy readers. EDD uses LBA.
    uint64_t cylinder = lba / (255 * 63);
    p[0]              = cylinder > 1023 ? 254 : (lba / 63) % 255;
    p[1]              = cylinder > 1023 ? 255 : (lba % 63 + 1) | ((cylinder >> 2) & 0xc0);
    p[2]              = cylinder > 1023 ? 255 : cylinder & 255;
}

static void mbr_fill(uint8_t *p, uint8_t type, uint64_t first, uint64_t count)
{
    p[4] = type;
    mbr_chs(p + 1, first);
    mbr_chs(p + 5, first + count - 1);
    put32(p + 8, first);
    put32(p + 12, count);
}

static int mbr_create(Table &t, uint64_t first, uint64_t sectors, Filesystem fs, bool esp, unsigned &number)
{
    uint8_t type = mbr_type(fs, esp);
    if (!mbr_valid(t) || !type || !sectors || first < Alignment || first % Alignment || sectors % Alignment ||
        first >= t.bytes / 512 || sectors > t.bytes / 512 - first || !free_range(t, first, first + sectors - 1))
        return Invalid;
    for (unsigned i = 0; i < 4; ++i)
    {
        auto *p = t.mbr + 446 + i * 16;
        if (p[4]) continue;
        mbr_fill(p, type, first, sectors);
        number        = i + 1;
        t.fingerprint = fingerprint(t);
        return 0;
    }
    return NoSpace;
}

static int mbr_change(Table &t, unsigned number, Filesystem fs, bool remove)
{
    Entry e;
    if (!mbr_valid(t) || entry(t, number, e) || !e.occupied) return Invalid;
    auto *p = t.mbr + 446 + (number - 1) * 16;
    if (remove)
        zero(p, 16);
    else
    {
        uint8_t type = mbr_type(fs, e.esp);
        if (!type) return Invalid;
        p[4] = type;
    }
    t.fingerprint = fingerprint(t);
    return 0;
}

static int mbr_split(Table &t, unsigned number, unsigned &esp_number)
{
    Entry e;
    if (!mbr_valid(t) || entry(t, number, e) || !e.occupied || e.esp) return Invalid;
    constexpr uint64_t boot  = DefaultEspBytes / 512;
    const uint64_t     first = xjmbr::install_first(e.first), end = xjmbr::install_end(e.last + 1);
    if (end < first + boot + 32 * Alignment) return NoSpace;
    bool active = false;
    for (unsigned i = 0; i < 4; ++i)
        if (t.mbr[446 + 16 * i]) active = true;
    for (unsigned i = 0; i < 4; ++i)
    {
        auto *p = t.mbr + 446 + i * 16;
        if (p[4]) continue;
        auto *root = t.mbr + 446 + (number - 1) * 16;
        p[0]       = active ? root[0] : 0x80;
        root[0]    = 0;
        mbr_fill(p, 0xef, first, boot);
        mbr_fill(root, 0x83, first + boot, end - first - boot);
        esp_number    = i + 1;
        t.fingerprint = fingerprint(t);
        return 0;
    }
    return NoSpace;
}

static int mbr_commit(const Device &d, const Table &before, const Table &after, Table &scratch)
{
    if (&scratch == &before || &scratch == &after || !d.write || !d.flush || !d.read || d.bytes != before.bytes ||
        after.bytes != before.bytes || !mbr_valid(after) || (before.scheme != Scheme::Empty && !mbr_valid(before)) ||
        !equal(before.mbr, after.mbr, 440) || !equal(before.mbr + 444, after.mbr + 444, 2) ||
        (get32(before.mbr + 440) && get32(after.mbr + 440) != get32(before.mbr + 440)) ||
        !equal(before.primary, after.primary, 512) || !equal(before.backup, after.backup, 512))
        return Invalid;
    int error = load(d, scratch);
    if (error) return error;
    if (!same(before, scratch)) return Stale;
    if (!d.flush(d.context) || !d.write(d.context, 0, after.mbr, 512) || !d.flush(d.context)) return Io;
    error = load(d, scratch);
    return error ? error : same(after, scratch) ? 0 : Io;
}
