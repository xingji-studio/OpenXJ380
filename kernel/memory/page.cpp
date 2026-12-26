#include <cpu/lock.h>
#include <cpu/fsgsbase.h>
#include <cpu/longm.h>
#include <cpu/regio.h>
#include <dlinker.h>
#include <krlibc.h>
#include <mm/lazyalloc.h>
#include <mm/page.h>
#include <mm/shared_frame.h>
#include <mm/tlb.h>
#include <mm/uaccess.h>
#include <proto.hpp>
#include <task/pcb.h>
#include <task/exit_status.h>
#include <task/scheduler.h>
#include <task/termination.h>
#include <task/vfork.h>
#include <stdint.h>
#include <wsod.h>

spin_t page_lock;

page_directory_t  kernel_page_dir;
page_directory_t *current_directory = NULL;

extern bool     no_interrupt;
extern uint64_t memory_size;
uint64_t        double_fault_page = 0;
page_t         *page_maps;
void           *early_alloc(size_t size);
extern lock_queue *pcb_group_queue;

static uint64_t page_entry_value(page_directory_t *directory, uint64_t addr);

static void invalidate_page_translation(page_directory_t *directory, uint64_t address)
{
    // User mappings can be active on several CPUs. Kernel/MMIO mapping policy
    // is separate; do not introduce remote waits inside driver/allocator locks.
    if (directory != &kernel_page_dir && address < (1ULL << 47)) tlb_invalidate_user_page(address);
    else flush_tlb(address);
}

static inline uint64_t page_align_up(uint64_t length)
{
    if (length == 0) return 0;
    return (length + PAGE_SIZE - 1) & PAGE_MASK;
}

static bool try_map_user_stack_fault(tcb_t task, uint64_t address)
{
    if (task == NULL || task->parent_group == NULL || task->parent_group->pagedir == NULL) return false;
    if (task->user_stack == 0 || task->user_stack_top <= task->user_stack) return false;
    if (address >= task->user_stack_top) return false;

    uint64_t page_addr = address & PAGE_MASK;
    if (page_entry_value(task->parent_group->pagedir, page_addr) & PTE_PRESENT) return false;

    // Allow stack to grow below user_stack, but prevent collision with heap
    if (page_addr < task->user_stack)
    {
        pcb_t pcb = task->parent_group;
        if (pcb->brk_current != 0 && page_addr < pcb->brk_current + PAGE_SIZE) return false;
    }

    uint64_t phys = alloc_frames(1);
    if (phys == 0) return false;
    memset((void *)phys_to_virt(phys), 0, PAGE_SIZE);
    page_map_to(task->parent_group->pagedir, page_addr, phys,
                PTE_PRESENT | PTE_WRITEABLE | PTE_USER | PTE_FRAME_ALLOCATED);

    if (page_addr < task->user_stack) task->user_stack = page_addr;
    return true;
}

static pcb_t find_process_by_pagedir(page_directory_t *directory)
{
    if (directory == NULL || pcb_group_queue == NULL) return NULL;

    pcb_t ret = NULL;
    spin_lock(&pcb_group_queue->lock);
    queue_foreach(pcb_group_queue, node)
    {
        pcb_t pcb = (pcb_t)node->data;
        if (pcb != NULL && pcb->pagedir == directory)
        {
            ret = pcb;
            break;
        }
    }
    spin_unlock(&pcb_group_queue->lock);
    return ret;
}

static uint64_t find_free_user_range(page_directory_t *directory, uint64_t start, uint64_t length, pcb_t owner)
{
    if (directory == NULL || length == 0) return 0;

    uint64_t aligned_length = page_align_up(length);
    if (aligned_length == 0 || aligned_length >= USER_BRK_START) return 0;

    uint64_t candidate = start < USER_MMAP_START ? USER_MMAP_START : (start & PAGE_MASK);
    const uint64_t limit = USER_BRK_START - aligned_length;

    while (candidate <= limit)
    {
        bool occupied = false;
        if (owner != NULL && vma_find_intersection(&owner->vma_manager, candidate, candidate + aligned_length))
        {
            candidate += PAGE_SIZE;
            continue;
        }
        if (owner != NULL && owner->virt_queue != NULL)
        {
            spin_lock(&owner->virt_queue->lock);
            queue_foreach(owner->virt_queue, node)
            {
                mm_virtual_page_t *vpage = (mm_virtual_page_t *)node->data;
                if (vpage == NULL) continue;

                uint64_t vpage_end = vpage->start + vpage->count * PAGE_SIZE;
                if (!(candidate + aligned_length <= vpage->start || candidate >= vpage_end))
                {
                    candidate = (vpage_end + PAGE_SIZE - 1) & PAGE_MASK;
                    occupied = true;
                    break;
                }
            }
            spin_unlock(&owner->virt_queue->lock);
            if (occupied) continue;
        }
        for (uint64_t offset = 0; offset < aligned_length; offset += PAGE_SIZE)
        {
            if (translate_address(directory, candidate + offset) != 0)
            {
                candidate = ((candidate + offset) & PAGE_MASK) + PAGE_SIZE;
                occupied = true;
                break;
            }
        }

        if (!occupied) return candidate;
    }

    return 0;
}

void            page_init()
{
    uint64_t page_maps_size = memory_size / PAGE_SIZE * sizeof(page_t);
    page_maps               = (page_t *)early_alloc(page_maps_size);
    if (page_maps) memset(page_maps, 0, page_maps_size);
}

page_t *get_page(uint64_t addr)
{
    if (page_maps == NULL) return NULL;
    if (addr >= memory_size) return NULL;
    return page_maps + (addr / PAGE_SIZE);
}

void page_ref(page_t *page)
{
    if (page) page->refcount++;
}
void page_unref(page_t *page)
{
    if (page) page->refcount--;
}

bool page_can_free(page_t *page)
{
    return page ? page->refcount <= 0 : true;
}

void address_ref(uint64_t addr)
{
    page_ref(get_page(addr));
}
void address_unref(uint64_t addr)
{
    page_unref(get_page(addr));
}

bool address_can_free(uint64_t addr)
{
    return page_can_free(get_page(addr));
}

static bool is_huge_page(page_table_entry_t *entry)
{
    return (((uint64_t)entry->value) & PTE_HUGE) != 0;
}

static uint64_t page_entry_value(page_directory_t *directory, uint64_t addr)
{
    if (directory == NULL || directory->table == NULL) return 0;

    uint64_t l4_index = (addr >> 39) & ENTRY_MASK;
    uint64_t l3_index = (addr >> 30) & ENTRY_MASK;
    uint64_t l2_index = (addr >> 21) & ENTRY_MASK;
    uint64_t l1_index = (addr >> 12) & ENTRY_MASK;

    page_table_t *l4 = directory->table;
    uint64_t e4 = l4->entries[l4_index].value;
    if (!(e4 & PTE_PRESENT) || (e4 & PTE_HUGE)) return e4;
    page_table_t *l3 = (page_table_t *)phys_to_virt(e4 & PTE_ADDR_MASK);
    uint64_t e3 = l3->entries[l3_index].value;
    if (!(e3 & PTE_PRESENT) || (e3 & PTE_HUGE)) return e3;
    page_table_t *l2 = (page_table_t *)phys_to_virt(e3 & PTE_ADDR_MASK);
    uint64_t e2 = l2->entries[l2_index].value;
    if (!(e2 & PTE_PRESENT) || (e2 & PTE_HUGE)) return e2;
    page_table_t *l1 = (page_table_t *)phys_to_virt(e2 & PTE_ADDR_MASK);
    return l1->entries[l1_index].value;
}

