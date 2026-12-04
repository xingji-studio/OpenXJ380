#pragma once

#include <mm/page.h>

struct process_control_block;
struct VforkCompletion;

// The caller holds a KernelOperationScope until disposing this private owner.
// Bind while the child is private and the source address space is pinned.
VforkCompletion *vfork_completion_create();
int vfork_completion_bind(VforkCompletion *completion, process_control_block *child);
void vfork_completion_unbind(VforkCompletion *completion, process_control_block *child);
int vfork_completion_wait(VforkCompletion *completion);
void vfork_completion_dispose(VforkCompletion *completion);

// Exec calls after its last old-image access. Exit notification retains its
// shared-directory lease until quiescent collection finishes old-image cleanup.
void vfork_completion_exec(process_control_block *child);
void vfork_completion_exit(process_control_block *child);
void vfork_completion_reap(process_control_block *child);

// Called before free_page_directory detaches anything. A live vfork child can
// outlive its parent; the final child lease performs a deferred free once.
bool vfork_defer_directory_free(page_directory_t *directory);

class VforkCompletionScope
{
    VforkCompletion *completion;
    bool needed;

public:
    explicit VforkCompletionScope(bool needed)
        : completion(needed ? vfork_completion_create() : nullptr), needed(needed) {}
    ~VforkCompletionScope() { vfork_completion_dispose(completion); }
    bool valid() const { return !needed || completion != nullptr; }
    VforkCompletion *get() const { return completion; }
    VforkCompletionScope(const VforkCompletionScope &) = delete;
    VforkCompletionScope &operator=(const VforkCompletionScope &) = delete;
};
