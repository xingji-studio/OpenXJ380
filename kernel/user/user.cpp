#include <input_method.h>
#include <user/auth.h>
#include <user/permissions.h>
#include <user/special_permissions.h>
#include <user/process_launch.h>
#include <user/environment.h>
#include <user/elf_reader.h>
#include <user/linux_trace.h>
#include "../build_settings.h"
#include <ahci/ahci.h>
#include <efi/boot.h>
#include <efi/efi.h>
#include <efi/fbc.h>
#include <elf.h>
#include <epf.h>
#include <errno.h>
#include <fs/fatfs/fatfs.h>
#include <fs/partition.h>
#include <fs/vfs/devfs.h>
#include <fs/vfs/vfs.h>
#include <krlibc.h>
#include <mm/frame.h>
#include <mm/uaccess.h>
#include <pci/pci.h>
#include <proto.hpp>
#include <ps2/keyboard.h>
#include <rtc.h>
#include <stdint.h>
#include <syscall/native_launch_constraints.h>
#include <syscall/syscall.h>
#include <task/pcb.h>
#include <task/process_preparation.h>
#include <task/scheduler.h>
#include <user/user.h>
#include <user/runfile.h>
#include <cpu/lock.h>
#include <cpu/regio.h>

char *current_user_envp[100] = {
    ENVP_SYSTEM_VERSION,
    (char *)"PATH=/usr/local/sbin:/usr/sbin:/sbin:/usr/bin:/bin:/apps:/system",//像不像
    NULL // 必须以NULL结尾
};

UserInfo *current_user = NULL;

UserInfo root_user = {
    .name = "Root",
    .user_type = XUT_Root,
    .envp = current_user_envp,
    .envc = 2,
};

static uint32_t stable_user_name_id(const char *name)
{
    uint32_t hash = 2166136261u;
    if (name == NULL || name[0] == '\0') return 1000;
    for (const unsigned char *p = (const unsigned char *)name; *p != '\0'; p++)
    {
        hash ^= *p;
        hash *= 16777619u;
    }
    return 1000u + (hash % 60000u);
}

uint32_t user_uid(const UserInfo *user)
{
    if (user == NULL) return 0;
    switch (user->user_type)
    {
    case XUT_Root:
    case XUT_System:
    case XUT_Admin:
        return 0;
    case XUT_Visitor:
        return 65534;
    case XUT_Custom:
    default:
        return stable_user_name_id(user->name);
    }
}

uint32_t user_gid(const UserInfo *user)
{
    if (user == NULL) return 0;
    switch (user->user_type)
    {
    case XUT_Root:
    case XUT_System:
    case XUT_Admin:
        return 0;
    case XUT_Visitor:
        return 65534;
    case XUT_Custom:
    default:
        return user_uid(user);
    }
}

UserInfo *task_effective_user()
{
    tcb_t task = get_current_task();
    if (task != NULL && task->task_level == TASK_APPLICATION_LEVEL && task->parent_group != NULL)
        return &task->parent_group->permission_user;
    if (task != NULL && task->user_info != NULL) return task->user_info;
    if (current_user != NULL) return current_user;
    return &root_user;
}

static bool append_cmdline_char(char *cmdline, size_t cmdline_size, char **cursor, char ch)
{
    if (cmdline == NULL || cursor == NULL || *cursor == NULL) return false;

    size_t used = (size_t)(*cursor - cmdline);
    if (used + 1 >= cmdline_size) return false;

    **cursor = ch;
    (*cursor)++;
    **cursor = '\0';
    return true;
}

static bool append_cmdline_arg(char *cmdline, size_t cmdline_size, char **cursor, const char *arg)
{
    if (cmdline == NULL || cursor == NULL || *cursor == NULL || arg == NULL) return false;

    bool quote = arg[0] == '\0';
    for (const char *p = arg; *p != '\0'; p++)
    {
        if (*p == ' ' || *p == '\'' || *p == '"' || *p == '\\')
        {
            quote = true;
            break;
        }
    }

    if (quote && !append_cmdline_char(cmdline, cmdline_size, cursor, '"')) return false;
    for (const char *p = arg; *p != '\0'; p++)
    {
        if (quote && (*p == '"' || *p == '\\') &&
            !append_cmdline_char(cmdline, cmdline_size, cursor, '\\'))
        {
            return false;
        }
        if (!append_cmdline_char(cmdline, cmdline_size, cursor, *p)) return false;
    }
    if (quote && !append_cmdline_char(cmdline, cmdline_size, cursor, '"')) return false;
    if (!append_cmdline_char(cmdline, cmdline_size, cursor, ' ')) return false;
    return true;
}

static uint64_t set_current_user_from_info(UserInfo *info)
{
    if (info == NULL) return 0;
    if (current_user == NULL) current_user = (UserInfo *)malloc(sizeof(UserInfo));
    if (current_user == NULL) return 0;
    UserInfo snapshot = *info;
    memset(snapshot.password, 0, sizeof(snapshot.password));
    snapshot.envc = 2;
    snapshot.envp = current_user_envp;
    return permissions_session_publish(&snapshot);
}

void user_session_set_ready(bool ready)
{
    permissions_session_set_ready(ready);
    if (ready) environment_start_worker();
}

void user_session_use_root()
{
    user_session_set_ready(false);
    set_current_user_from_info(&root_user);
}

void user_session_use_login()
{
    user_session_set_ready(false);
    UserInfo login_user;
    memset(&login_user, 0, sizeof(login_user));
    strcpy(login_user.name, "Login");
    login_user.user_type = XUT_Visitor;
    set_current_user_from_info(&login_user);
}

bool user_session_needs_oobe()
{
    return user_auth_oobe_state() == 1;
}

int user_session_list(UserInfo *out, int max_count)
{
    return user_auth_list(out, max_count);
}

static int activate_account(UserInfo *info, uint64_t *generation)
{
    user_session_set_ready(false);
    const uint64_t candidate = set_current_user_from_info(info);
    if (!candidate || !init_user_profile(info->name)) return -EIO;
    (void)special_permissions_load_user(info->name);
    *generation = candidate;
    return 0;
}

int user_session_login(const char *username, const char *password, uint64_t *generation)
{
    *generation = 0;
    UserInfo info = {};
    int error = user_auth_login(username, password, &info);
    return error ? error : activate_account(&info, generation);
}

int user_session_create_first(const char *username, const char *password, uint64_t *generation)
{
    *generation = 0;
    UserInfo info = {};
    int error = user_auth_create_first(username, password, &info);
    return error ? error : activate_account(&info, generation);
}

void init_user()
{
}

