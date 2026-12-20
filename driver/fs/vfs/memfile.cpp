// SPDX-License-Identifier: Apache-2.0
// Original frame-backed anonymous Linux files for graphical IPC. The recursive,
// preemptible VM gate serializes resize, I/O and mapping. Registry/PTE references
// preserve physical pages independently of file descriptor and backing lifetime.
#include <fs/vfs/memfile.h>
#include <mm/lazyalloc.h>
#include <mm/page.h>
#include <mm/shared_frame.h>
#include <mutex.h>
#include <proto.hpp>
#include <syscall/fd_lifetime.h>
#include <user/permissions.h>

namespace
{
constexpr uint64_t maximum_bytes = 1024ULL * 1024 * 1024;
constexpr unsigned create_cloexec = 1, allow_sealing = 2;
constexpr unsigned seal_seal = 1, seal_shrink = 2, seal_grow = 4;
constexpr int get_seals = 1034, add_seals = 1033;
int memfile_fsid;
mutex_t registration_lock = {SPIN_INIT, MUTEX_UNLOCKED, NULL, NULL, 0, true};

struct MemoryFile
{
    vfs_node_t node;
    uint64_t bytes;
    uint64_t *pages;
    size_t capacity;
    unsigned seals;
};

class MemoryScope
{
public:
    MemoryScope() { mm_op_lock_acquire(); }
    ~MemoryScope() { mm_op_lock_release(); }
};

int error(int code)
{
    permissions_set_file_error(code);
    return -code;
}

size_t page_count(uint64_t bytes)
{
    return (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
}

int resize(MemoryFile *file, uint64_t length)
{
    if (length > maximum_bytes) return error(EFBIG);
    if (length < file->bytes && (file->seals & seal_shrink)) return error(EPERM);
    if (length > file->bytes && (file->seals & seal_grow)) return error(EPERM);
    size_t needed = page_count(length);
    // Revoking a present mapping on another CPU requires a VMA backing registry
    // and TLB invalidation protocol. Reject this currently unsupported operation
    // instead of freeing frames still visible through a user's mapping.
    for (size_t index = needed; index < page_count(file->bytes); ++index)
        if (file->pages[index] && shared_frame_references(file->pages[index]) > 1)
            return error(EOPNOTSUPP);
    if (needed > file->capacity)
    {
        auto *pages = static_cast<uint64_t *>(calloc(needed, sizeof(uint64_t)));
        if (!pages) return error(ENOMEM);
        if (file->capacity) memcpy(pages, file->pages, file->capacity * sizeof(uint64_t));
        free(file->pages);
        file->pages = pages;
        file->capacity = needed;
    }
    for (size_t index = needed; index < page_count(file->bytes); ++index)
    {
        if (file->pages[index]) shared_frame_release(file->pages[index]);
        file->pages[index] = 0;
    }
    if (length < file->bytes && length % PAGE_SIZE && needed && file->pages[needed - 1])
        memset(static_cast<uint8_t *>(phys_to_virt(file->pages[needed - 1])) + length % PAGE_SIZE,
               0, PAGE_SIZE - length % PAGE_SIZE);
    file->bytes = length;
    file->node->size = length;
    return 0;
}

uint64_t backing_page(MemoryFile *file, size_t index)
{
    if (!file->pages[index]) file->pages[index] = shared_frame_allocate();
    return file->pages[index];
}

void close_file(void *handle)
{
    MemoryScope scope;
    auto *file = static_cast<MemoryFile *>(handle);
    for (size_t index = 0; index < page_count(file->bytes); ++index)
        if (file->pages[index]) shared_frame_release(file->pages[index]);
    free(file->pages);
    free(file);
}

errno_t stat_file(void *handle, vfs_node_t node)
{
    MemoryScope scope;
    node->size = static_cast<MemoryFile *>(handle)->bytes;
    return 0;
}

size_t read_file(void *handle, void *destination, size_t offset, size_t length)
{
    MemoryScope scope;
    auto *file = static_cast<MemoryFile *>(handle);
    if (offset >= file->bytes) return 0;
    if (length > file->bytes - offset) length = file->bytes - offset;
    for (size_t done = 0; done < length;)
    {
        size_t at = offset + done;
        size_t count = PAGE_SIZE - at % PAGE_SIZE;
        if (count > length - done) count = length - done;
        auto *output = static_cast<uint8_t *>(destination) + done;
        if (file->pages[at / PAGE_SIZE])
            memcpy(output, static_cast<uint8_t *>(phys_to_virt(file->pages[at / PAGE_SIZE])) + at % PAGE_SIZE,
                   count);
        else memset(output, 0, count);
        done += count;
    }
    return length;
}

size_t write_file(void *handle, const void *source, size_t offset, size_t length)
{
    MemoryScope scope;
    auto *file = static_cast<MemoryFile *>(handle);
    if (!length) return 0;
    if (offset > maximum_bytes || length > maximum_bytes - offset) { error(EFBIG); return size_t(-1); }
    if (offset + length > file->bytes && resize(file, offset + length)) return size_t(-1);
    size_t done = 0;
    while (done < length)
    {
        size_t at = offset + done;
        size_t count = PAGE_SIZE - at % PAGE_SIZE;
        if (count > length - done) count = length - done;
        uint64_t physical = backing_page(file, at / PAGE_SIZE);
        if (!physical) { error(ENOMEM); return done ? done : size_t(-1); }
        memcpy(static_cast<uint8_t *>(phys_to_virt(physical)) + at % PAGE_SIZE,
               static_cast<const uint8_t *>(source) + done, count);
        done += count;
    }
    return done;
}

void resize_file(void *handle, uint64_t length)
{
    MemoryScope scope;
    resize(static_cast<MemoryFile *>(handle), length);
}

void *map_file(void *handle, void *address, size_t offset, size_t length, size_t protection, size_t flags)
{
    MemoryScope scope;
    auto *file = static_cast<MemoryFile *>(handle);
    auto failure = [](int code) -> void * { return reinterpret_cast<void *>(int64_t(error(code))); };
    if ((offset & (PAGE_SIZE - 1)) || (protection & ~size_t(7))) return failure(EINVAL);
    unsigned kind = flags & 3;
    if (kind != 1 && kind != 2) return failure(EINVAL);
    if (!protection && kind != MAP_PRIVATE) return failure(EOPNOTSUPP);
    // File-EOF faults need retained VMA backing metadata. Do not create an
    // anonymous zero page in place of the required SIGBUS beyond file EOF.
    uint64_t backed = page_count(file->bytes) * PAGE_SIZE;
    if (offset >= backed || length > backed - offset) return failure(EOPNOTSUPP);
    // A private PROT_NONE mapping retains its snapshot without granting access.
    // mprotect can expose selected pages later, even after the FD is closed.
    uint64_t pte_flags = PTE_USER;
    if (protection)
    {
        pte_flags |= PTE_PRESENT;
        if (protection & PROT_WRITE) pte_flags |= PTE_WRITEABLE;
        if (!(protection & PROT_EXEC)) pte_flags |= PTE_NO_EXECUTE;
    }
    auto *directory = get_current_task()->parent_group->pagedir;
    size_t done = 0;
    while (done < length)
    {
        uint64_t physical = 0;
        if (kind == 1)
        {
            physical = backing_page(file, (offset + done) / PAGE_SIZE);
            if (physical && !shared_frame_retain(physical)) physical = 0;
        }
        else
        {
            physical = alloc_frames(1);
            if (physical)
            {
                uint64_t source = file->pages[(offset + done) / PAGE_SIZE];
                if (source) memcpy(phys_to_virt(physical), phys_to_virt(source), PAGE_SIZE);
                else memset(phys_to_virt(physical), 0, PAGE_SIZE);
            }
        }
        if (!physical || !page_map_new_user_page(directory, uint64_t(address) + done, physical,
                pte_flags | (kind == 1 ? PTE_SHARED_FRAME : PTE_FRAME_ALLOCATED)))
        {
            if (physical)
            {
                if (kind == 1) shared_frame_release(physical);
                else free_frame(physical);
            }
            unmap_page_range(directory, uint64_t(address), done);
            return failure(ENOMEM);
        }
        done += PAGE_SIZE;
    }
    return address;
}

errno_t invalid_mount(const char *, vfs_node_t) { return -ENODEV; }
void ignored(void *) {}
void ignored_open(void *, const char *, vfs_node_t) {}
size_t invalid_readlink(vfs_node_t, void *, size_t, size_t) { error(EINVAL); return size_t(-1); }
errno_t invalid_mk(void *, const char *, vfs_node_t) { return error(EOPNOTSUPP); }
errno_t invalid_ioctl(void *, size_t, void *) { return error(ENOTTY); }
vfs_node_t invalid_dup(vfs_node_t) { return NULL; }
errno_t poll_file(void *, size_t events) { return events & 5; }
errno_t delete_file(void *, vfs_node_t) { return 0; }
errno_t invalid_rename(void *, const char *) { return error(EINVAL); }

vfs_callback callbacks = {
    .mount = invalid_mount, .unmount = ignored, .open = ignored_open, .close = close_file,
    .read = read_file, .write = write_file, .readlink = invalid_readlink, .mkdir = invalid_mk,
    .mkfile = invalid_mk, .link = invalid_mk, .symlink = invalid_mk, .stat = stat_file,
    .ioctl = invalid_ioctl, .dup = invalid_dup, .poll = poll_file, .map = map_file,
    .resize = resize_file, .del = delete_file, .rename = invalid_rename
};
}

bool memfile_is_node(vfs_node_t node)
{
    int id = __atomic_load_n(&memfile_fsid, __ATOMIC_ACQUIRE);
    return id && node && node->fsid == id;
}

void *memfile_create_backing(vfs_node_t node)
{
    auto *file = static_cast<MemoryFile *>(calloc(1, sizeof(MemoryFile)));
    if (!file) { error(ENOMEM); return NULL; }
    file->node = node;
    file->seals = seal_seal;
    return file;
}

const vfs_callback *memfile_backing_callbacks()
{
    return &callbacks;
}

int memfile_create(const char *name, unsigned flags, uint32_t uid, uint32_t gid)
{
    if (flags & ~(create_cloexec | allow_sealing)) return -EINVAL;
    if (!name || strlen(name) > 249) return -EINVAL;
    mutex_lock(&registration_lock);
    int id = memfile_fsid;
    int result = id ? 0 : vfs_regist_checked("memfd", &callbacks, -1, 0x01021994, &id);
    if (!result) __atomic_store_n(&memfile_fsid, id, __ATOMIC_RELEASE);
    mutex_unlock(&registration_lock);
    if (result) return result;
    char label[256] = "memfd:";
    strcpy(label + 6, name);
    vfs_node_t node = vfs_node_alloc(NULL, label);
    auto *file = static_cast<MemoryFile *>(calloc(1, sizeof(MemoryFile)));
    auto *descriptor = static_cast<fd_file_handle *>(calloc(1, sizeof(fd_file_handle)));
    if (!node || !file || !descriptor)
    {
        if (node) { free(node->name); free(node); }
        free(file);
        free(descriptor);
        return -ENOMEM;
    }
    file->node = node;
    file->seals = flags & allow_sealing ? 0 : seal_seal;
    node->type = file_delete;
    node->mode = 0777; // Linux memfd starts executable; access still uses the descriptor.
    node->owner = uid;
    node->group = gid;
    node->fsid = id;
    node->handle = file;
    node->flags = descriptor->flags = O_RDWR | 0100000 | (flags & create_cloexec ? O_CLOEXEC : 0);
    descriptor->node = node;
    result = fd_install_handle(get_current_task()->parent_group, descriptor, 0, false);
    if (result < 0) fd_retire_handle(descriptor);
    return result;
}

int memfile_seals(vfs_node_t node, int command, uint64_t argument)
{
    if (!memfile_is_node(node)) return -EINVAL;
    MemoryScope scope;
    auto *file = static_cast<MemoryFile *>(node->handle);
    if (command == get_seals) return file->seals;
    if (command != add_seals) return -EINVAL;
    if (argument & ~uint64_t(seal_seal | seal_shrink | seal_grow))
        return -EOPNOTSUPP; // Write seals also require mprotect's VMA may-write checks.
    if (file->seals & seal_seal) return -EPERM;
    file->seals |= unsigned(argument);
    return 0;
}

int memfile_allocate(vfs_node_t node, uint64_t offset, uint64_t length)
{
    if (!memfile_is_node(node)) return error(EOPNOTSUPP);
    if (!length) return error(EINVAL);
    if (offset > maximum_bytes || length > maximum_bytes - offset) return error(EFBIG);
    MemoryScope scope;
    auto *file = static_cast<MemoryFile *>(node->handle);
    uint64_t end = offset + length;
    if (end > file->bytes && (file->seals & seal_grow)) return error(EPERM);
    size_t first = offset / PAGE_SIZE;
    size_t last = page_count(end);
    size_t capacity = last > file->capacity ? last : file->capacity;
    auto *pages = static_cast<uint64_t *>(calloc(capacity, sizeof(uint64_t)));
    if (!pages) return error(ENOMEM);
    if (file->capacity) memcpy(pages, file->pages, file->capacity * sizeof(uint64_t));
    // Keep new frames private until all allocations succeed. OOM must leave
    // the old size, contents and ownership unchanged, including mapped pages.
    for (size_t index = first; index < last; ++index)
    {
        if (pages[index]) continue;
        pages[index] = shared_frame_allocate();
        if (pages[index]) continue;
        for (size_t rollback = first; rollback < index; ++rollback)
            if (pages[rollback] && (rollback >= file->capacity || !file->pages[rollback]))
                shared_frame_release(pages[rollback]);
        free(pages);
        return error(ENOMEM);
    }
    free(file->pages);
    file->pages = pages;
    file->capacity = capacity;
    if (end > file->bytes) file->bytes = end;
    node->size = file->bytes;
    return 0;
}
