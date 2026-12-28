#include <user/environment.h>
#include <user/elf_reader.h>
#include <elf.h>
#include <krlibc.h>

static bool environment_elf_range(uint64_t offset, uint64_t length, size_t size)
{
    return offset <= size && length <= size - offset;
}

static bool environment_elf_note(ElfImageReader &image, uint64_t offset, uint64_t length)
{
    if (!environment_elf_range(offset, length, image.size)) return false;
    uint64_t end = offset + length;
    while (end - offset >= 12)
    {
        uint32_t note[3];
        if (!image.read(offset, note, sizeof(note))) return false;
        offset += sizeof(note);
        uint64_t names = ((uint64_t)note[0] + 3) & ~3ULL;
        uint64_t description = ((uint64_t)note[1] + 3) & ~3ULL;
        if (names > end - offset || description > end - offset - names) break;
        if (note[0] == 6 && note[1] == 4 && note[2] == 0x58454e56)
        {
            char name[6];
            uint32_t version;
            if (!image.read(offset, name, sizeof(name)) ||
                !image.read(offset + names, &version, sizeof(version))) return false;
            if (!memcmp(name, "XJ380", sizeof(name)) && version == 1) return true;
        }
        offset += names + description;
    }
    return false;
}

static bool environment_elf_entry_jump(ElfImageReader &image, const Elf64_Ehdr &header,
                                      uint64_t target)
{
    if (header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phnum > 4096 ||
        !environment_elf_range(header.e_phoff, (uint64_t)header.e_phnum * sizeof(Elf64_Phdr), image.size)) return false;
    for (unsigned i = 0; i < header.e_phnum; ++i)
    {
        Elf64_Phdr program;
        if (!image.read(header.e_phoff + (uint64_t)i * sizeof(program), &program, sizeof(program))) return false;
        if (program.p_type != PT_LOAD || header.e_entry < program.p_vaddr ||
            !environment_elf_range(program.p_offset, program.p_filesz, image.size)) continue;
        uint64_t displacement = header.e_entry - program.p_vaddr;
        if (displacement >= program.p_filesz) continue;
        uint8_t entry[9]; // ENDBR64 followed by the longest supported entry jump.
        uint64_t available = program.p_filesz - displacement, prefix = 0;
        if (available > sizeof(entry)) available = sizeof(entry);
        if (!image.read(program.p_offset + displacement, entry, available)) return false;
        if (available >= 4 && !memcmp(entry, "\xf3\x0f\x1e\xfa", 4)) prefix = 4; // ENDBR64
        if (available - prefix >= 5 && entry[prefix] == 0xe9)
        {
            int32_t relative;
            memcpy(&relative, entry + prefix + 1, sizeof(relative));
            return header.e_entry + prefix + 5 + (int64_t)relative == target;
        }
        if (available - prefix >= 2 && entry[prefix] == 0xeb)
            return header.e_entry + prefix + 2 + (int64_t)(signed char)entry[prefix + 1] == target;
    }
    return false;
}

bool environment_elf_native_entry(ElfImageReader &image)
{
    uint64_t size = image.size;
    if (size < sizeof(Elf64_Ehdr)) return false;
    Elf64_Ehdr header;
    if (!image.read(0, &header, sizeof(header))) return false;
    if (memcmp(header.e_ident, "\177ELF", 4) || header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB) return false;

    // GNU and Linux share OSABI value 3. The XAPI startup note explicitly
    // identifies the native register ABI, including in stripped executables.
    if (header.e_phentsize == sizeof(Elf64_Phdr) && header.e_phnum <= 4096 &&
        environment_elf_range(header.e_phoff, (uint64_t)header.e_phnum * sizeof(Elf64_Phdr), size))
    {
        for (unsigned i = 0; i < header.e_phnum; ++i)
        {
            Elf64_Phdr program;
            if (!image.read(header.e_phoff + (uint64_t)i * sizeof(program), &program, sizeof(program))) return false;
            if (program.p_type == PT_NOTE &&
                environment_elf_note(image, program.p_offset, program.p_filesz)) return true;
            if (image.error) return false;
        }
    }

    // Existing XAPI ELF applications predate the note. Their symbol table
    // identifies xapi_start at the actual entry; an arbitrary Linux symbol
    // named xapi_start elsewhere in the file must not change its ABI.
    if (header.e_shentsize != sizeof(Elf64_Shdr) || header.e_shnum > 4096 ||
        !environment_elf_range(header.e_shoff, (uint64_t)header.e_shnum * sizeof(Elf64_Shdr), size)) return false;
    for (unsigned i = 0; i < header.e_shnum; ++i)
    {
        Elf64_Shdr symbols;
        if (!image.read(header.e_shoff + (uint64_t)i * sizeof(symbols), &symbols, sizeof(symbols))) return false;
        if (symbols.sh_type == SHT_NOTE &&
            environment_elf_note(image, symbols.sh_offset, symbols.sh_size)) return true;
        if (image.error) return false;
        if (symbols.sh_type != SHT_SYMTAB || symbols.sh_link >= header.e_shnum ||
            symbols.sh_entsize != sizeof(Elf64_Sym) || symbols.sh_size % sizeof(Elf64_Sym) ||
            !environment_elf_range(symbols.sh_offset, symbols.sh_size, size)) continue;
        Elf64_Shdr strings;
        if (!image.read(header.e_shoff + (uint64_t)symbols.sh_link * sizeof(strings), &strings, sizeof(strings)))
            return false;
        if (strings.sh_type != SHT_STRTAB || !environment_elf_range(strings.sh_offset, strings.sh_size, size))
            continue;
        for (uint64_t offset = 0; offset < symbols.sh_size; offset += sizeof(Elf64_Sym))
        {
            Elf64_Sym symbol;
            if (!image.read(symbols.sh_offset + offset, &symbol, sizeof(symbol))) return false;
            if (symbol.st_shndx != SHN_UNDEF &&
                (symbol.st_info & 15) == STT_FUNC && symbol.st_name <= strings.sh_size &&
                strings.sh_size - symbol.st_name >= 11)
            {
                char name[11];
                if (!image.read(strings.sh_offset + symbol.st_name, name, sizeof(name))) return false;
                if (!memcmp(name, "xapi_start", sizeof(name)) &&
                    (symbol.st_value == header.e_entry ||
                     environment_elf_entry_jump(image, header, symbol.st_value))) return true;
                if (image.error) return false;
            }
        }
    }
    return false;
}

bool environment_elf_native_entry(const void *bytes, size_t size)
{
    if (bytes == nullptr) return false;
    ElfImageReader image(bytes, size);
    return environment_elf_native_entry(image);
}