static void dump_pf_frame_words(struct X64_REGS *frame)
{
    const uint64_t *words = (const uint64_t *)frame;
    write_serial_string("[pf-frame]");
    for (size_t i = 0; i < sizeof(struct X64_REGS) / sizeof(uint64_t); i++)
    {
        if ((i % 4) == 0)
        {
            write_serial_string("\n  +");
            write_serial_hex(i * sizeof(uint64_t));
            write_serial_string(":");
        }
        write_serial_string(" ");
        write_serial_hex(words[i]);
    }
    write_serial_string("\n");
}

static void dump_user_code_bytes(page_directory_t *pagedir, uint64_t rip)
{
    if (pagedir == NULL || rip < 16) return;

    uint64_t start = rip - 16;
    write_serial_string("[pfcode] start=");
    write_serial_hex(start);
    write_serial_string(" bytes:");
    for (size_t i = 0; i < 48; i++)
    {
        uint8_t byte = 0;
        write_serial_string((i % 16) == 0 ? "\n  " : " ");
        if (copy_from_user_pagedir(pagedir, &byte, (const void *)(start + i), sizeof(byte)))
            write_serial_hex(byte);
        else
            write_serial_string("??");
    }
    write_serial_string("\n");
}

static void dump_user_qwords(page_directory_t *pagedir, const char *tag, uint64_t addr, size_t count)
{
    if (pagedir == NULL || tag == NULL || addr == 0) return;

    write_serial_string(tag);
    write_serial_string(" start=");
    write_serial_hex(addr);
    for (size_t i = 0; i < count; i++)
    {
        uint64_t value = 0;
        write_serial_string((i % 4) == 0 ? "\n  " : " ");
        write_serial_string("+");
        write_serial_hex(i * sizeof(uint64_t));
        write_serial_string("=");
        if (copy_from_user_pagedir(pagedir, &value, (const void *)(addr + i * sizeof(uint64_t)), sizeof(value)))
            write_serial_hex(value);
        else
            write_serial_string("??");
    }
    write_serial_string("\n");
}

static void dump_user_frame_chain(page_directory_t *pagedir, uint64_t rbp)
{
    if (pagedir == NULL || rbp == 0) return;

    write_serial_string("[pf-user-bt] rbp=");
    write_serial_hex(rbp);
    write_serial_string("\n");

    uint64_t current = rbp;
    for (size_t depth = 0; depth < 12; depth++)
    {
        uint64_t next = 0;
        uint64_t ret  = 0;
        bool ok_next = copy_from_user_pagedir(pagedir, &next, (const void *)current, sizeof(next));
        bool ok_ret  = copy_from_user_pagedir(pagedir, &ret, (const void *)(current + sizeof(uint64_t)), sizeof(ret));

        write_serial_string("  #");
        write_serial_dec(depth);
        write_serial_string(" frame=");
        write_serial_hex(current);
        write_serial_string(" next=");
        if (ok_next) write_serial_hex(next);
        else write_serial_string("??");
        write_serial_string(" ret=");
        if (ok_ret)
        {
            write_serial_hex(ret);
            if (ret >= USER_MMAP_START)
            {
                write_serial_string(" off_mmap=");
                write_serial_hex(ret - USER_MMAP_START);
            }
            if (ret >= 0x40000000ULL && ret < USER_MMAP_START)
            {
                write_serial_string(" off_main=");
                write_serial_hex(ret - 0x40000000ULL);
            }
        }
        else
        {
            write_serial_string("??");
        }
        write_serial_string("\n");

        if (!ok_next || !ok_ret || next <= current || next - current > (1ULL << 20)) break;
        current = next;
    }
}

static void dump_user_mapping_probe(page_directory_t *pagedir, const char *tag, uint64_t addr)
{
    if (pagedir == NULL || tag == NULL || addr == 0) return;

    uint64_t phys = translate_address(pagedir, addr);
    uint64_t pte  = page_entry_value(pagedir, addr);
    write_serial_string(tag);
    write_serial_string(" va=");
    write_serial_hex(addr);
    write_serial_string(" phys=");
    write_serial_hex(phys);
    write_serial_string(" pte=");
    write_serial_hex(pte);
    write_serial_string(" bytes=");

    for (size_t i = 0; i < 8; i++)
    {
        uint8_t byte = 0;
        write_serial_string(i == 0 ? "" : " ");
        if (copy_from_user_pagedir(pagedir, &byte, (const void *)(addr + i), sizeof(byte)))
            write_serial_hex(byte);
        else
            write_serial_string("??");
    }
    write_serial_string("\n");
}