void copy_args(char *dst[], char *src[], int n)
{
    for (int i = 0; i < n; i++)
    {
        dst[i] = NULL;
        if (src[i] != NULL)
        {
            size_t len = strlen(src[i]);
            dst[i] = (char *)malloc(len + 1);
            if (dst[i] == NULL)
            {
                for (int j = 0; j < i; ++j)
                {
                    if (dst[j] != NULL)
                    {
                        free(dst[j]);
                        dst[j] = NULL;
                    }
                }
                return;
            }
            memcpy(dst[i], src[i], len + 1);
        }
    }
}

void get_thread_name_from_filepath(char *path, char *name)
{
    if (path == NULL || name == NULL)
    {
        return;
    }

    char *start = path;
    for (char *p = path; *p != '\0'; p++)
    {
        if (*p == '\\' || *p == '/' || *p == '|') start = p + 1;
    }

    size_t i = 0;
    while (start[i] != '\0' && start[i] != '.' && i < 31)
    {
        name[i] = start[i];
        i++;
    }
    name[i] = '\0';
}
void *aligned_malloc(size_t size, size_t alignment)
{
    // 分配额外空间用于存储原始指针
    size_t extra    = alignment - 1 + sizeof(void *);
    void  *original = malloc(size + extra);

    if (!original) return nullptr;

    // 计算对齐后的地址
    void *aligned = (void *)(((uintptr_t)original + sizeof(void *) + alignment - 1) & ~(alignment - 1));

    // 在aligned指针前保存original指针
    ((void **)aligned)[-1] = original;

    return aligned;
}

#define USER_DYN_MAIN_BASE 0x0000000040000000UL
#define USER_INTERP_BASE   0x0000000060000000UL

typedef struct loaded_user_elf
{
    uint64_t map_start;
    uint64_t map_end;
    uint64_t load_bias;
    uint64_t entry;
    uint64_t phdr;
    uint64_t phent;
    uint64_t phnum;
} loaded_user_elf_t;

static void free_file_image(uint8_t *buf, uint64_t size)
{
    if (buf == NULL || size == 0) return;
    free_frames((uint64_t)virt_to_phys((uint64_t)buf), size / PAGE_SIZE + (size % PAGE_SIZE != 0));
}

static int read_vfs_file(vfs_node_t file, uint8_t **out, uint64_t *out_size)
{
    if (file == NULL || out == NULL || out_size == NULL) return -EINVAL;
    uint64_t size = file->size;
    if (size == 0) return -ENOEXEC;
    if (size > ~0ULL - (PAGE_SIZE - 1)) return -EFBIG;

    // Identify EPF before allocating its complete file buffer, so an invalid
    // oversized file cannot exhaust contiguous physical memory first.
    if (size > EPF_MAX_FILE_SIZE)
    {
        uint8_t magic[4];
        if (vfs_read(file, magic, 0, sizeof(magic)) != sizeof(magic)) return -EIO;
        if (epf_has_magic(magic, sizeof(magic))) return -EFBIG;
    }

    uint64_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t phys = alloc_frames(pages);
    if (phys == 0) return -ENOMEM;
    uint8_t *buf = (uint8_t *)phys_to_virt(phys);
    if (buf == NULL)
    {
        free_frames(phys, pages);
        return -ENOMEM;
    }
    memset(buf, 0, pages * PAGE_SIZE);

    size_t got = vfs_read(file, buf, 0, size);
    if (got != size)
    {
        int error = permissions_file_error();
        write_serial_fmt("ELF: read incomplete inode=%llu requested=%llu returned=%llu current-size=%llu "
                         "type=%u fsid=%u error=%d\n",
                         (unsigned long long)file->inode, (unsigned long long)size,
                         (unsigned long long)got, (unsigned long long)file->size,
                         (unsigned)file->type, (unsigned)file->fsid, error);
        free_file_image(buf, size);
        return error ? -error : -EIO;
    }

    *out = buf;
    *out_size = size;
    return 0;
}

static int read_elf_file_range(vfs_node_t file, uint64_t offset, void *output, size_t length)
{
    size_t got = vfs_read(file, (uint8_t *)output, offset, length);
    if (got == length) return 0;
    int error = permissions_file_error();
    write_serial_fmt("ELF: read incomplete inode=%llu offset=%llu requested=%llu returned=%llu error=%d\n",
                     (unsigned long long)file->inode, (unsigned long long)offset,
                     (unsigned long long)length, (unsigned long long)got, error);
    return error ? -error : -EIO;
}

struct ElfVfsSource
{
    static constexpr size_t TRANSFER_BYTES = 1024 * 1024;
    vfs_node_t file;
    uint64_t size;
    uint8_t *cache = nullptr;
    uint64_t cache_offset = 0;
    size_t cached = 0;

    explicit ElfVfsSource(const char *path) : file(path ? vfs_open(path) : nullptr), size(file ? file->size : 0) {}

    ~ElfVfsSource()
    {
        free(cache);
        if (file) vfs_close(file);
    }

    ElfVfsSource(const ElfVfsSource &) = delete;
    ElfVfsSource &operator=(const ElfVfsSource &) = delete;

    static int read(void *context, uint64_t offset, void *output, size_t length)
    {
        auto &source = *(ElfVfsSource *)context;
        uint8_t *destination = (uint8_t *)output;
        // Small metadata reads share one page. Segment/table transfers remain
        // bounded, without putting a large buffer on the loader's kernel stack.
        while (length)
        {
            size_t count = min(length, TRANSFER_BYTES);
            if (length <= PAGE_SIZE)
            {
                if (!source.cache)
                {
                    source.cache = (uint8_t *)malloc(PAGE_SIZE);
                    if (!source.cache) return -ENOMEM;
                }
                uint64_t base = offset & ~(PAGE_SIZE - 1);
                if (!source.cached || source.cache_offset != base)
                {
                    source.cached = 0;
                    size_t bytes = min((uint64_t)PAGE_SIZE, source.size - base);
                    int error = read_elf_file_range(source.file, base, source.cache, bytes);
                    if (error) return error;
                    source.cache_offset = base;
                    source.cached = bytes;
                }
                count = min(length, source.cached - (size_t)(offset - base));
                memcpy(destination, source.cache + offset - base, count);
            }
            else
            {
                int error = read_elf_file_range(source.file, offset, destination, count);
                if (error) return error;
            }
            offset += count;
            destination += count;
            length -= count;
        }
        return 0;
    }
};

static bool elf_range_in_file(uint64_t offset, uint64_t size, uint64_t file_size)
{
    return offset <= file_size && size <= file_size - offset;
}

