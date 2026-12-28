// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <syscall/syscall.h>
#include <task/pcb.h>
#include <errno.h>

// Kernel-private operation references. The public fd_file_handle layout and
// filesystem/module callbacks remain unchanged.
struct FdOperationRecord;
struct FdWatchTarget;
struct LinuxIdMapFile;
// An observer retains identity, not an open descriptor. Polling obtains a
// short-lived operation pin on any remaining duplicate of that description.
int fd_watch_create(FdOperationRecord *record, FdWatchTarget **target);
void fd_watch_retain(FdWatchTarget *target);
void fd_watch_release(FdWatchTarget *target);
bool fd_watch_same(FdWatchTarget *first, FdWatchTarget *second);
FdOperationRecord *fd_watch_acquire(FdWatchTarget *target, int &error);
// Linux x86-64 struct flock. Keep its padding explicit at the user boundary.
struct LinuxFileLock
{
    int16_t type, whence;
    uint32_t padding;
    int64_t start, length;
    int32_t pid;
    uint32_t tail_padding;
};
static_assert(sizeof(LinuxFileLock) == 32, "Linux x86-64 flock ABI");
int fd_record_lock(FdOperationRecord *record, int command, LinuxFileLock &request, uint64_t base);
// Private open-file state; fd_file_handle remains the same public ABI.
int fd_share_description(fd_file_handle *source, fd_file_handle *copy);
int fd_get_status_flags(FdOperationRecord *record, uint64_t &flags);
// Read the last committed shared file position and flags without taking its
// position lease. Includes the selected descriptor's close-on-exec bit.
int fd_observe_info(FdOperationRecord *record, uint64_t &position, uint64_t &flags);
int fd_set_status_flags(FdOperationRecord *record, uint64_t mask, uint64_t flags);
int fd_position_begin(FdOperationRecord *first, FdOperationRecord *second, bool update_first, bool update_second);
void fd_position_end(FdOperationRecord *record);
int fd_clone_file_table(pcb_t source, lock_queue **copy);
void fd_discard_file_table(lock_queue *table);
FdOperationRecord *fd_operation_acquire(int fd, int &error);
// Trusted procfs observer: caller must retain the target PCB for the complete
// acquisition. The returned ticket retains the descriptor independently of
// table replacement/close; it does not itself retain the process object.
FdOperationRecord *fd_operation_acquire_process(pcb_t process, int fd, int &error);
// Prepared, bounded PID lookup for notification delivery; no borrowed PCB escapes.
FdOperationRecord *fd_operation_acquire_notification(uint64_t pid, uint64_t &callback, int &error);
// Transfer only while publishing a prepared queue item under its metadata lock.
// Kernel-owned records are released by the permanent worker, never a dying producer.
bool fd_operation_transfer_to_kernel(FdOperationRecord *record);
bool fd_operation_is_retired(FdOperationRecord *record);
// Snapshot numeric names only. Count is the required capacity; no allocation,
// VFS callback or borrowed handle escapes either descriptor-table lock.
int fd_snapshot_numbers(pcb_t process, size_t *numbers, size_t capacity, size_t &count);
fd_file_handle *fd_operation_handle(FdOperationRecord *record);
// The caller owns an unpublished handle. The description takes ownership of
// the map only on success; duplicates share the binding.
int fd_bind_linux_id_map(fd_file_handle *handle, LinuxIdMapFile *map);
// The operation pin keeps the returned state alive.
const LinuxIdMapFile *fd_operation_linux_id_map(FdOperationRecord *record);
void fd_operation_release(FdOperationRecord *record);
int fd_retire_handle(fd_file_handle *handle);
// Publish a prepared handle; no caller may dereference it after success.
int fd_install_handle(pcb_t process, fd_file_handle *handle, int minimum, bool exact,
                      FdOperationRecord **publisher = NULL);
fd_file_handle *fd_detach_descriptor(pcb_t process, size_t fd);
fd_file_handle *fd_detach_descriptor_if(pcb_t process, size_t fd, fd_file_handle *expected);
fd_file_handle *fd_detach_matching(pcb_t process, size_t first, size_t last, bool cloexec);
fd_file_handle *fd_detach_first(lock_queue *table);
void fd_mark_cloexec(pcb_t process, size_t first, size_t last);
lock_queue *fd_detach_process_table(pcb_t process);
// Call only after a dead thread has no current/selected/previous-stack
// scheduler references. False means its operation references must remain intact.
bool fd_operation_thread_exit(tcb_t task);
void fd_reap_abandoned_operations();
void reap_quiesced_file_descriptors();
void process_complete_wait(pcb_t child);
void process_release_wait_claims(tcb_t owner);
void process_reap_wait_claims();

class FdOperation
{
    friend class FdPositionScope;
    FdOperationRecord *record_ = NULL;

public:
    FdOperation() = default;
    FdOperation(const FdOperation &) = delete;
    FdOperation &operator=(const FdOperation &) = delete;
    ~FdOperation() { fd_operation_release(record_); }
    int acquire(int fd)
    {
        if (record_) return -EBUSY;
        int error = 0;
        record_ = fd_operation_acquire(fd, error);
        return error;
    }
    int acquire_process(pcb_t process, int fd)
    {
        if (record_) return -EBUSY;
        int error = 0;
        record_ = fd_operation_acquire_process(process, fd, error);
        return error;
    }
    int acquire_watch(FdWatchTarget *target)
    {
        if (record_) return -EBUSY;
        int error = 0;
        record_ = fd_watch_acquire(target, error);
        return error;
    }
    int watch(FdWatchTarget **target) const { return fd_watch_create(record_, target); }
    int install(pcb_t process, fd_file_handle *handle, int minimum, bool exact)
    {
        if (record_) return -EBUSY;
        return fd_install_handle(process, handle, minimum, exact, &record_);
    }
    fd_file_handle *get() const { return fd_operation_handle(record_); }
    const LinuxIdMapFile *linux_id_map() const { return fd_operation_linux_id_map(record_); }
    int status_flags(uint64_t &flags) const { return fd_get_status_flags(record_, flags); }
    int observe_info(uint64_t &position, uint64_t &flags) const { return fd_observe_info(record_, position, flags); }
    int set_status_flags(uint64_t mask, uint64_t flags) { return fd_set_status_flags(record_, mask, flags); }
    int record_lock(int command, LinuxFileLock &request, uint64_t base)
    {
        return fd_record_lock(record_, command, request, base);
    }
};

// Declare after the operation pin(s), so they outlive this scope. A pair is
// acquired atomically, including two descriptors for the same description.
// No spin lock is held across user copies, VFS callbacks, or waits.
class FdPositionScope
{
    FdOperationRecord *owner_ = NULL;

public:
    FdPositionScope() = default;
    FdPositionScope(const FdPositionScope &) = delete;
    FdPositionScope &operator=(const FdPositionScope &) = delete;
    ~FdPositionScope() { fd_position_end(owner_); }
    int acquire(FdOperation &first, FdOperation *second = NULL, bool update_first = true,
                bool update_second = true)
    {
        if (owner_) return -EBUSY;
        int error = fd_position_begin(first.record_, second ? second->record_ : NULL, update_first, update_second);
        if (!error) owner_ = first.record_;
        return error;
    }
};