extern "C" void handle_page_fault(struct X64_REGS *frame, uint64_t error_code)
{
    KernelBoundaryScope kernel_boundary;
    uint64_t scheduler_depth = scheduler_disable_depth();
    close_interrupt;
    disable_scheduler();
    tcb_t current_task = get_current_task();
    uint64_t faulting_address;
    __asm__ volatile("mov %%cr2, %0" : "=r"(faulting_address));

    const char *error_msg = !(error_code & 0x1) ? "NotPresent"
                            : error_code & 0x2  ? "WriteError"
                            : error_code & 0x4  ? "UserMode"
                            : error_code & 0x8  ? "ReservedBitsSet"
                            : error_code & 0x10 ? "DecodeAddress"
                                                : "Unknown";

    // User faults may be satisfied by the process lazy-allocation map.
    if (current_task != NULL)
    {
        pcb_t current_proc = current_task->parent_group;
        if (current_proc != NULL && current_proc->task_level == TASK_APPLICATION_LEVEL && !scheduler_depth &&
            !(error_code & (0x1 | 0x8)) && faulting_address >= PAGE_SIZE &&
            !check_user_overflow(faulting_address, 1))
        {
            // The exception/FPU frame is already private to this stack. Lazy
            // allocation may wait for another CPU's VM operation or allocate;
            // it must not inherit this handler's temporary preemption disable.
            scheduler_restore_depth(scheduler_depth);
            if (!no_interrupt) open_interrupt;
            mm_op_lock_acquire();
            errno_t status = lazy_tryalloc(current_proc, faulting_address);
            bool mapped = status == 0 || (status == -1 && try_map_user_stack_fault(current_task, faulting_address));
            mm_op_lock_release();
            close_interrupt;
            if (mapped)
            {
                scheduler_restore_depth(scheduler_depth);
                // The exception return restores the faulting context's IF.
                return;
            }
            // Fatal fault delivery may never return. A pending user-fault
            // owner must finish after VM cleanup, while still preemptible.
            kernel_boundary.finish();
            disable_scheduler();
            goto err;
        }
    }
err:;
    if (frame && (frame->cs & 3) == 3 && current_task && current_task->parent_group &&
        current_task->parent_group->linux_abi && !scheduler_depth)
    {
        scheduler_restore_depth(scheduler_depth);
        if (!no_interrupt) open_interrupt;
        bool delivered = signal_deliver_fault(frame, SIGSEGV, (error_code & 1) ? 2 : 1,
                                               faulting_address, 14, error_code);
        if (!delivered)
        {
            uint64_t mapping = 0, offset = 0;
            mm_op_lock_acquire();
            vma_t *area = vma_find(&current_task->parent_group->vma_manager, frame->rip);
            if (area) { mapping = area->vm_start; offset = area->vm_offset + frame->rip - area->vm_start; }
            mm_op_lock_release();
            write_serial_fmt("[linux-fault] pid=%llu tid=%llu rip=%llx addr=%llx map=%llx offset=%llx "
                             "rax=%llx rbx=%llx rcx=%llx rdx=%llx rdi=%llx rsi=%llx rbp=%llx rsp=%llx\n",
                             current_task->parent_group->pid, current_task->tid, frame->rip, faulting_address,
                             mapping, offset, frame->rax, frame->rbx, frame->rcx, frame->rdx,
                             frame->rdi, frame->rsi, frame->rbp, frame->rsp);
        }
        close_interrupt;
        if (delivered) return;
        disable_scheduler();
    }
    if (!(error_code & 0x4)) do_wsod("PAGE_FAULT", frame);

    write_serial_string("Page fault virtual address (cr2): ");
    write_serial_hex(faulting_address);
    write_serial_string(" ");
    write_serial_hex(frame->rip);
    write_serial_string("\n");

    write_serial_string("Type: ");
    write_serial_string(error_msg);
    write_serial_string("\n");
    write_serial_fmt("PF cpu lapic=%d gs=0x%x kgs=0x%x current_cpu=0x%x\n",
                     lapic_id(),
                     read_gsbase(),
                     read_kgsbase(),
                     (uint64_t)get_current_cpu());

    if (current_task != NULL)
    {
        uint16_t fs_selector = 0;
        __asm__ __volatile__("mov %%fs, %0" : "=r"(fs_selector));
        write_serial_fmt("Fault Thread Name: %s 0x%x\n", current_task->name, (uint64_t)current_task);
        write_serial_fmt("TID: %d\n", current_task->tid);
        write_serial_string("[pfraw] cr2=");
        write_serial_hex(faulting_address);
        write_serial_string(" rip=");
        write_serial_hex(frame->rip);
        write_serial_string(" rsp=");
        write_serial_hex(frame->rsp);
        write_serial_string(" rax=");
        write_serial_hex(frame->rax);
        write_serial_string(" rbx=");
        write_serial_hex(frame->rbx);
        write_serial_string(" rdx=");
        write_serial_hex(frame->rdx);
        write_serial_string(" rbp=");
        write_serial_hex(frame->rbp);
        write_serial_string("\n");
        write_serial_fmt("[fsbase] pf task=%s tid=%llu tcb=0x%llx hw=0x%llx fs_sel=0x%llx rip=0x%llx rsp=0x%llx err=0x%llx\n",
                         current_task->name, current_task->tid, current_task->fs_base, read_fsbase(),
                         fs_selector, frame->rip, frame->rsp, error_code);
        write_serial_fmt("[pfregs] rax=0x%llx rbx=0x%llx rcx=0x%llx rdx=0x%llx rbp=0x%llx rsi=0x%llx rdi=0x%llx\n",
                         frame->rax, frame->rbx, frame->rcx, frame->rdx, frame->rbp, frame->rsi, frame->rdi);
        write_serial_fmt("[pfregs] r8=0x%llx r9=0x%llx r10=0x%llx r11=0x%llx r12=0x%llx r13=0x%llx r14=0x%llx r15=0x%llx\n",
                         frame->r8, frame->r9, frame->r10, frame->r11, frame->r12, frame->r13, frame->r14,
                         frame->r15);
        if (current_task->parent_group != NULL)
        {
            uint64_t fs_canary_addr = read_fsbase() + 0x28;
            uint64_t fs_canary_phys = translate_address(current_task->parent_group->pagedir, fs_canary_addr);
            uint64_t fs_canary_pte  = page_entry_value(current_task->parent_group->pagedir, fs_canary_addr);
            uint64_t canary_value   = fs_canary_phys != 0 ? *(uint64_t *)phys_to_virt(fs_canary_phys) : 0;
            write_serial_fmt("[pfcheck] fs28=0x%llx phys=0x%llx pte=0x%llx val=0x%llx cr2_pte=0x%llx\n",
                             fs_canary_addr, fs_canary_phys, fs_canary_pte, canary_value,
                             page_entry_value(current_task->parent_group->pagedir, faulting_address));
            dump_user_code_bytes(current_task->parent_group->pagedir, frame->rip);
            dump_user_qwords(current_task->parent_group->pagedir, "[pf-user-rsp]", frame->rsp, 12);
            if (frame->rbp >= 0x40)
                dump_user_qwords(current_task->parent_group->pagedir, "[pf-user-rbp]", frame->rbp - 0x40, 16);
            dump_user_frame_chain(current_task->parent_group->pagedir, frame->rbp);
            dump_user_mapping_probe(current_task->parent_group->pagedir, "[pf-map-rip]",
                                    frame->rip & PAGE_MASK);
            if (frame->rip >= USER_MMAP_START)
                dump_user_mapping_probe(current_task->parent_group->pagedir, "[pf-map-libc-base]",
                                        USER_MMAP_START);
            dump_user_mapping_probe(current_task->parent_group->pagedir, "[pf-map-main-base]", 0x40000000ULL);
        }
        dump_pf_frame_words(frame);
    }
    else
    {
        write_serial_string("Fault Thread Name: <none>\n");
        write_serial_string("TID: <none>\n");
    }

    backtrace(frame);

    if (error_code & 0x4)
    {
        ulog_err("Page Fault (0x0000000e)");
        if (current_task != NULL && current_task->parent_group != NULL)
        {
            auto *process = current_task->parent_group;
            kill_proc(process, process->linux_abi ? process_signal_exit(SIGSEGV) : 128 + SIGSEGV, true);
            scheduler_restore_depth(scheduler_depth);
            open_interrupt;
            scheduler_yield();
            while (1) { __asm__ __volatile__("hlt"); }
        }
        if (current_task != NULL && current_task->task_level == TASK_APPLICATION_LEVEL)
        {
            kill_thread(current_task);
            scheduler_restore_depth(scheduler_depth);
            open_interrupt;
            scheduler_yield();
        }
        scheduler_restore_depth(scheduler_depth);
        return;
    }

    while (1)
    {
        __asm__ __volatile__("hlt");
    }
}

void page_table_clear(page_table_t *table)
{
    for (int i = 0; i < 512; i++)
    {
        table->entries[i].value = 0;
    }
}

static bool page_leaf_mapped(uint64_t entry)
{
    // PROT_NONE can retain an owned or shared frame without PTE_PRESENT.
    return (entry & PTE_PRESENT) ||
           ((entry & PTE_ADDR_MASK) && (entry & (PTE_FRAME_ALLOCATED | PTE_SHARED_FRAME)));
}

static page_table_t *page_leaf_table(page_directory_t *directory, uint64_t addr)
{
    if (!directory || !directory->table) return nullptr;
    page_table_t *table = directory->table;
    for (int shift = 39; shift >= 21; shift -= 9)
    {
        uint64_t entry = table->entries[(addr >> shift) & ENTRY_MASK].value;
        if (!(entry & PTE_PRESENT) || (entry & PTE_HUGE)) return nullptr;
        table = static_cast<page_table_t *>(phys_to_virt(entry & PTE_ADDR_MASK));
        if (!table) return nullptr;
    }
    return table;
}

static void release_page_leaf(uint64_t entry)
{
    if (entry & PTE_SHARED_FRAME) shared_frame_release(entry & PTE_ADDR_MASK);
    else if (entry & PTE_FRAME_ALLOCATED) free_frame(entry & PTE_ADDR_MASK);
}