static int find_elf_interpreter(ElfImageReader &image, char *interp, size_t interp_size)
{
    if (interp == NULL || interp_size == 0) return -EINVAL;
    interp[0] = '\0';

    uint64_t file_size = image.size;
    if (file_size < sizeof(Elf64_Ehdr)) return -ENOEXEC;
    Elf64_Ehdr header;
    if (!image.read(0, &header, sizeof(header))) return image.error;
    const Elf64_Ehdr *ehdr = &header;
    if (ehdr->e_phentsize != sizeof(Elf64_Phdr) || ehdr->e_phnum == 0 || ehdr->e_phoff % 8 ||
        !elf_range_in_file(ehdr->e_phoff, (uint64_t)ehdr->e_phnum * ehdr->e_phentsize, file_size)) return -ENOEXEC;

    for (int i = 0; i < ehdr->e_phnum; i++)
    {
        Elf64_Phdr program;
        if (!image.read(ehdr->e_phoff + (uint64_t)i * sizeof(program), &program, sizeof(program))) return image.error;
        if (program.p_type != PT_INTERP) continue;
        if (interp[0] != '\0') return -ENOEXEC;
        if (program.p_filesz == 0 || program.p_filesz >= interp_size) return -ENAMETOOLONG;
        if (!elf_range_in_file(program.p_offset, program.p_filesz, file_size)) return -ENOEXEC;
        if (!image.read(program.p_offset, interp, program.p_filesz)) return image.error;
        if (interp[program.p_filesz - 1] != '\0' || program.p_filesz < 2 ||
            memchr(interp, '\0', program.p_filesz - 1) != NULL) return -ENOEXEC;
        interp[program.p_filesz] = '\0';
    }

    return 0;
}

static bool zero_user_elf_range(page_directory_t *directory, uint64_t address, uint64_t length)
{
    // The image is still private to its loader. Its mapped pages are stable,
    // while the current thread keeps using its own process CR3 and stack.
    // Clearing through the direct map permits a timer switch between pages.
    for (uint64_t done = 0; done < length;)
    {
        uint64_t current = address + done;
        uint64_t physical = translate_address(directory, current);
        if (!physical) return false;
        void *destination = phys_to_virt(physical);
        if (!destination) return false;
        uint64_t count = min(length - done, PAGE_SIZE - (current & (PAGE_SIZE - 1)));
        memset(destination, 0, count);
        done += count;
    }
    return true;
}