bool page_table_next_mapped(page_directory_t *directory, uint64_t start, uint64_t end, uint64_t *out_addr)
{
    if (!directory || !directory->table || !out_addr || start >= end) return false;
    uint64_t addr = start & PAGE_MASK;
    while (addr < end)
    {
        page_table_t *table = directory->table;
        uint64_t span = PAGE_SIZE;
        bool mapped = false;
        for (int shift = 39; shift >= 12; shift -= 9)
        {
            span = 1ULL << shift;
            uint64_t entry = table->entries[(addr >> shift) & ENTRY_MASK].value;
            if (shift == 12)
            {
                mapped = page_leaf_mapped(entry);
                break;
            }
            if (!(entry & PTE_PRESENT)) break;
            if (entry & PTE_HUGE)
            {
                mapped = true;
                break;
            }
            table = static_cast<page_table_t *>(phys_to_virt(entry & PTE_ADDR_MASK));
            if (!table) break;
        }
        if (mapped)
        {
            *out_addr = addr;
            return true;
        }
        // V8 reserves TB-sized sparse ranges. Skip the entire missing table
        // interval instead of translating every absent 4 KiB page. Callers
        // retain the same memory-operation/lifetime scope as the page helpers.
        uint64_t next = (addr | (span - 1)) + 1;
        if (next <= addr) return false;
        addr = next;
    }
    return false;
}

bool page_table_get_flags(page_directory_t *directory, uint64_t addr, uint64_t *out_flags)
{
    if (directory == NULL || directory->table == NULL || out_flags == NULL) return false;

    uint64_t l4_index = (((addr >> 39)) & 0x1FF);
    uint64_t l3_index = (((addr >> 30)) & 0x1FF);
    uint64_t l2_index = (((addr >> 21)) & 0x1FF);
    uint64_t l1_index = (((addr >> 12)) & 0x1FF);

    page_table_t *pml4 = directory->table;

    if (!(pml4->entries[l4_index].value & PTE_PRESENT)) return false;
    if (pml4->entries[l4_index].value & PTE_HUGE)
    {
        *out_flags = pml4->entries[l4_index].value & ~PTE_ADDR_MASK;
        return true;
    }

    page_table_t *pdpt = (page_table_t *)phys_to_virt(pml4->entries[l4_index].value & PTE_ADDR_MASK);
    if (pdpt == NULL) return false;
    if (!(pdpt->entries[l3_index].value & PTE_PRESENT)) return false;
    if (pdpt->entries[l3_index].value & PTE_HUGE)
    {
        *out_flags = pdpt->entries[l3_index].value & ~PTE_ADDR_MASK;
        return true;
    }

    page_table_t *pd = (page_table_t *)phys_to_virt(pdpt->entries[l3_index].value & PTE_ADDR_MASK);
    if (pd == NULL) return false;
    if (!(pd->entries[l2_index].value & PTE_PRESENT)) return false;
    if (pd->entries[l2_index].value & PTE_HUGE)
    {
        *out_flags = pd->entries[l2_index].value & ~PTE_ADDR_MASK;
        return true;
    }

    page_table_t *pt = (page_table_t *)phys_to_virt(pd->entries[l2_index].value & PTE_ADDR_MASK);
    if (pt == NULL) return false;
    uint64_t leaf = pt->entries[l1_index].value;
    // PROT_NONE clears hardware presence without releasing the owned frame.
    // Report that retained leaf too; access checks still require PTE_PRESENT.
    if (!page_leaf_mapped(leaf)) return false;

    *out_flags = leaf & ~PTE_ADDR_MASK;
    return true;
}

bool page_table_update_flags(page_directory_t *directory, uint64_t addr, uint64_t new_flags)
{
    if (directory == NULL || directory->table == NULL) return false;

    page_table_t *pml4     = directory->table;
    uint64_t      l4_index = (((addr >> 39)) & 0x1FF);
    uint64_t      l3_index = (((addr >> 30)) & 0x1FF);
    uint64_t      l2_index = (((addr >> 21)) & 0x1FF);
    uint64_t      l1_index = (((addr >> 12)) & 0x1FF);

    if (!(pml4->entries[l4_index].value & PTE_PRESENT)) return false;
    if (pml4->entries[l4_index].value & PTE_HUGE)
    {
        uint64_t phys                 = pml4->entries[l4_index].value & PTE_ADDR_MASK;
        pml4->entries[l4_index].value = phys | new_flags;
        invalidate_page_translation(directory, addr);
        return true;
    }

    page_table_t *pdpt = (page_table_t *)phys_to_virt(pml4->entries[l4_index].value & PTE_ADDR_MASK);
    if (pdpt == NULL) return false;
    if (!(pdpt->entries[l3_index].value & PTE_PRESENT)) return false;
    if (pdpt->entries[l3_index].value & PTE_HUGE)
    {
        uint64_t phys                 = pdpt->entries[l3_index].value & PTE_ADDR_MASK;
        pdpt->entries[l3_index].value = phys | new_flags;
        invalidate_page_translation(directory, addr);
        return true;
    }

    page_table_t *pd = (page_table_t *)phys_to_virt(pdpt->entries[l3_index].value & PTE_ADDR_MASK);
    if (pd == NULL) return false;
    if (!(pd->entries[l2_index].value & PTE_PRESENT)) return false;
    if (pd->entries[l2_index].value & PTE_HUGE)
    {
        uint64_t phys               = pd->entries[l2_index].value & PTE_ADDR_MASK;
        pd->entries[l2_index].value = phys | new_flags;
        invalidate_page_translation(directory, addr);
        return true;
    }

    page_table_t *pt = (page_table_t *)phys_to_virt(pd->entries[l2_index].value & PTE_ADDR_MASK);
    if (pt == NULL) return false;
    uint64_t leaf = pt->entries[l1_index].value;
    if (!page_leaf_mapped(leaf)) return false;

    if ((leaf & PTE_PRIVATE_IMAGE) && (new_flags & PTE_WRITEABLE)) return false;
    uint64_t phys               = leaf & PTE_ADDR_MASK;
    uint64_t keep               = leaf & (PTE_FRAME_ALLOCATED | PTE_SHARED_FRAME | PTE_PRIVATE_IMAGE);
    pt->entries[l1_index].value = phys | keep | new_flags;

    invalidate_page_translation(directory, addr);
    return true;
}

page_table_t *page_table_create(page_table_entry_t *entry, bool user)
{
    if (entry->value == (uint64_t)NULL)
    {
        uint64_t frame = alloc_frames(1);
        page_table_t *table = (page_table_t *)phys_to_virt(frame);
        page_table_clear(table);
        // Hardware page walks on another CPU must never see an uncleared table.
        // Entries are naturally aligned in the page-aligned hardware table,
        // although their ABI type is packed. x86 store ordering plus a compiler
        // barrier publishes initialization without a libatomic dependency.
        __asm__ volatile("" ::: "memory");
        entry->value = frame | PTE_PRESENT | PTE_WRITEABLE | (user ? PTE_USER : 0);
        return table;
    }
    entry->value        |= (user ? PTE_USER : 0);
    page_table_t *table  = (page_table_t *)phys_to_virt(entry->value & PTE_ADDR_MASK);
    return table;
}

page_directory_t *get_kernel_pagedir()
{
    return &kernel_page_dir;
}

static page_directory_t early_page_directory;

page_directory_t *get_current_directory()
{
    page_table_t *table = (page_table_t *)phys_to_virt(get_cr3());
    if (table == kernel_page_dir.table) return &kernel_page_dir;

    PROCESSOR_INFO *cpu = get_current_cpu();
    if (cpu != NULL)
    {
        tcb_t task = cpu->current_task;
        page_directory_t *directory =
            task != NULL && task->parent_group != NULL ? task->parent_group->pagedir : NULL;
        if (directory != NULL && directory->table == table) return directory;

        // A loader may temporarily use another address space with scheduling
        // disabled. Never share this scratch descriptor across CPUs. Callers
        // saving an address space across a switch must keep their own CR3 copy.
        cpu->temporary_page_directory.table = table;
        return &cpu->temporary_page_directory;
    }

    // Only the BSP executes before CPU state is initialized.
    early_page_directory.table = table;
    return &early_page_directory;
}

EXPORT_SYMBOL(get_current_directory);

static void free_failed_page_table_copy(page_table_t *table, int level, bool kernel_space)
{
    if (table == NULL || (level <= 1 && kernel_space)) return;
    // Every table above a leaf is private to this unpublished clone. Upper
    // half leaf tables and huge entries are borrowed from the source instead.
    // Roll back only resources whose ownership the copier actually acquired.
    for (unsigned i = 0; i < 512; ++i)
    {
        uint64_t entry = table->entries[i].value;
        if (entry & PTE_HUGE) continue;
        if (level <= 1)
        {
            if (!(entry & PTE_ADDR_MASK)) continue;
            if (entry & PTE_SHARED_FRAME) shared_frame_release(entry & PTE_ADDR_MASK);
            else if (entry & PTE_FRAME_ALLOCATED) free_frame(entry & PTE_ADDR_MASK);
        }
        else if (entry & PTE_PRESENT)
        {
            page_table_t *child = (page_table_t *)phys_to_virt(entry & PTE_ADDR_MASK);
            free_failed_page_table_copy(child, level - 1, level == 4 ? i >= 256 : kernel_space);
        }
    }
    free_frame((uint64_t)virt_to_phys((uint64_t)table));
}

static page_table_t *copy_page_table_recursive(page_table_t *source_table, int level, bool all_copy, bool kernel_space)
{
    if (source_table == NULL) return NULL;
    if (level <= 1)
    {
        if (kernel_space) { return source_table; }

        uint64_t      frame          = alloc_frames(1);
        if (frame == 0) return NULL;
        page_table_t *new_page_table = (page_table_t *)phys_to_virt(frame);
        page_table_clear(new_page_table);
        for (int i = 0; i < 512; i++)
        {
            uint64_t source_entry = source_table->entries[i].value;
            if (!(source_entry & PTE_PRESENT) &&
                (!(source_entry & PTE_ADDR_MASK) || !(source_entry & (PTE_FRAME_ALLOCATED | PTE_SHARED_FRAME))))
            {
                new_page_table->entries[i].value = 0;
                continue;
            }

            if (source_entry & PTE_HUGE)
            {
                new_page_table->entries[i].value = source_entry;
                continue;
            }

            // Shared memory keeps one independent frame reference per child PTE.
            // Its backing may already outlive all descriptors in the parent.
            if (source_entry & PTE_SHARED_FRAME)
            {
                if (!shared_frame_retain(source_entry & PTE_ADDR_MASK))
                {
                    free_failed_page_table_copy(new_page_table, level, kernel_space);
                    return NULL;
                }
                new_page_table->entries[i].value = source_entry;
                continue;
            }

            // fork needs a private snapshot of every ordinary user page. Some
            // mmap/lazy pages do not carry PTE_FRAME_ALLOCATED, but sharing
            // them lets the parent corrupt the child's heap/stack view.
            uint64_t source_phys = source_entry & PTE_ADDR_MASK;
            uint64_t new_phys    = alloc_frames(1);
            if (new_phys == 0)
            {
                free_failed_page_table_copy(new_page_table, level, kernel_space);
                return NULL;
            }

            memcpy((void *)phys_to_virt(new_phys), (const void *)phys_to_virt(source_phys), PAGE_SIZE);
            new_page_table->entries[i].value = (source_entry & ~PTE_ADDR_MASK) | new_phys | PTE_FRAME_ALLOCATED;
        }
        return new_page_table;
    }

    uint64_t      phy_frame = alloc_frames(1);
    if (phy_frame == 0) return NULL;
    page_table_t *new_table = (page_table_t *)(phys_to_virt(phy_frame));
    page_table_clear(new_table);
    for (uint64_t i = 0; i < (all_copy ? 512 : (level == 4 ? 256 : 512)); i++)
    {
        if (!(source_table->entries[i].value & PTE_PRESENT))
        {
            new_table->entries[i].value = 0;
            continue;
        }
        if (source_table->entries[i].value & PTE_HUGE)
        {
            // 指向一块2M的页
            new_table->entries[i].value = source_table->entries[i].value;
            continue;
        }

        // 指向一个4K的页表
        page_table_t *source_page_table_next =
            (page_table_t *)phys_to_virt(source_table->entries[i].value & PTE_ADDR_MASK);
        page_table_t *new_page_table = copy_page_table_recursive(source_page_table_next, level - 1, all_copy,
                                                                 level != 4 ? kernel_space : i >= 256);
        if (new_page_table == NULL)
        {
            free_failed_page_table_copy(new_table, level, kernel_space);
            return NULL;
        }
        new_table->entries[i].value =
            (uint64_t)virt_to_phys((uint64_t)new_page_table) | (source_table->entries[i].value & ~PTE_ADDR_MASK);
    }
    return new_table;
}

static void free_page_table_recursive(page_table_t *table, int level, bool failed_clone = false)
{
    if (table == NULL) return;
    if (level <= 1)
    {
        for (int i = 0; i < 512; i++)
        {
            uint64_t entry = table->entries[i].value;
            if ((entry & PTE_ADDR_MASK) && (entry & PTE_SHARED_FRAME))
            {
                shared_frame_release(entry & PTE_ADDR_MASK);
                table->entries[i].value = 0;
                continue;
            }
            // A failed bootstrap clone owns only the ordinary pages it copied;
            // a special leaf copied verbatim still belongs to its source.
            if ((entry & PTE_ADDR_MASK) && (entry & PTE_FRAME_ALLOCATED) &&
                (!failed_clone || !(entry & PTE_HUGE)))
            {
                free_frame(entry & PTE_ADDR_MASK);
                table->entries[i].value = 0;
            }
        }
        free_frame((uint64_t)virt_to_phys((uint64_t)table));
        return;
    }

    for (int i = 0; i < (level == 4 ? 256 : 512); i++)
    {
        uint64_t entry = table->entries[i].value;
        if (!(entry & PTE_PRESENT)) continue;
        if (entry & PTE_HUGE) continue;//竟然没有检查,还是保险点吧！！！！

        page_table_t *page_table_next = (page_table_t *)(phys_to_virt(table->entries[i].value & PTE_ADDR_MASK));
        free_page_table_recursive(page_table_next, level - 1, failed_clone);
    }
    free_frame((uint64_t)virt_to_phys((uint64_t)table));
}

// The caller stabilizes the source: either permanent bootstrap mappings, or
// a process preparation pin plus the preemptible user-memory writer gate.
// All new tables and ordinary leaves remain private until publication.
static page_table_t *copy_private_user_tables(page_table_t *source, int level)
{
    if (source == NULL) return NULL;
    uint64_t frame = alloc_frames(1);
    if (frame == 0) return NULL;
    page_table_t *copy = (page_table_t *)phys_to_virt(frame);
    page_table_clear(copy);

    for (int i = 0; i < (level == 4 ? 256 : 512); ++i)
    {
        uint64_t entry = source->entries[i].value;
        if (!(entry & PTE_PRESENT) &&
            (level != 1 || !(entry & PTE_ADDR_MASK) || !(entry & (PTE_FRAME_ALLOCATED | PTE_SHARED_FRAME)))) continue;
        if (entry & PTE_HUGE)
        {
            copy->entries[i].value = entry;
            continue;
        }

        uint64_t child;
        if (level == 1)
        {
            if (entry & PTE_SHARED_FRAME)
            {
                if (!shared_frame_retain(entry & PTE_ADDR_MASK))
                {
                    free_page_table_recursive(copy, level, true);
                    return NULL;
                }
                copy->entries[i].value = entry;
                continue;
            }
            child = alloc_frames(1);
            if (child == 0)
            {
                free_page_table_recursive(copy, level, true);
                return NULL;
            }
            memcpy(phys_to_virt(child), phys_to_virt(entry & PTE_ADDR_MASK), PAGE_SIZE);
            copy->entries[i].value = child | (entry & ~PTE_ADDR_MASK) | PTE_FRAME_ALLOCATED;
        }
        else
        {
            page_table_t *table = copy_private_user_tables(
                (page_table_t *)phys_to_virt(entry & PTE_ADDR_MASK), level - 1);
            if (table == NULL)
            {
                free_page_table_recursive(copy, level, true);
                return NULL;
            }
            child = (uint64_t)virt_to_phys((uint64_t)table);
            copy->entries[i].value = child | (entry & ~PTE_ADDR_MASK);
        }
    }
    return copy;
}