static int load_user_elf_image(ElfImageReader &image, pcb_t group, const char *name,
                               uint64_t dyn_base, loaded_user_elf_t *out, bool native_image = false,
                               bool linux_image = false)
{
    if (group == NULL || out == NULL) return -EINVAL;

    uint64_t file_size = image.size;
    if (file_size < sizeof(Elf64_Ehdr)) return -ENOEXEC;
    Elf64_Ehdr header;
    if (!image.read(0, &header, sizeof(header))) return image.error;
    const Elf64_Ehdr *ehdr = &header;
    if (memcmp(ehdr->e_ident, "\177ELF", 4) || ehdr->e_phoff % 8 ||
        ehdr->e_phentsize != sizeof(Elf64_Phdr) ||
        ehdr->e_phnum == 0 ||
        ehdr->e_phnum > file_size / sizeof(Elf64_Phdr) ||
        !elf_range_in_file(ehdr->e_phoff, (uint64_t)ehdr->e_phnum * ehdr->e_phentsize, file_size))
    {
        write_serial_fmt("ELF load reject %s: size=%llu magic=%02x %02x %02x %02x type=%u machine=%u phoff=%llu phnum=%u phentsize=%u\n",
                         name != NULL ? name : "(null)",
                         file_size,
                         ehdr->e_ident[0], ehdr->e_ident[1], ehdr->e_ident[2], ehdr->e_ident[3],
                         elf_range_in_file(0, sizeof(Elf64_Ehdr), file_size) ? ehdr->e_type : 0,
                         elf_range_in_file(0, sizeof(Elf64_Ehdr), file_size) ? ehdr->e_machine : 0,
                         elf_range_in_file(0, sizeof(Elf64_Ehdr), file_size) ? ehdr->e_phoff : 0,
                         elf_range_in_file(0, sizeof(Elf64_Ehdr), file_size) ? ehdr->e_phnum : 0,
                         elf_range_in_file(0, sizeof(Elf64_Ehdr), file_size) ? ehdr->e_phentsize : 0);
        return -ENOEXEC;
    }

    if (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN)
    {
        write_serial_fmt("ELF load reject %s: unsupported type=%u\n", name != NULL ? name : "(null)", ehdr->e_type);
        return -ENOEXEC;
    }

    if (native_image && (ehdr->e_ident[EI_CLASS] != ELFCLASS64 || ehdr->e_ident[EI_DATA] != ELFDATA2LSB ||
        ehdr->e_ident[EI_VERSION] != EV_CURRENT || ehdr->e_version != EV_CURRENT ||
        ehdr->e_machine != EM_X86_64 || ehdr->e_ehsize != sizeof(Elf64_Ehdr) || ehdr->e_phnum > 64))
        return -ENOEXEC;
    // Retain the validated table across all mapping/copy/permission passes.
    // Only ELF metadata and one transfer block are resident, not the full file.
    struct LoadBuffers
    {
        Elf64_Phdr *programs = nullptr;
        uint8_t *transfer = nullptr;
        uint64_t transfer_physical = 0;
        size_t transfer_pages = 0;
        ~LoadBuffers()
        {
            if (transfer_physical) free_frames(transfer_physical, transfer_pages);
            else free(transfer);
            free(programs);
        }
    } buffers;
    size_t table_size = (size_t)ehdr->e_phnum * sizeof(Elf64_Phdr);
    buffers.programs = (Elf64_Phdr *)malloc(table_size);
    if (!buffers.programs) return -ENOMEM;
    if (!image.read(ehdr->e_phoff, buffers.programs, table_size)) return image.error;
    const Elf64_Phdr *phdrs = buffers.programs;
    uint64_t load_bias = ehdr->e_type == ET_DYN ? dyn_base : 0;
    uint64_t load_start = ~0ULL;
    uint64_t load_end = 0;
    bool entry_is_executable = false;

    for (int i = 0; i < ehdr->e_phnum; i++)
    {
        if (phdrs[i].p_type != PT_LOAD) continue;
        if (native_image)
        {
            uint64_t alignment = phdrs[i].p_align;
            if (!(phdrs[i].p_flags & PF_R) || (phdrs[i].p_flags & (PF_W | PF_X)) == (PF_W | PF_X) ||
                (alignment > 1 && ((alignment & (alignment - 1)) || load_bias % alignment ||
                 ((phdrs[i].p_vaddr - phdrs[i].p_offset) & (alignment - 1))))) return -ENOEXEC;
        }
        if (phdrs[i].p_filesz > phdrs[i].p_memsz ||
            !elf_range_in_file(phdrs[i].p_offset, phdrs[i].p_filesz, file_size))
        {
            write_serial_fmt("ELF load reject %s: bad PT_LOAD index=%d offset=%llu filesz=%llu memsz=%llu file_size=%llu\n",
                             name != NULL ? name : "(null)",
                             i,
                             phdrs[i].p_offset,
                             phdrs[i].p_filesz,
                             phdrs[i].p_memsz,
                             file_size);
            return -ENOEXEC;
        }

        if (phdrs[i].p_vaddr > ~0ULL - load_bias) return -ENOEXEC;
        uint64_t seg_start = load_bias + phdrs[i].p_vaddr;
        if (phdrs[i].p_memsz == 0 || check_user_overflow(seg_start, phdrs[i].p_memsz) || seg_start < PAGE_SIZE)
            return -ENOEXEC;
        uint64_t seg_end = seg_start + phdrs[i].p_memsz;
        if ((phdrs[i].p_flags & PF_X) != 0 && ehdr->e_entry <= ~0ULL - load_bias)
        {
            uint64_t entry = load_bias + ehdr->e_entry;
            if (entry >= seg_start && entry < seg_end) entry_is_executable = true;
        }
        load_start = min(load_start, (uint64_t)PADDING_DOWN(seg_start, PAGE_SIZE));
        load_end = max(load_end, (uint64_t)PADDING_UP(seg_end, PAGE_SIZE));
    }

    if (load_start == ~0ULL || load_end <= load_start ||
        check_user_overflow(load_start, load_end - load_start) || !entry_is_executable)
    {
        write_serial_fmt("ELF load reject %s: no loadable segments\n", name != NULL ? name : "(null)");
        return -ENOEXEC;
    }

    // Linux PT_LOAD entries are ordered by virtual address. A relocated
    // dynamic table can be far from the text, with room for the interpreter
    // in between. Split Linux VMAs at permission changes so fork can retain
    // immutable text without sharing a writable data page with the child.
    struct LoadRange
    {
        uint64_t start, end, mapped_end;
        vma_t *vma;
        unsigned permissions;
    };
    struct ImageMapping
    {
        pcb_t process;
        LoadRange *ranges;
        size_t count = 0;
        bool committed = false;
        ~ImageMapping()
        {
            // The address space is still private. Roll back only the pages
            // and reservations we inserted, including a partial last range.
            while (!committed && count)
            {
                LoadRange &range = ranges[--count];
                if (range.vma)
                {
                    vma_remove(&process->vma_manager, range.vma);
                    vma_free(range.vma);
                }
                if (range.mapped_end > range.start)
                    unmap_page_range(process->pagedir, range.start, range.mapped_end - range.start);
            }
            free(ranges);
        }
    } mapping{group, (LoadRange *)malloc(sizeof(LoadRange) * 2 * ehdr->e_phnum)};
    if (!mapping.ranges) return -ENOMEM;
    if (native_image)
    {
        // The native ABI reserves its complete span, including NX padding.
        if (load_end - load_start > (64ULL << 20) ||
            vma_find_intersection(&group->vma_manager, load_start, load_end) != NULL) return -ENOEXEC;
        for (uint64_t address = load_start; address < load_end; address += PAGE_SIZE)
            if (translate_address(group->pagedir, address)) return -EEXIST;
        mapping.ranges[mapping.count++] = {load_start, load_end, load_start, nullptr, PF_R | PF_W | PF_X};
    }
    else
    {
        // Sweep the at most 2 * phnum page boundaries in address order.
        // A segment can start on the previous segment's last page. Only that
        // overlap receives the union of their permissions.
        uint64_t cursor = load_start, covered = 0, writable = 0, executable = 0;
        auto emit_until = [&](uint64_t limit)
        {
            while (cursor < limit && cursor < covered)
            {
                uint64_t end = min(limit, covered);
                unsigned permissions = PF_R;
                if (cursor < writable)
                {
                    permissions |= PF_W;
                    end = min(end, writable);
                }
                if (cursor < executable)
                {
                    permissions |= PF_X;
                    end = min(end, executable);
                }
                if (mapping.count && mapping.ranges[mapping.count - 1].end == cursor &&
                    mapping.ranges[mapping.count - 1].permissions == permissions)
                    mapping.ranges[mapping.count - 1].end = end;
                else
                    mapping.ranges[mapping.count++] = {cursor, end, cursor, nullptr, permissions};
                cursor = end;
            }
            cursor = limit;
        };
        for (int i = 0; i < ehdr->e_phnum; ++i)
        {
            if (phdrs[i].p_type != PT_LOAD) continue;
            uint64_t address = load_bias + phdrs[i].p_vaddr;
            uint64_t start = PADDING_DOWN(address, PAGE_SIZE);
            uint64_t end = PADDING_UP(address + phdrs[i].p_memsz, PAGE_SIZE);
            if (start < cursor) return -ENOEXEC;
            emit_until(start);
            covered = max(covered, end);
            if (!linux_image || (phdrs[i].p_flags & PF_W)) writable = max(writable, end);
            if (!linux_image || (phdrs[i].p_flags & PF_X)) executable = max(executable, end);
        }
        emit_until(covered);
    }
    uint64_t mapped_bytes = 0;
    for (size_t i = 0; i < mapping.count; ++i)
    {
        const LoadRange &range = mapping.ranges[i];
        mapped_bytes += range.end - range.start;
        if (mapped_bytes > (1ULL << 30)) return -ENOEXEC;
    }

    size_t transfer_bytes = 64 * 1024;
    const size_t preferred_transfers[] = {ElfVfsSource::TRANSFER_BYTES, 128 * 1024};
    for (size_t bytes : preferred_transfers)
    {
        // A contiguous, page-aligned buffer lets the block layer DMA a full
        // ext4 read run directly. Fall back to smaller buffers under pressure.
        if (file_size < bytes) continue;
        uint64_t physical = alloc_frames(bytes / PAGE_SIZE);
        if (!physical) continue;
        if (void *buffer = phys_to_virt(physical))
        {
            buffers.transfer = static_cast<uint8_t *>(buffer);
            buffers.transfer_physical = physical;
            buffers.transfer_pages = bytes / PAGE_SIZE;
            transfer_bytes = bytes;
            break;
        }
        free_frames(physical, bytes / PAGE_SIZE);
    }
    if (!buffers.transfer) buffers.transfer = (uint8_t *)malloc(transfer_bytes);
    if (!buffers.transfer) return -ENOMEM;

    // Load through an unpublished writable mapping. Native images become
    // executable in their permission pass. Linux text is sealed after BSS.
    uint64_t initial_flags = PTE_PRESENT | PTE_WRITEABLE | PTE_USER | PTE_FRAME_ALLOCATED |
                             (native_image ? PTE_NO_EXECUTE : 0);
    const bool profile = file_size >= (64ULL << 20);
    const uint64_t map_start_ns = profile ? bootNanoTime() : 0;
    for (size_t i = 0; i < mapping.count; ++i)
    {
        LoadRange &range = mapping.ranges[i];
        uint64_t flags = initial_flags | ((range.permissions & PF_X) ? 0 : PTE_NO_EXECUTE);
        while (range.mapped_end < range.end)
        {
            uint64_t physical = alloc_frames(1);
            if (!physical) return -ENOMEM;
            if (!page_map_new_user_page(group->pagedir, range.mapped_end, physical, flags))
            {
                free_frames(physical, 1);
                return -ENOMEM;
            }
            range.mapped_end += PAGE_SIZE;
        }
    }
    const uint64_t map_end_ns = profile ? bootNanoTime() : 0;
    for (size_t i = 0; i < mapping.count; ++i)
    {
        const LoadRange &range = mapping.ranges[i];
        if (!zero_user_elf_range(group->pagedir, range.start, range.end - range.start)) return -ENOMEM;
    }
    if (profile)
        try_write_serial_fmt("[elf-timing] app=%s span=%llu map-ms=%llu zero-ms=%llu\n", name,
                             (unsigned long long)(load_end - load_start),
                             (unsigned long long)((map_end_ns - map_start_ns) / 1000000),
                             (unsigned long long)((bootNanoTime() - map_end_ns) / 1000000));

    uint64_t phdr_addr = 0;
    for (int i = 0; i < ehdr->e_phnum; i++)
    {
        if (phdrs[i].p_type == PT_PHDR)
        {
            phdr_addr = load_bias + phdrs[i].p_vaddr;
            break;
        }
    }
    for (int i = 0; i < ehdr->e_phnum; i++)
    {
        if (phdrs[i].p_type != PT_LOAD) continue;

        uint64_t seg_addr = load_bias + phdrs[i].p_vaddr;
        uint64_t read_ns = 0, copy_ns = 0;
        for (uint64_t done = 0; done < phdrs[i].p_filesz;)
        {
            uint64_t offset = phdrs[i].p_offset + done;
            size_t count = min(phdrs[i].p_filesz - done, (uint64_t)transfer_bytes);
            // PT_LOAD may start partway through a disk block. Read its head
            // separately so each subsequent chunk can use whole blocks.
            size_t within = offset & (PAGE_SIZE - 1);
            if (within && count > PAGE_SIZE) count = PAGE_SIZE - within;
            const uint64_t before_read = profile ? bootNanoTime() : 0;
            if (!image.read(offset, buffers.transfer, count)) return image.error;
            const uint64_t before_copy = profile ? bootNanoTime() : 0;
            if (!copy_to_user_pagedir(group->pagedir, (void *)(seg_addr + done), buffers.transfer, count))
                return -ENOMEM;
            if (profile)
            {
                read_ns += before_copy - before_read;
                copy_ns += bootNanoTime() - before_copy;
            }
            done += count;
            if (profile && (done / (32ULL << 20) != (done - count) / (32ULL << 20) || done == phdrs[i].p_filesz))
                try_write_serial_fmt("[elf-timing] app=%s segment=%d offset=%llu bytes=%llu read-ms=%llu copy-ms=%llu\n",
                                     name, i, (unsigned long long)phdrs[i].p_offset, (unsigned long long)done,
                                     (unsigned long long)(read_ns / 1000000), (unsigned long long)(copy_ns / 1000000));
        }
        if (phdrs[i].p_memsz > phdrs[i].p_filesz)
        {
            if (!zero_user_elf_range(group->pagedir, seg_addr + phdrs[i].p_filesz,
                                      phdrs[i].p_memsz - phdrs[i].p_filesz))
                return -ENOMEM;
        }

        if (phdr_addr == 0 && ehdr->e_phoff >= phdrs[i].p_offset &&
            ehdr->e_phoff < phdrs[i].p_offset + phdrs[i].p_filesz)
        {
            phdr_addr = seg_addr + (ehdr->e_phoff - phdrs[i].p_offset);
        }
    }

    if (native_image)
    {
        uint64_t expected_phdr = 0;
        uint64_t table_size = (uint64_t)ehdr->e_phnum * sizeof(Elf64_Phdr);
        for (int i = 0; i < ehdr->e_phnum; ++i)
        {
            if (phdrs[i].p_type != PT_LOAD || !(phdrs[i].p_flags & PF_R) ||
                ehdr->e_phoff < phdrs[i].p_offset) continue;
            uint64_t offset = ehdr->e_phoff - phdrs[i].p_offset;
            if (elf_range_in_file(offset, table_size, phdrs[i].p_filesz))
                expected_phdr = load_bias + phdrs[i].p_vaddr + offset;
        }
        if (!phdr_addr || phdr_addr != expected_phdr) return -ENOEXEC;
        // Code is executable only after copying has finished. Data and gaps
        // stay NX; the user linker later seals RELRO and splits VMA permissions.
        for (int i = 0; i < ehdr->e_phnum; ++i)
        {
            if (phdrs[i].p_type != PT_LOAD) continue;
            uint64_t start = PADDING_DOWN(load_bias + phdrs[i].p_vaddr, PAGE_SIZE);
            uint64_t end = PADDING_UP(load_bias + phdrs[i].p_vaddr + phdrs[i].p_memsz, PAGE_SIZE);
            for (int j = 0; j < i; ++j)
            {
                if (phdrs[j].p_type != PT_LOAD) continue;
                uint64_t other_start = PADDING_DOWN(load_bias + phdrs[j].p_vaddr, PAGE_SIZE);
                uint64_t other_end = PADDING_UP(load_bias + phdrs[j].p_vaddr + phdrs[j].p_memsz, PAGE_SIZE);
                if (start < other_end && other_start < end) return -ENOEXEC;
            }
            // Writable data includes relocation destinations until rtld seals RELRO.
            uint64_t flags = PTE_PRESENT | PTE_USER | ((phdrs[i].p_flags & PF_W) ? PTE_WRITEABLE : 0) |
                             ((phdrs[i].p_flags & PF_X) ? 0 : PTE_NO_EXECUTE);
            for (uint64_t address = start; address < end; address += PAGE_SIZE)
                if (!page_table_update_flags(group->pagedir, address, flags)) return -ENOMEM;
        }
    }

    for (size_t i = 0; i < mapping.count; ++i)
    {
        LoadRange &range = mapping.ranges[i];
        if (!(range.permissions & PF_W) && !page_seal_private_image(group->pagedir, range.start, range.end))
            return -ENOMEM;
        vma_t *elf_vma = vma_alloc();
        if (elf_vma == NULL) return -ENOMEM;
        elf_vma->vm_start = range.start;
        elf_vma->vm_end = range.end;
        elf_vma->vm_flags |= VMA_READ;
        if (range.permissions & PF_W) elf_vma->vm_flags |= VMA_WRITE;
        if (range.permissions & PF_X) elf_vma->vm_flags |= VMA_EXEC;
        elf_vma->vm_type = VMA_TYPE_ANON;
        elf_vma->vm_name = strdup(name != NULL ? name : "elf");
        if (elf_vma->vm_name == NULL || vma_insert(&group->vma_manager, elf_vma) != 0)
        {
            vma_free(elf_vma);
            return -ENOMEM;
        }
        range.vma = elf_vma;
    }

    mapping.committed = true;
    out->map_start = load_start;
    out->map_end = load_end;
    out->load_bias = load_bias;
    out->entry = load_bias + ehdr->e_entry;
    out->phdr = phdr_addr;
    out->phent = ehdr->e_phentsize;
    out->phnum = ehdr->e_phnum;
    return 0;
}