page_directory_t *clone_page_directory(page_directory_t *dir, bool all_copy)
{
    // Kernel low-half bootstrap tables have a permanent lifetime and are not
    // mutated after boot. Other sources still require the existing whole-copy
    // protocol; an entry snapshot alone cannot pin a live process's child table.
    bool bootstrap_copy = dir == &kernel_page_dir && !all_copy;
    if (!bootstrap_copy) spin_lock(&page_lock);
    page_directory_t *new_directory = (page_directory_t *)(malloc(sizeof(page_directory_t)));
    if (new_directory == NULL)
    {
        if (!bootstrap_copy) spin_unlock(&page_lock);
        return NULL;
    }
    new_directory->table = bootstrap_copy ? copy_private_user_tables(dir->table, 4) :
                                           copy_page_table_recursive(dir->table, 4, all_copy, false);
    if (new_directory->table == NULL)
    {
        free(new_directory);
        if (!bootstrap_copy) spin_unlock(&page_lock);
        return NULL;
    }
    if (!all_copy)
    {
        // This is a bounded root-entry snapshot, not a physical-page copy. All
        // upper-half mappings retain their existing shared ownership.
        if (bootstrap_copy) spin_lock(&page_lock);
        memcpy((uint64_t *)new_directory->table + 256, (uint64_t *)dir->table + 256, PAGE_SIZE / 2);
        if (bootstrap_copy) spin_unlock(&page_lock);
    }
    if (!bootstrap_copy) spin_unlock(&page_lock);
    return new_directory;
}

page_directory_t *clone_pinned_user_directory(page_directory_t *dir)
{
    // The fork caller holds its source's preparation pin across this entire
    // copy and MmOperationScope across the page/VMA/lazy-state snapshot. A
    // short entry snapshot alone cannot protect a source table's lifetime.
    if (dir == NULL || dir->table == NULL || scheduler_disable_depth()) return NULL;
    auto *copy = static_cast<page_directory_t *>(malloc(sizeof(page_directory_t)));
    if (copy == NULL) return NULL;
    copy->table = copy_private_user_tables(dir->table, 4);
    if (copy->table == NULL)
    {
        free(copy);
        return NULL;
    }
    spin_lock(&page_lock);
    memcpy((uint64_t *)copy->table + 256, (uint64_t *)dir->table + 256, PAGE_SIZE / 2);
    spin_unlock(&page_lock);
    return copy;
}

void free_page_directory(page_directory_t *dir)
{
    if (dir == NULL) return;
    // A vfork child owns a separate borrow even if its waiting parent exits.
    // The last borrow performs this destruction after old-image access ends.
    if (vfork_defer_directory_free(dir)) return;
    // The caller exclusively owns an unpublished directory, or has withdrawn
    // its process and proved that no CPU/thread can still use the address space.
    // Detach only metadata under the lock; recursive frame/heap reclamation
    // must remain preemptible. This is not a concurrent-exec lifetime mechanism.
    spin_lock(&page_lock);
    page_table_t *table = dir->table;
    dir->table = NULL;
    spin_unlock(&page_lock);
    free_page_table_recursive(table, 4);
    free(dir);
}

void unmap_page(page_directory_t *directory, uint64_t vaddr)
{
    page_table_t *table = page_leaf_table(directory, vaddr);
    if (!table) return;
    uint64_t index = (vaddr >> 12) & ENTRY_MASK;
    uint64_t entry = table->entries[index].value;
    if (!page_leaf_mapped(entry)) return;
    table->entries[index].value = 0;
    invalidate_page_translation(directory, vaddr);
    release_page_leaf(entry);
}

// The caller serializes page-table writers. Other CPUs may keep accessing the
// old translations until the synchronous shootdown completes, so retain every
// detached frame (including shared references) through the last acknowledgment.
static void change_page_range(page_directory_t *directory, uint64_t start, uint64_t end, bool unmap, uint64_t new_flags)
{
    uint64_t retired[TLB_BATCH_PAGES];
    uint64_t page = start;
    while (page_table_next_mapped(directory, page, end, &page))
    {
        // Kernel mappings keep local invalidation and huge mappings keep the
        // single-page helpers' policy. Never batch across a page-table edge.
        page_table_t *table = nullptr;
        if (directory != &kernel_page_dir && page < (1ULL << 47))
            table = page_leaf_table(directory, page);
        if (!table)
        {
            if (unmap) unmap_page(directory, page);
            else page_table_update_flags(directory, page, new_flags);
            if (page > uint64_t(-1) - PAGE_SIZE) break;
            page += PAGE_SIZE;
            continue;
        }

        uint64_t index = (page >> 12) & ENTRY_MASK;
        uint32_t count = 0;
        while (count < TLB_BATCH_PAGES && index + count <= ENTRY_MASK && page + count * PAGE_SIZE < end)
        {
            page_table_entry_t &slot = table->entries[index + count];
            uint64_t entry = slot.value;
            if (!page_leaf_mapped(entry)) break;
            if (unmap)
            {
                retired[count] = entry;
                slot.value = 0;
            }
            else
            {
                constexpr uint64_t keep = PTE_ADDR_MASK | PTE_FRAME_ALLOCATED | PTE_SHARED_FRAME | PTE_PRIVATE_IMAGE;
                slot.value = (entry & keep) | new_flags;
            }
            ++count;
        }
        if (count)
        {
            tlb_invalidate_user_range(page, count);
            if (unmap)
                for (uint32_t i = 0; i < count; ++i) release_page_leaf(retired[i]);
        }
        page += (count ? count : 1) * PAGE_SIZE;
    }
}

void unmap_page_range(page_directory_t *directory, uint64_t vaddr, uint64_t size)
{
    if (size > uint64_t(-1) - vaddr) return;
    change_page_range(directory, vaddr, vaddr + size, true, 0);
}

bool page_seal_private_image(page_directory_t *directory, uint64_t start, uint64_t end)
{
    // The directory has never run. No CPU can hold a translation for these
    // leaves, and the loader owns rollback of both adopted and ordinary pages.
    for (uint64_t page = start; page < end; page += PAGE_SIZE)
    {
        page_table_t *table = page_leaf_table(directory, page);
        if (!table) return false;
        page_table_entry_t &slot = table->entries[(page >> 12) & ENTRY_MASK];
        uint64_t entry = slot.value;
        constexpr uint64_t required = PTE_PRESENT | PTE_USER | PTE_FRAME_ALLOCATED;
        if ((entry & required) != required || (entry & (PTE_HUGE | PTE_SHARED_FRAME)) ||
            !shared_frame_adopt(entry & PTE_ADDR_MASK)) return false;
        slot.value = (entry & ~(PTE_WRITEABLE | PTE_FRAME_ALLOCATED)) | PTE_SHARED_FRAME | PTE_PRIVATE_IMAGE;
    }
    return true;
}

static bool detach_private_image_pages(page_directory_t *directory, uint64_t start, uint64_t end)
{
    // A private image may have fork descendants, even across PROT_NONE.
    // Copy with the old protection first. If memory runs out, earlier copies
    // remain identical private snapshots and no write access has been granted.
    uint64_t page = start;
    while (page_table_next_mapped(directory, page, end, &page))
    {
        page_table_t *table = page_leaf_table(directory, page);
        if (table)
        {
            page_table_entry_t &slot = table->entries[(page >> 12) & ENTRY_MASK];
            uint64_t entry = slot.value;
            if (entry & PTE_PRIVATE_IMAGE)
            {
                uint64_t copy = alloc_frames(1);
                if (!copy) return false;
                uint64_t source = entry & PTE_ADDR_MASK;
                memcpy(phys_to_virt(copy), phys_to_virt(source), PAGE_SIZE);
                constexpr uint64_t strip = PTE_ADDR_MASK | PTE_SHARED_FRAME | PTE_PRIVATE_IMAGE;
                slot.value = copy | (entry & ~strip) | PTE_FRAME_ALLOCATED;
                invalidate_page_translation(directory, page);
                shared_frame_release(source);
            }
        }
        page += PAGE_SIZE;
    }
    return true;
}

bool page_table_update_flags_range(page_directory_t *directory, uint64_t start, uint64_t end, uint64_t new_flags)
{
    if ((new_flags & PTE_WRITEABLE) && !detach_private_image_pages(directory, start, end)) return false;
    change_page_range(directory, start, end, false, new_flags);
    return true;
}

bool page_map_new_user_page(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags)
{
    if (directory == NULL || directory->table == NULL || (addr & (PAGE_SIZE - 1)) || addr < PAGE_SIZE ||
        check_user_overflow(addr, PAGE_SIZE) || frame == 0 || (frame & ~PTE_ADDR_MASK) ||
        !(flags & PTE_USER) || !page_leaf_mapped(frame | flags)) return false;

    page_table_t *table = directory->table;
    page_table_entry_t *created[3] = {};
    uint32_t created_count = 0;
    bool ready = true;
    for (int shift = 39; shift >= 21; shift -= 9)
    {
        page_table_entry_t *entry = &table->entries[(addr >> shift) & ENTRY_MASK];
        if (entry->value == 0)
        {
            uint64_t physical = alloc_frames(1);
            if (!physical)
            {
                ready = false;
                break;
            }
            page_table_t *next = (page_table_t *)phys_to_virt(physical);
            if (next == NULL)
            {
                free_frames(physical, 1);
                ready = false;
                break;
            }
            page_table_clear(next);
            __asm__ volatile("" ::: "memory");
            entry->value = physical | PTE_PRESENT | PTE_WRITEABLE | PTE_USER;
            created[created_count++] = entry;
        }
        // A huge page, supervisor path, or NX parent cannot implement the
        // requested independent user-page permissions. Do not split or widen it.
        if ((entry->value & (PTE_PRESENT | PTE_USER | PTE_WRITEABLE | PTE_HUGE | PTE_NO_EXECUTE)) !=
            (PTE_PRESENT | PTE_USER | PTE_WRITEABLE))
        {
            ready = false;
            break;
        }
        table = (page_table_t *)phys_to_virt(entry->value & PTE_ADDR_MASK);
        if (table == NULL)
        {
            ready = false;
            break;
        }
    }
    if (ready && table->entries[(addr >> 12) & ENTRY_MASK].value == 0)
    {
        table->entries[(addr >> 12) & ENTRY_MASK].value = frame | flags;
        flush_tlb(addr);
        return true;
    }
    // Runtime faults hold the VM writer gate, but another CPU can still walk
    // this empty path. Detach every new table, invalidate cached intermediate
    // entries, then release frames; the caller retains its unmapped data page.
    uint64_t retired[3] = {};
    uint32_t retired_count = 0;
    while (created_count)
    {
        page_table_entry_t *entry = created[--created_count];
        retired[retired_count++] = entry->value & PTE_ADDR_MASK;
        entry->value = 0;
    }
    if (retired_count) invalidate_page_translation(directory, addr);
    for (uint32_t index = 0; index < retired_count; ++index) free_frames(retired[index], 1);
    return false;
}

bool page_map_new_user_range(page_directory_t *directory, uint64_t addr, uint64_t length, uint64_t flags)
{
    if (!directory || addr < PAGE_SIZE || !length || ((addr | length) & (PAGE_SIZE - 1)) ||
        !(flags & PTE_USER) || check_user_overflow(addr, length)) return false;

    uint64_t mapped = 0;
    for (; mapped < length; mapped += PAGE_SIZE)
    {
        const uint64_t frame = alloc_frames(1);
        if (!frame) break;
        void *buffer = phys_to_virt(frame);
        if (buffer)
        {
            memset(buffer, 0, PAGE_SIZE);
            if (page_map_new_user_page(directory, addr + mapped, frame, flags | PTE_FRAME_ALLOCATED)) continue;
        }
        free_frames(frame, 1);
        break;
    }
    if (mapped == length) return true;
    if (mapped) unmap_page_range(directory, addr, mapped);
    return false;
}

void page_map_to(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags)
{
    uint64_t l4_index = (((addr >> 39)) & 0x1FF);
    uint64_t l3_index = (((addr >> 30)) & 0x1FF);
    uint64_t l2_index = (((addr >> 21)) & 0x1FF);
    uint64_t l1_index = (((addr >> 12)) & 0x1FF);

    page_table_t *l4_table = directory->table;
    page_table_t *l3_table = page_table_create(&(l4_table->entries[l4_index]), !!(flags & PTE_USER));
    page_table_t *l2_table = page_table_create(&(l3_table->entries[l3_index]), !!(flags & PTE_USER));
    page_table_t *l1_table = page_table_create(&(l2_table->entries[l2_index]), !!(flags & PTE_USER));

    if (!frame) { serial_wprintf("WARNING: Invalid frame addr: 0\n"); }

    uint64_t previous = l1_table->entries[l1_index].value;
    l1_table->entries[l1_index].value = (frame & PTE_ADDR_MASK) | flags;

    // New nonpresent leaves have no cached translation. Replacement and
    // permission changes must retire translations before the old frame is reused.
    if (previous) invalidate_page_translation(directory, addr);
    else flush_tlb(addr);
}

EXPORT_SYMBOL(page_map_to);

void switch_process_page_directory(page_directory_t *dir)
{
    uint64_t scheduler_depth = scheduler_disable_depth();
    bool was_interrupt_enabled = are_interrupts_enabled();

    disable_scheduler();
    close_interrupt;
    pcb_t pcb    = get_current_task()->parent_group;
    pcb->pagedir = dir;
    switch_page_directory(dir);

    scheduler_restore_depth(scheduler_depth);
    if (was_interrupt_enabled && !no_interrupt) open_interrupt;
}

void switch_page_directory(page_directory_t *dir)
{
    // if (cpu->ready) {
    //     cpu->directory = dir;
    // } else {
    current_directory = dir;
    // }
    page_table_t *physical_table = (page_table_t *)(virt_to_phys((uint64_t)((page_table_t *)((uint64_t)dir->table))));
    // write_serial_string("Switch Page Directory:\nPhysAddr:");
    // write_serial_hex((uint64_t)(physical_table));
    // write_serial_string("\nVirtAddr:");
    // write_serial_hex((uint64_t)(phys_to_virt((uint64_t)(physical_table))));
    // write_serial_string("\n");
    __asm__ volatile("mov %0, %%cr3" : : "r"(physical_table));
}