uint64_t parse_elf_file(char *path, pcb_t group)
{
    if (group == NULL)
    {
        pr_warn("Parse ELF/EPF file failed.\n");
        write_serial_fmt("Reason:   ? Where is your parent group?\n");
        return NULL;
    }

    // Keep each vnode pinned through metadata validation and every segment
    // read. The caller owns the unpublished address space until this succeeds.
    ElfVfsSource source(path);
    if (!source.file) return NULL;
    uint64_t file_size = source.size;
    if (file_size < 4) return (uint64_t)-ENOEXEC;
    if (file_size > ~0ULL - (PAGE_SIZE - 1)) return (uint64_t)-EFBIG;
    uint8_t magic[4];
    int magic_error = read_elf_file_range(source.file, 0, magic, sizeof(magic));
    if (magic_error)
    {
        write_serial_fmt("Reason:   Cannot Read File: %s, ret=%d.\n", path, magic_error);
        return (uint64_t)magic_error;
    }
    bool is_epf = epf_has_magic(magic, sizeof(magic));
    if (memcmp(magic, "\177ELF", 4) != 0 && !is_epf)
    {
        write_serial_fmt("Parse ELF/EPF file failed. Reason: Bad Format: %s.\n", path);
        return (uint64_t)-ENOEXEC;
    }

    // ELF/EPF 分流：EPF 使用自己的文件头、段表和 RVA 地址模型。
    if (is_epf)
    {
        uint8_t *buf = nullptr;
        uint64_t buffered_size = 0;
        int ret = read_vfs_file(source.file, &buf, &buffered_size);
        if (ret < 0) return (uint64_t)ret;
        file_size = buffered_size;
        uint8_t *epf_interpreter = nullptr;
        uint64_t epf_interpreter_size = 0;
        int needs_interpreter = epf_get_interpreter(buf, file_size);
        if (needs_interpreter > 0)
        {
            vfs_node_t interpreter_file = vfs_open(EPF_INTERPRETER_PATH);
            if (!interpreter_file) ret = -ENOENT;
            else
            {
                ret = read_vfs_file(interpreter_file, &epf_interpreter, &epf_interpreter_size);
                vfs_close(interpreter_file);
            }
        }
        else ret = needs_interpreter;
        uint64_t entry = ret < 0 ? (uint64_t)ret :
            load_user_epf_image(buf, file_size, group, epf_interpreter, epf_interpreter_size);
        free_file_image(epf_interpreter, epf_interpreter_size);
        free_file_image(buf, file_size);
        if ((int64_t)entry < 0) write_serial_fmt("Cannot load EPF %s: ret=%d\n", path, (int)(int64_t)entry);
        return entry;
    }

    if (file_size < sizeof(Elf64_Ehdr)) return (uint64_t)-ENOEXEC;
    ElfImageReader image(file_size, ElfVfsSource::read, &source);
    Elf64_Ehdr ehdr;
    if (!image.read(0, &ehdr, sizeof(ehdr))) return (uint64_t)image.error;

    char interp_path[256];
    int ret = find_elf_interpreter(image, interp_path, sizeof(interp_path));
    if (ret < 0)
    {
        write_serial_fmt("Parse ELF file failed. Reason: Bad PT_INTERP in %s, ret=%d\n", path, ret);
        return (uint64_t)ret;
    }

    // Keep exactly the same native interpreter/note/legacy-entry ABI rules.
    bool native_image = strcmp(interp_path, "/system/lib/ld-xj380-x86_64.so.1") == 0;
    bool native_entry = !native_image && environment_elf_native_entry(image);
    if (image.error) return (uint64_t)image.error;
    ElfVfsSource interpreter(interp_path[0] ? interp_path : nullptr);
    if (interp_path[0] && !interpreter.file)
    {
        write_serial_fmt("Parse ELF file failed. Reason: Interpreter not found: %s\n", interp_path);
        return (uint64_t)-ENOENT;
    }
    ElfImageReader interp_image(interpreter.size, ElfVfsSource::read, &interpreter);

    // Map and populate the explicit target through HHDM; never borrow its CR3
    // across allocation, VFS I/O, copies or timer entries.
    loaded_user_elf_t main_elf = {}, interp_elf = {};
    const bool linux_image = !native_image && !native_entry &&
                             (interpreter.file || ehdr.e_ident[EI_OSABI] == ELFOSABI_LINUX ||
                              ehdr.e_ident[EI_OSABI] == ELFOSABI_NONE);
    ret = load_user_elf_image(image, group, group->name, USER_DYN_MAIN_BASE, &main_elf, native_image, linux_image);
    if (ret == 0 && interpreter.file)
        ret = load_user_elf_image(interp_image, group, interp_path, USER_INTERP_BASE, &interp_elf,
                                  native_image, linux_image);
    if (ret < 0)
    {
        write_serial_fmt("Parse ELF file failed. Reason: Cannot map ELF %s, ret=%d\n", path, ret);
        return (uint64_t)ret;
    }

    group->linux_abi = linux_image;
    group->load_start = main_elf.map_start;
    group->aux_phdr = main_elf.phdr;
    group->aux_phent = main_elf.phent;
    group->aux_phnum = main_elf.phnum;
    group->aux_base = interpreter.file ? interp_elf.load_bias : 0;
    group->aux_entry = main_elf.entry;
    group->aux_execfn = 0;
    group->elf_file = NULL;
    group->elf_size = file_size;

    uint64_t entry = interpreter.file ? interp_elf.entry : main_elf.entry;
    if (interpreter.file)
    {
        write_serial_fmt("ELF interpreter: %s base=0x%llx entry=0x%llx main_entry=0x%llx\n",
                         interp_path, interp_elf.load_bias, interp_elf.entry, main_elf.entry);
    }
    return entry;
}