uint64_t page_alloc_random(page_directory_t *directory, uint64_t length, uint64_t flags)
{
    if (length == 0) return 0;

    uint64_t aligned_length = page_align_up(length);
    if (aligned_length == 0) return 0;

    MmOperationScope operation((flags & PTE_USER) != 0);
    size_t frame_count = aligned_length / PAGE_SIZE;
    uint64_t frame = alloc_frames(frame_count);
    if (frame == 0) return 0;

    uint64_t addr = frame;
    if (flags & PTE_USER)
    {
        pcb_t owner = find_process_by_pagedir(directory);
        uint64_t start = (owner != NULL && owner->mmap_start >= USER_MMAP_START) ? owner->mmap_start : USER_MMAP_START;
        addr = find_free_user_range(directory, start, aligned_length, owner);
        if (addr == 0 && start != USER_MMAP_START)
        {
            addr = find_free_user_range(directory, USER_MMAP_START, aligned_length, owner);
        }
        if (addr == 0)
        {
            free_frames(frame, frame_count);
            return 0;
        }
        if (owner != NULL) owner->mmap_start = addr + aligned_length;
    }

    for (uint64_t i = 0; i < aligned_length; i += PAGE_SIZE)
    {
        page_map_to(directory, addr + i, frame + i, flags | PTE_FRAME_ALLOCATED);
    }
    return addr;
}

uint64_t page_reserve_user_range(page_directory_t *directory, uint64_t length)
{
    return page_reserve_process_user_range(find_process_by_pagedir(directory), length);
}

uint64_t page_reserve_process_user_range(pcb_t owner, uint64_t length)
{
    // exec stages a private image before publishing it in pcb_group_queue.
    // An explicit owner keeps both the VMA and lazy-range checks on that image.
    if (owner == NULL || owner->pagedir == NULL || length == 0) return 0;
    page_directory_t *directory = owner->pagedir;

    uint64_t aligned_length = page_align_up(length);
    if (aligned_length == 0) return 0;

    MmOperationScope operation;
    uint64_t start = owner->mmap_start >= USER_MMAP_START ? owner->mmap_start : USER_MMAP_START;
    uint64_t addr = find_free_user_range(directory, start, aligned_length, owner);
    if (addr == 0 && start != USER_MMAP_START)
    {
        addr = find_free_user_range(directory, USER_MMAP_START, aligned_length, owner);
    }
    if (addr == 0) return 0;

    owner->mmap_start = addr + aligned_length;
    if (!lazy_infoalloc(owner, addr, aligned_length, PTE_USER | PTE_PRESENT | PTE_WRITEABLE | PTE_NO_EXECUTE, 0))
    {
        return 0;
    }
    return addr;
}

void page_map_range_to_random(page_directory_t *directory, uint64_t addr, uint64_t length, uint64_t flags)
{
    MmOperationScope operation((flags & PTE_USER) != 0);
    for (uint64_t i = 0; i < length; i += 0x1000)
    {
        uint64_t var = (uint64_t)addr + i;
        uint64_t frame = alloc_frames(1);
        if (frame == 0) continue;
        memset((void *)phys_to_virt(frame), 0, PAGE_SIZE);
        page_map_to(directory, var, frame, flags | PTE_FRAME_ALLOCATED);
    }
}

void page_map_range_to(page_directory_t *directory, uint64_t frame, uint64_t length, uint64_t flags)
{
    for (uint64_t i = 0; i < length; i += 0x1000)
    {
        uint64_t var = (uint64_t)phys_to_virt(frame + i);
        page_map_to(directory, var, frame + i, flags);
    }
}

void page_map_range(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t length, uint64_t flags)
{
    MmOperationScope operation((flags & PTE_USER) != 0);
    for (uint64_t i = 0; i < length; i += 0x1000)
    {
        uint64_t var = (uint64_t)addr + i;
        page_map_to(directory, var, frame + i, flags);
    }
}

uint64_t translate_address(page_directory_t *page_dir, uint64_t virtual_address)
{
    // 计算各级页表索引
    uint64_t pml4_index = (virtual_address >> 39) & ENTRY_MASK;
    uint64_t pdp_index  = (virtual_address >> 30) & ENTRY_MASK;
    uint64_t pd_index   = (virtual_address >> 21) & ENTRY_MASK;
    uint64_t pt_index   = (virtual_address >> 12) & ENTRY_MASK;

    // 获取PML4表
    page_table_t      *pml4_table = page_dir->table;
    page_table_entry_t pml4_entry = pml4_table->entries[pml4_index];

    // 检查PML4条目是否存在
    if (!(pml4_entry.value & PTE_PRESENT)) { return 0; }

    // 如果PML4条目指向的是1GB大页
    if (ARCH_PT_IS_LARGE(pml4_entry.value))
    {
        uint64_t base_addr = pml4_entry.value & ~((1UL << 30) - 1);
        return base_addr + (virtual_address & ((1UL << 30) - 1));
    }

    // 获取PDPT表
    page_table_t      *pdpt_table = (page_table_t *)phys_to_virt(pml4_entry.value & PTE_ADDR_MASK);
    page_table_entry_t pdpt_entry = pdpt_table->entries[pdp_index];

    // 检查PDPT条目是否存在
    if (!(pdpt_entry.value & PTE_PRESENT)) { return 0; }

    // 如果PDPT条目指向的是1GB大页
    if (ARCH_PT_IS_LARGE(pdpt_entry.value))
    {
        uint64_t base_addr = pdpt_entry.value & (PTE_ADDR_MASK & ~((1ULL << 30) - 1));
        return base_addr + (virtual_address & ((1UL << 30) - 1));
    }

    // 获取PD表
    page_table_t      *pd_table = (page_table_t *)phys_to_virt(pdpt_entry.value & PTE_ADDR_MASK);
    page_table_entry_t pd_entry = pd_table->entries[pd_index];

    // 检查PD条目是否存在
    if (!(pd_entry.value & PTE_PRESENT)) { return 0; }

    // 如果PD条目指向的是2MB大页
    if (ARCH_PT_IS_LARGE(pd_entry.value))
    {
        uint64_t base_addr = pd_entry.value & (PTE_ADDR_MASK & ~((1ULL << 21) - 1));
        return base_addr + (virtual_address & ((1UL << 21) - 1));
    }

    // 获取PT表
    page_table_t      *pt_table = (page_table_t *)phys_to_virt(pd_entry.value & PTE_ADDR_MASK);
    page_table_entry_t pt_entry = pt_table->entries[pt_index];

    // 检查PT条目是否存在
    if (!(pt_entry.value & PTE_PRESENT)) { return 0; }

    // 返回4KB页的物理地址
    return (pt_entry.value & PTE_ADDR_MASK) + (virtual_address & ~PAGE_MASK);
}

void switch_xsk_page_directory()
{
    page_directory_t *new_directory = clone_page_directory(&kernel_page_dir, true);
    kernel_page_dir.table           = new_directory->table;
    free(new_directory);
    switch_page_directory(&kernel_page_dir);
    double_fault_page = get_cr3();
    current_directory = &kernel_page_dir;
}

void page_setup()
{
    page_table_t *kernel_page_table = (page_table_t *)phys_to_virt(get_cr3());
    kernel_page_dir                 = (page_directory_t){.table = kernel_page_table};
    double_fault_page               = get_cr3();
    current_directory               = &kernel_page_dir;
}

EXPORT_SYMBOL(page_map_range);
EXPORT_SYMBOL(page_map_range_to);
EXPORT_SYMBOL(page_map_range_to_random);