void getFileDirectory(const char *path, char *result)
{
    // 查找最后一个路径分隔符的位置
    int lastSlash = -1;
    for (int i = 0; path[i] != '\0'; i++)
    {
        if (path[i] == '/' || path[i] == '\\') { lastSlash = i; }
    }

    // 根据不同的情况处理
    if (lastSlash == -1)
    {
        // 没有分隔符，返回空字符串
        result[0] = '\0';
    }
    else if (lastSlash == 0)
    {
        // 只有根目录，如 "/file"
        result[0] = '/';
        result[1] = '\0';
    }
    else
    {
        // 正常路径，复制目录部分
        for (int i = 0; i < lastSlash; i++)
        {
            result[i] = path[i];
        }
        result[lastSlash] = '\0';
    }
}

char *getCwd(char *path)
{
    char result[strlen(path) + 1];
    memset(result, 0, strlen(path) + 1);
    getFileDirectory(path, result);
    return strdup(result);
}

static char **copy_process_argv(char *path, char *argv[], int argc)
{
    if (argc <= 0) return NULL;
    char **copy = (char **)calloc((size_t)argc + 1, sizeof(char *));
    if (copy == NULL) return NULL;

    for (int i = 0; i < argc; i++)
    {
        const char *src = argv != NULL ? argv[i] : (i == 0 ? path : NULL);
        if (src == NULL)
        {
            for (int j = 0; j < i; j++)
                free(copy[j]);
            free(copy);
            return NULL;
        }
        copy[i] = strdup(src);
        if (copy[i] == NULL)
        {
            for (int j = 0; j < i; j++)
                free(copy[j]);
            free(copy);
            return NULL;
        }
    }
    copy[argc] = NULL;
    return copy;
}

static void free_process_argv(char **argv)
{
    if (argv == NULL) return;
    for (int i = 0; argv[i] != NULL; i++)
        free(argv[i]);
    free(argv);
}

int create_user_process_from_file(char *path, pcb_t pcb, char *argv[])
{
    return create_user_process_with_options(path, pcb, argv, ProcessLaunchOptions{});
}

int create_authenticated_session_process(const char *path)
{
    ProcessLaunchOptions options;
    options.credentials = XPCS_AUTHENTICATED_SESSION;
    return create_user_process_with_options(const_cast<char *>(path), NULL, NULL, options);
}

int create_authenticated_session_singleton_process(const char *path)
{
    if (!path) return -EINVAL;
    pcb_t existing = found_process_by_exe_path(path);
    if (existing) return (int)existing->pid;
    return create_authenticated_session_process(path);
}

int create_user_process_with_options(char *path, pcb_t pcb, char *argv[], const ProcessLaunchOptions &options)
{
    // A picker result endpoint is owned by exactly one side, including every
    // failed ELF/argument/thread setup path. Publish it before the first thread.
    struct PendingWriter
    {
        vfs_node_t node;
        ~PendingWriter() { if (node) vfs_close(node); }
    } writer{options.result_writer};
    // This loader starts a fresh native task and may use session credentials.
    // Fork/exec is the launch path that preserves the caller's Linux state.
    if (native_launch_task_is_restricted(get_current_task())) return -EPERM;
    if (path == NULL)
    {
        write_serial_fmt("Create User Process Failed. Reason: Empty Path.\n");
        return -EINVAL;
    }

    struct ScriptInput
    {
        vfs_node_t node = NULL;
        char *path = NULL;
        char **argv = NULL;
        ~ScriptInput()
        {
            if (node) vfs_close(node);
            free(path);
            environment_free(argv);
        }
    } script;
    // Native spawn uses the same interpreter/argument rules as execve. Prepare
    // owned strings before the PCB or its first thread becomes visible.
    char script_directory[4096] = {};
    script.node = vfs_open(path);
    for (unsigned depth = 0; script.node; ++depth)
    {
        unsigned char magic[4] = {};
        size_t got = vfs_read(script.node, magic, 0, sizeof(magic));
        bool shebang = got >= 2 && magic[0] == '#' && magic[1] == '!';
        const char *extension = strrchr(path, '.');
        bool binary = got == 4 && ((magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F') ||
                                  epf_has_magic(magic, got));
        bool shell_text = depth == 0 && !binary && extension && !strcmp(extension, ".sh");
        if (!shebang && !shell_text) break;
        if (!depth)
        {
            int error = permissions_executable_directory(script.node, script_directory, sizeof(script_directory));
            if (error) return error;
        }
        if (depth == 4) return -ELOOP;
        size_t count = 0;
        if (!script.path)
        {
            while (argv && argv[count])
                if (++count > 256) return -E2BIG;
            if (!count) count = 1;
            script.path = strdup(path);
            script.argv = copy_process_argv(path, argv, (int)count);
            if (!script.path || !script.argv) return -ENOMEM;
        }
        else while (script.argv[count]) ++count;
        const char *fallback = NULL;
        if (!shebang)
        {
            vfs_node_t shell = vfs_open("/bin/sh");
            fallback = shell ? "/bin/sh" : "/usr/bin/bash";
            if (shell) vfs_close(shell);
        }
        int error = rewrite_shebang_exec(&script.node, &script.path, &script.argv, &count, fallback);
        if (error) return error;
        path = script.path;
        argv = script.argv;
    }

    char  process_name[32];
    void *entry;
    int   argc = 0;

    get_thread_name_from_filepath(path, process_name);

    write_serial_fmt("Creating User Process. Process Name: %s\n", process_name);
    page_directory_t *new_directory = clone_page_directory(get_kernel_pagedir(), false);
    if (new_directory == NULL)
    {
        write_serial_fmt("Create User Process Failed. Reason: Cannot Clone Page Directory.\n");
        return -ENOMEM;
    }
    struct PreparedImage
    {
        ProcessPreparation *ticket;
        ~PreparedImage() { process_preparation_release(ticket); }
    } prepared{NULL};
    // Publish the child only after its construction ticket exists. Until its
    // first thread is runnable it has no scheduler reference to stop a kill
    // plus reaper from reclaiming the PCB/page tables under this loader.
    pcb_t group = create_process_group_prepared(process_name, pcb, new_directory, (char *)"",
                                                 options.credentials, &prepared.ticket);
    if (group == NULL)
    {
        free_page_directory(new_directory);
        write_serial_fmt("Create User Process Failed. Reason: Cannot Create Process Group.\n");
        return -ENOMEM;
    }
    if (options.envp)
    {
        size_t count = 0;
        char **environment = environment_clone(options.envp, &count);
        if (!environment)
        {
            kill_proc_deferred(group, 0);
            return -ENOMEM;
        }
        environment_free(group->envp);
        group->envp = environment;
        group->envc = count;
    }
    vfs_node_t executable_node = vfs_open(path);
    char executable_directory[4096];
    int directory_error = executable_node ?
        permissions_executable_directory(executable_node, executable_directory, sizeof(executable_directory)) : -ENOENT;
    group->exe_path = executable_node ? vfs_get_fullpath(executable_node) : NULL;
    if (executable_node) vfs_close(executable_node);
    if (directory_error < 0)
    {
        kill_proc_deferred(group, 0);
        return directory_error;
    }
    // A script owns its original directory, so the interpreter can read it
    // without inheriting the launching shell's broader file grants.
    permissions_process_exec(group, script_directory[0] ? script_directory : executable_directory);
    if (group->exe_path == NULL)
    {
        write_serial_fmt("Create User Process Failed. Reason: Cannot Copy Exec Path.\n");
        kill_proc_deferred(group, 0);
        return -ENOMEM;
    }
    if (options.file_dialog && strcmp(group->exe_path, XJ380_FILE_DIALOG_PATH))
    {
        kill_proc_deferred(group, 0);
        return -EACCES;
    }

    entry = (void *)parse_elf_file(path, group);

    if (entry == NULL)
    {
        write_serial_fmt("Create User Process Failed. Reason: Cannot Open File.\n");
        kill_proc_deferred(group, 0);
        return -ENOENT;
    }
    if ((int64_t)entry < 0)
    {
        write_serial_fmt("Create User Process Failed. Reason: Exec Format Error.\n");
        int ret = (int)(int64_t)entry;
        kill_proc_deferred(group, 0);
        return ret;
    }

    write_serial_fmt("Creating User Thread. Thread Name: %s\n", process_name);
    char cmdline[PAGE_SIZE];
    memset(cmdline, 0, sizeof(cmdline));
    char *cmdline_ptr = cmdline;

    if (argv != NULL)
    {
        for (int i = 0; argv[i]; i++)
        {
            if (CONFIG_TRACE_LINUX_ABI)
                write_serial_fmt("[busybox-debug] create_process argv[%d]=%s\n", i, argv[i]);
            if (!append_cmdline_arg(cmdline, sizeof(cmdline), &cmdline_ptr, argv[i]))
            {
                write_serial_fmt("Create User Process Failed. Reason: Command Line Too Long.\n");
                kill_proc_deferred(group, 0);
                return -E2BIG;
            }
            argc++;
        }
    }
    else if (group->linux_abi)
    {
        if (!append_cmdline_arg(cmdline, sizeof(cmdline), &cmdline_ptr, path))
        {
            write_serial_fmt("Create User Process Failed. Reason: Command Line Too Long.\n");
            kill_proc_deferred(group, 0);
            return -E2BIG;
        }
        argc++;
    }
    char **thread_argv = copy_process_argv(path, argv, argc);
    if (argc > 0 && thread_argv == NULL)
    {
        write_serial_fmt("Create User Process Failed. Reason: Cannot Copy Argv.\n");
        kill_proc_deferred(group, 0);
        return -ENOMEM;
    }

    char *old_cmdline = group->cmdline;
    group->cmdline    = strdup(cmdline);
    if (CONFIG_TRACE_LINUX_ABI)
    {
        write_serial_fmt("[busybox-debug] create_process cmdline=%s argc=%d linux_abi=%d\n",
                         cmdline,
                         argc,
                         group->linux_abi);
    }
    if (group->cmdline == NULL)
    {
        group->cmdline = old_cmdline;
        free_process_argv(thread_argv);
        kill_proc_deferred(group, 0);
        return -ENOMEM;
    }
    if (old_cmdline != NULL) free(old_cmdline);
    group->argv = copy_process_argv(path, argv, argc);
    if (argc > 0 && group->argv == NULL)
    {
        free_process_argv(thread_argv);
        kill_proc_deferred(group, 0);
        return -ENOMEM;
    }
    group->argc = argc;
    char *cwd = script_directory[0] ? strdup(script_directory) :
                options.cwd ? strdup(options.cwd) : getCwd(path);
    if (cwd == NULL)
    {
        free_process_argv(thread_argv);
        kill_proc_deferred(group, 0);
        return -ENOMEM;
    }
    write_serial_fmt("CWD: %s\n", cwd);
    ime_process_loaded(group);
    if (writer.node)
    {
        fd_file_handle *handle = (fd_file_handle *)calloc(1, sizeof(fd_file_handle));
        if (!handle)
        {
            free(cwd);
            free_process_argv(thread_argv);
            kill_proc_deferred(group, 0);
            return -ENOMEM;
        }
        handle->node = writer.node;
        handle->fd = XJ380_FILE_DIALOG_RESULT_FD;
        handle->flags = O_WRONLY | O_CLOEXEC;
        if (queue_enqueue_id(group->file_open, handle, handle->fd) == (size_t)-1)
        {
            free(handle);
            free(cwd);
            free_process_argv(thread_argv);
            kill_proc_deferred(group, 0);
            return -ENOMEM;
        }
        writer.node = NULL; // The child's descriptor table now owns this end.
    }
    __atomic_store_n(&group->permission_file_dialog, options.file_dialog, __ATOMIC_RELEASE);
    int pid = (int)group->pid;
    size_t tid = create_user_thread(entry, thread_argv, argc, process_name, group, cwd);
    if ((int64_t)tid < 0)
    {
        kill_proc_deferred(group, 0);
        return (int)tid;
    }

    return pid;
}

int create_user_process_singleton_from_file(char *path, pcb_t pcb, char *argv[])
{
    pcb_t existing = found_process_by_exe_path(path);
    if (existing != NULL)
    {
        return (int)existing->pid;
    }

    return create_user_process_from_file(path, pcb, argv);
}

void create_user_thread_from_file(char *path, pcb_t pcb)
{
    ProcessPreparation *pin = process_preparation_acquire(pcb);
    if (!pin) return;
    ProcessPreparationGuard prepared(pin);
    char  thread_name[50];
    void *entry = (void *)parse_elf_file(path, pcb);
    if (entry == NULL || (int64_t)entry < 0) return;
    get_thread_name_from_filepath(path, thread_name);
    write_serial_fmt("Creating User Thread. Thread Name: %s\n", thread_name);
    char *cwd = getCwd(path);
    if (cwd == NULL) return;
    size_t tid = create_user_thread(entry, NULL, NULL, thread_name, pcb, cwd);
    (void)tid;
}
