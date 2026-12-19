#include "apic/irq.h"
#include "cpu/fpu.h"
#include "cpu/fsgsbase.h"
#include "cpu/lock.h"
#include "../build_settings.h"
#include "dlinker.h"
#include "krlibc.h"
#include "lock_queue.h"
#include "proto.hpp"
#include "smp/smp.h"
#include "task/pcb.h"
#include <syscall/syscall.h>

extern lock_queue   *pcb_group_queue;
extern XSK_SMP_INFO *xsi;
extern bool          no_interrupt;
extern "C" void serial_runtime_panic() __attribute__((weak));
static volatile bool scheduler_boot_ready = false;
volatile uint64_t    system_cpu_total_ticks = 0;
volatile uint64_t    system_cpu_busy_ticks  = 0;
const uint64_t       TIME_SLICE = 4;
const uint64_t       MIN_SLICE  = 1;
static constexpr uint64_t EEVDF_TICK_NS        = 1000000ULL;
static constexpr uint64_t EEVDF_BASE_SLICE_NS  = TIME_SLICE * EEVDF_TICK_NS;
static constexpr uint64_t EEVDF_MIN_SLICE_NS   = MIN_SLICE * EEVDF_TICK_NS;
static constexpr uint64_t EEVDF_WAKEUP_CREDIT  = EEVDF_BASE_SLICE_NS;
static constexpr uint64_t EEVDF_SLEEPER_CREDIT = EEVDF_BASE_SLICE_NS * 2;
static volatile uint64_t scheduler_disabled_diag_count = 0;
#if CONFIG_KERNEL_DEBUG_SCHEDULER_FMANAGER_TIMER_LOG
static volatile uint64_t scheduler_fmanager_diag_count = 0;
#endif

static_assert(__builtin_offsetof(PROCESSOR_INFO, current_task) == 0x4c0,
              "PROCESSOR_INFO.current_task offset must match intr/handler.S");
static_assert(__builtin_offsetof(PROCESSOR_INFO, syscall_user_rsp) == 0x4e0,
              "PROCESSOR_INFO.syscall_user_rsp offset must match intr/handler.S");
static_assert(__builtin_offsetof(PROCESSOR_INFO, syscall_user_rax) == 0x4e8,
              "PROCESSOR_INFO.syscall_user_rax offset must match intr/handler.S");
static_assert(__builtin_offsetof(PROCESSOR_INFO, scheduler_disable_depth) == 0x4f0,
              "PROCESSOR_INFO.scheduler_disable_depth must follow syscall scratch fields");

/*
 * Queue removal alone does not prove that a TCB is unused: the timer may have
 * selected it but not published current_task yet. Likewise, after publication
 * the interrupt epilogue still uses the previous task's kernel stack until
 * iretq. Keep both references outside PROCESSOR_INFO's assembly ABI. Each entry
 * is protected by that CPU's scheduler_queue lock, including current_task
 * publication. CPU array indices are deliberately independent of ACPI IDs.
 */
struct SchedulerReferences
{
    tcb_t selected;
    tcb_t previous;
    // Keep this queue's placement clock across intervals with only idle runnable.
    uint64_t vruntime_floor;
};

static SchedulerReferences scheduler_references[MAX_CPU_NUM];

// Only this CPU's IRQ-masked timer path accesses its accounting anchor. Keep
// it outside PROCESSOR_INFO/TCB: their layouts are consumed by entry assembly.
// The pointer is compared with the pinned current task, never dereferenced
// after a switch or treated as an additional reclamation reference.
struct SchedulerRuntimeAccounting
{
    tcb_t task;
    uint64_t sampled_at;
    bool active;
};

static SchedulerRuntimeAccounting scheduler_runtime[MAX_CPU_NUM];

static SchedulerReferences *references_for_cpu(PROCESSOR_INFO *cpu)
{
    size_t count = get_cpu_num();
    if (count > MAX_CPU_NUM) count = MAX_CPU_NUM;
    for (size_t i = 0; i < count; i++)
    {
        if (get_cpu(i) == cpu) return &scheduler_references[i];
    }
    return NULL;
}

static SchedulerRuntimeAccounting *runtime_for_cpu(PROCESSOR_INFO *cpu)
{
    if (cpu == NULL) return NULL;
    SchedulerReferences *references = references_for_cpu(cpu);
    return references != NULL ? &scheduler_runtime[references - scheduler_references] : NULL;
}

static bool scheduler_referenced(tcb_t task, pcb_t process)
{
    size_t count = get_cpu_num();
    if (count > MAX_CPU_NUM) count = MAX_CPU_NUM;
    for (size_t i = 0; i < count; i++)
    {
        PROCESSOR_INFO *cpu = get_cpu(i);
        if (cpu == NULL) continue;
        lock_queue *queue = cpu->scheduler_queue;
        if (queue != NULL) spin_lock(&queue->lock);
        tcb_t references[] = {__atomic_load_n(&cpu->current_task, __ATOMIC_ACQUIRE),
                              scheduler_references[i].selected, scheduler_references[i].previous};
        bool found = false;
        for (tcb_t reference : references)
        {
            if (reference != NULL && (task != NULL ? reference == task : reference->parent_group == process))
                found = true;
        }
        if (queue != NULL) spin_unlock(&queue->lock);
        if (found) return true;
    }
    return false;
}

bool scheduler_task_referenced(tcb_t task)
{
    return task != NULL && scheduler_referenced(task, NULL);
}

bool scheduler_process_referenced(pcb_t process)
{
    return process != NULL && scheduler_referenced(NULL, process);
}

static void scheduler_interrupt_enter(PROCESSOR_INFO *cpu)
{
    if (cpu == NULL || cpu->scheduler_queue == NULL) return;
    SchedulerReferences *references = references_for_cpu(cpu);
    if (references == NULL) return;
    spin_lock(&cpu->scheduler_queue->lock);
    // A subsequent interrupt proves the previous iretq and stack handoff ran.
    references->previous = NULL;
    spin_unlock(&cpu->scheduler_queue->lock);
}

static void scheduler_publish_task(PROCESSOR_INFO *cpu, tcb_t previous, tcb_t next)
{
    SchedulerReferences *references = references_for_cpu(cpu);
    spin_lock(&cpu->scheduler_queue->lock);
    if (references != NULL)
    {
        if (previous != next) references->previous = previous;
        references->selected = NULL;
    }
    __atomic_store_n(&cpu->current_task, next, __ATOMIC_RELEASE);
    spin_unlock(&cpu->scheduler_queue->lock);
}

/*
 * Keep boot/fatal state separate from runtime preemption state. A shared
 * boolean let one CPU's critical section disable scheduling on every CPU, and
 * a stray enable from an unrelated path could then make it globally runnable.
 */
void scheduler_start()
{
    __atomic_store_n(&scheduler_boot_ready, true, __ATOMIC_RELEASE);
}

void scheduler_stop()
{
    __atomic_store_n(&scheduler_boot_ready, false, __ATOMIC_RELEASE);
    // The serial hook only publishes an atomic emergency flag. It must never
    // wait for a worker or acquire a lock, including before its first dispatch.
    if (serial_runtime_panic != nullptr) serial_runtime_panic();
}

bool scheduler_global_enabled()
{
    return __atomic_load_n(&scheduler_boot_ready, __ATOMIC_ACQUIRE);
}

bool scheduler_is_enabled()
{
    if (!__atomic_load_n(&scheduler_boot_ready, __ATOMIC_ACQUIRE)) return false;
    PROCESSOR_INFO *cpu = get_current_cpu();
    return cpu != NULL && __atomic_load_n(&cpu->scheduler_disable_depth, __ATOMIC_ACQUIRE) == 0;
}

uint64_t scheduler_disable_depth()
{
    PROCESSOR_INFO *cpu = get_current_cpu();
    if (cpu == NULL) return 0;
    return __atomic_load_n(&cpu->scheduler_disable_depth, __ATOMIC_ACQUIRE);
}

void scheduler_restore_depth(uint64_t depth)
{
    PROCESSOR_INFO *cpu = get_current_cpu();
    if (cpu == NULL) return;
    // Restore the caller's nesting level; never decrement an unknown outer
    // critical section with enable_scheduler().
    __atomic_store_n(&cpu->scheduler_disable_depth, depth, __ATOMIC_RELEASE);
}

void enable_scheduler()
{
    PROCESSOR_INFO *cpu = get_current_cpu();
    if (cpu == NULL) return;

    uint64_t depth = __atomic_load_n(&cpu->scheduler_disable_depth, __ATOMIC_RELAXED);
    while (depth != 0 &&
           !__atomic_compare_exchange_n(&cpu->scheduler_disable_depth, &depth, depth - 1, false, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED))
    {
    }
}

void disable_scheduler()
{
    PROCESSOR_INFO *cpu = get_current_cpu();
    if (cpu == NULL) return;
    // This is local to the current CPU; callers must still protect transitions
    // from interrupt re-entry when the critical section requires it.
    __atomic_fetch_add(&cpu->scheduler_disable_depth, 1ULL, __ATOMIC_ACQ_REL);
}

tcb_t get_current_task()
{
    PROCESSOR_INFO *cpu = get_current_cpu();
    return cpu != NULL ? cpu->current_task : NULL;
}
EXPORT_SYMBOL(get_current_task);

static registers_t *schedule_frame_fpu(registers_t *reg, fpu_context_t *entry_fpu, bool irq_wake);
extern "C" registers_t *timer_handle_fpu(registers_t *reg, fpu_context_t *entry_fpu);

extern "C" registers_t *scheduler_irq_handle_fpu(registers_t *reg, fpu_context_t *entry_fpu)
{
    if (reg->vector == 0 || reg->vector == SCHEDULER_YIELD_VECTOR) return timer_handle_fpu(reg, entry_fpu);
    if (reg->vector == SCHEDULER_RESCHEDULE_VECTOR || apic_handle_device_irq(reg->vector - 1))
        return schedule_frame_fpu(reg, entry_fpu, true);
    send_eoi();
    return reg;
}

__attribute__((naked)) void save_registers()
{
    __asm__ volatile(".intel_syntax noprefix\n\t"
                     "cli\n\t"
                     "push 0\n\t" // Error code
                     "push 0\n\t" // Timer entry.
                     ".globl scheduler_irq_entry\n\t"
                     "scheduler_irq_entry:\n\t"
                     "cld\n\t"
                     "push r15\n\t"
                     "push r14\n\t"
                     "push r13\n\t"
                     "push r12\n\t"
                     "push r11\n\t"
                     "push r10\n\t"
                     "push r9\n\t"
                     "push r8\n\t"
                     "push rdi\n\t"
                     "push rsi\n\t"
                     "push rbp\n\t"
                     "push rdx\n\t"
                     "push rcx\n\t"
                     "push rbx\n\t"
                     "push rax\n\t"
                     "mov rax, es\n\t"
                     "push rax\n\t"
                     "mov rax, ds\n\t"
                     "push rax\n\t"
                     // Preserve SIMD before any C scheduler code runs. Keep
                     // the original registers_t layout and align the call.
                     "mov r12, rsp\n\t"
                     "sub rsp, 832\n\t"
                     "and rsp, -64\n\t"
                     "mov rdi, rsp\n\t"
                     "call save_fpu_context\n\t"
                     "mov rdi, r12\n\t"
                     "mov rsi, rsp\n\t"
                     "call scheduler_irq_handle_fpu\n\t"
                     "mov r13, rax\n\t"
                     "mov rdi, rsp\n\t"
                     "call restore_fpu_context\n\t"
                     "mov rsp, r13\n\t"
                     "pop rax\n\t"
                     "mov ds, rax\n\t"
                     "pop rax\n\t"
                     "mov es, rax\n\t"
                     "pop rax\n\t"
                     "pop rbx\n\t"
                     "pop rcx\n\t"
                     "pop rdx\n\t"
                     "pop rbp\n\t"
                     "pop rsi\n\t"
                     "pop rdi\n\t"
                     "pop r8\n\t"
                     "pop r9\n\t"
                     "pop r10\n\t"
                     "pop r11\n\t"
                     "pop r12\n\t"
                     "pop r13\n\t"
                     "pop r14\n\t"
                     "pop r15\n\t"
                     "add rsp, 16\n\t" // 越过对齐
                     // Let iretq restore IF from the saved RFLAGS. Forcing sti here
                     // can re-enter interrupts before the full return frame is restored.
                     "iretq\n\t");
}

void change_proccess(registers_t *reg, tcb_t current_task0, tcb_t target)
{
    current_task0->fs_base = read_fsbase();
    if (current_task0->task_level == TASK_APPLICATION_LEVEL) current_task0->user_gs_base = read_gsbase();

    switch_page_directory(target->parent_group->pagedir);
    set_kernel_stack(target->kernel_stack);
    uint64_t cpu_base = (uint64_t)get_current_cpu();
    write_kgsbase(cpu_base);
    // A user task can be descheduled in user code, an IRQ, or a syscall.
    // handler.S swaps GS only in the non-preemptible assembly stubs.
    write_gsbase(target->task_level == TASK_APPLICATION_LEVEL ? target->user_gs_base : cpu_base);

    if ((target->context0.cs & 0x3) == 0x3) {
        __asm__ __volatile__("movq %0, %%fs\n\t" ::"r"(target->fs));
    } else {
        uint64_t fs_selector = target->fs;
        if (target->task_level != TASK_APPLICATION_LEVEL && fs_selector == 0)
        {
            fs_selector = 0x10;
        }
        __asm__ __volatile__("movq %0, %%fs\n\t" ::"r"(fs_selector));
    }
    write_fsbase(target->fs_base);

    current_task0->context0.r15    = reg->r15;
    current_task0->context0.r14    = reg->r14;
    current_task0->context0.r13    = reg->r13;
    current_task0->context0.r12    = reg->r12;
    current_task0->context0.r11    = reg->r11;
    current_task0->context0.r10    = reg->r10;
    current_task0->context0.r9     = reg->r9;
    current_task0->context0.r8     = reg->r8;
    current_task0->context0.rax    = reg->rax;
    current_task0->context0.rbx    = reg->rbx;
    current_task0->context0.rcx    = reg->rcx;
    current_task0->context0.rdx    = reg->rdx;
    current_task0->context0.rdi    = reg->rdi;
    current_task0->context0.rsi    = reg->rsi;
    current_task0->context0.rbp    = reg->rbp;
    current_task0->context0.rflags = reg->rflags;
    current_task0->context0.rip    = reg->rip;
    current_task0->context0.rsp    = reg->rsp;
    current_task0->context0.ss     = reg->ss;
    current_task0->context0.es     = reg->es;
    current_task0->context0.cs     = reg->cs;
    current_task0->context0.ds     = reg->ds;

    reg->r15    = target->context0.r15;
    reg->r14    = target->context0.r14;
    reg->r13    = target->context0.r13;
    reg->r12    = target->context0.r12;
    reg->r11    = target->context0.r11;
    reg->r10    = target->context0.r10;
    reg->r9     = target->context0.r9;
    reg->r8     = target->context0.r8;
    reg->rax    = target->context0.rax;
    reg->rbx    = target->context0.rbx;
    reg->rcx    = target->context0.rcx;
    reg->rdx    = target->context0.rdx;
    reg->rdi    = target->context0.rdi;
    reg->rsi    = target->context0.rsi;
    reg->rbp    = target->context0.rbp;
    reg->rflags = target->context0.rflags;
    reg->rip    = target->context0.rip;
    reg->rsp    = target->context0.rsp;
    reg->ss     = target->context0.ss;
    reg->es     = target->context0.es;
    reg->ds     = target->context0.ds;
    reg->cs     = target->context0.cs;
}

spin_t scheduler_lock = SPIN_INIT;

static inline bool is_task_schedulable(tcb_t task, tcb_t current)
{
    if (task == NULL) return false;
    if (task == current) return false;
    if (task->status != RUNNING && task->status != START && task->status != CREATE) return false;
    if (task->task_level == TASK_IDLE_LEVEL) return false;
    if (task->parent_group == NULL) return false;
    if (task->parent_group->status == DEATH || task->parent_group->status == FUTEX ||
        task->parent_group->status == OUT || task->parent_group->status == WAIT ||
        task->parent_group->status == ZOMBIE) {
        return false;
    }
    return true;
}

static inline bool is_current_task_runnable(tcb_t task)
{
    if (task == NULL) return false;
    if (task->status != RUNNING && task->status != START && task->status != CREATE) return false;
    if (task->parent_group == NULL) return false;
    if (task->parent_group->status == DEATH || task->parent_group->status == FUTEX ||
        task->parent_group->status == OUT || task->parent_group->status == WAIT ||
        task->parent_group->status == ZOMBIE) {
        return false;
    }
    return true;
}

static inline uint64_t task_sched_slice(tcb_t task)
{
    if (task == NULL || task->eevdf_slice < EEVDF_MIN_SLICE_NS) return EEVDF_BASE_SLICE_NS;
    return task->eevdf_slice;
}

static inline uint64_t deadline_after_runtime(uint64_t vruntime, uint64_t slice)
{
    return vruntime > ~0ULL - slice ? ~0ULL : vruntime + slice;
}

static inline void apply_eevdf_wakeup_credit(tcb_t task, uint64_t base_vruntime)
{
    if (task == NULL || task->task_level == TASK_IDLE_LEVEL) return;

    uint64_t credit = task_sched_slice(task);
    if (credit < EEVDF_WAKEUP_CREDIT) credit = EEVDF_WAKEUP_CREDIT;
    if (credit > EEVDF_SLEEPER_CREDIT) credit = EEVDF_SLEEPER_CREDIT;

    uint64_t placed_vruntime = base_vruntime > credit ? base_vruntime - credit : 0;
    // Bound the lag carried by a stale sleeper. Waking must never rewind CPU
    // time already consumed, including a short burst that ended before a tick.
    if (task->eevdf_vruntime < placed_vruntime) {
        task->eevdf_vruntime = placed_vruntime;
    }
    task->eevdf_deadline = deadline_after_runtime(task->eevdf_vruntime, task_sched_slice(task));
}

static inline bool wake_sleeping_task(tcb_t task, uint64_t now, uint64_t base_vruntime)
{
    // Both callers already own this task's CPU queue lock. A remote kill
    // does not need that lock, so expiry must still preserve terminal state.
    if (task == NULL) return false;
    if (__atomic_load_n(&task->status, __ATOMIC_ACQUIRE) == WAIT &&
        (__atomic_load_n(&task->kernel_exit_pending, __ATOMIC_ACQUIRE) ||
         (task->wakeup_time != 0 && now >= task->wakeup_time))) {
        // A protected owner may be in an indefinite futex/descriptor wait.
        // Give it CPU time to observe cancellation and unwind its operation
        // pin. The WAIT CAS below still preserves a concurrent terminal state.
        task->wakeup_time = 0;
        apply_eevdf_wakeup_credit(task, base_vruntime);
        TaskStatus waiting = WAIT;
        return __atomic_compare_exchange_n(&task->status, &waiting, START, false, __ATOMIC_RELEASE,
                                             __ATOMIC_RELAXED);
    }
    return false;
}

static inline uint64_t vruntime_delta(uint64_t runtime_ns)
{
    // Every current task class has the same weight. Avoid overflowing a
    // multiply followed by division by that same weight.
    return runtime_ns;
}

static inline bool deadline_before(tcb_t left, tcb_t right)
{
    if (right == NULL) return true;
    if (left == NULL) return false;
    if (left->eevdf_deadline != right->eevdf_deadline) return left->eevdf_deadline < right->eevdf_deadline;
    return left->eevdf_vruntime < right->eevdf_vruntime;
}

static void add_cpu_runtime(uint64_t *counter, uint64_t elapsed)
{
    uint64_t previous = __atomic_load_n(counter, __ATOMIC_RELAXED);
    uint64_t next;
    do
    {
        next = previous > ~0ULL - elapsed ? ~0ULL : previous + elapsed;
    } while (!__atomic_compare_exchange_n(counter, &previous, next, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

static void charge_current_eevdf_runtime(tcb_t current, uint64_t runtime_ns)
{
    if (current == NULL || current->task_level == TASK_IDLE_LEVEL) return;
    if (runtime_ns == 0) return;

    // Vruntime includes wake placement, so it cannot serve as a CPU clock.
    // The process total survives thread retirement; different CPUs add atomically.
    add_cpu_runtime(&current->cpu_runtime_ns, runtime_ns);
    if (current->parent_group != NULL) add_cpu_runtime(&current->parent_group->cpu_runtime_ns, runtime_ns);
    uint64_t delta = vruntime_delta(runtime_ns);
    current->eevdf_vruntime = current->eevdf_vruntime > ~0ULL - delta ? ~0ULL : current->eevdf_vruntime + delta;
    uint64_t slice = task_sched_slice(current);
    current->eevdf_deadline = deadline_after_runtime(current->eevdf_vruntime, slice);
}

static void account_current_eevdf_runtime(PROCESSOR_INFO *cpu, tcb_t current, uint64_t now)
{
    SchedulerRuntimeAccounting *accounting = runtime_for_cpu(cpu);
    if (accounting == NULL || cpu->scheduler_queue == NULL) return;
    if (!accounting->active || accounting->task != current)
    {
        accounting->task = current;
        accounting->sampled_at = now;
        accounting->active = true;
        return;
    }
    // Samples are taken before acquiring the queue lock. A clock anomaly or
    // older sample must not move the anchor backward and double-bill an interval.
    if (now <= accounting->sampled_at) return;
    uint64_t elapsed = now - accounting->sampled_at;
    accounting->sampled_at = now;
    spin_lock(&cpu->scheduler_queue->lock);
    // A blocker publishes WAIT before int32, but still executes until this
    // handoff. Charge that burst too. The queue lock serializes remote wake's
    // placement against this update; status/CAS and terminal state are untouched.
    charge_current_eevdf_runtime(current, elapsed);
    spin_unlock(&cpu->scheduler_queue->lock);
}

// Scheduler queues live for the lifetime of the CPU. Their only inserts use
// queue_enqueue_ref/preallocated (append and increment next_index without
// wrapping), and queue_remove_data decreases size. Together these counters
// detect even a remove followed by an insert at the same queue length.
// This does not hold for general lock_queue users that can reuse indices.
static constexpr size_t SCHEDULER_INDEX_CAPACITY = 128;
struct SchedulerQueueIndex
{
    lock_queue *owner;
    size_t size;
    size_t next_index;
    tcb_t members[SCHEDULER_INDEX_CAPACITY];
};

static SchedulerQueueIndex scheduler_indices[MAX_CPU_NUM];

// Cached addresses do not pin tasks. Check membership under the owning
// queue lock before reading any of them, and keep it held through both scans.
static const tcb_t *queue_members_locked(lock_queue *queue, SchedulerReferences *references)
{
    SchedulerQueueIndex &index = scheduler_indices[references - scheduler_references];
    if (index.owner == queue && index.size == queue->size && index.next_index == queue->next_index)
        return index.members;

    index.owner = NULL;
    if (queue->size > SCHEDULER_INDEX_CAPACITY) return NULL;
    size_t count = 0;
    for (lock_node *node = queue->head; node != NULL; node = node->next)
    {
        if (count == queue->size) return NULL;
        index.members[count++] = (tcb_t)node->data;
    }
    if (count != queue->size) return NULL;
    index.size       = count;
    index.next_index = queue->next_index;
    index.owner      = queue;
    return index.members;
}

template <typename Visit>
static inline void visit_queue_locked(lock_queue *queue, const tcb_t *members, Visit visit)
{
    if (members != NULL)
    {
        for (size_t i = 0; i < queue->size; ++i) visit(members[i]);
        return;
    }
    for (lock_node *node = queue->head; node != NULL; node = node->next) visit((tcb_t)node->data);
}

static uint64_t queue_average_vruntime(lock_queue *queue, tcb_t current, uint64_t now, tcb_t *fallback, tcb_t *idle,
                                       uint64_t &floor, const tcb_t *members = NULL)
{
    uint64_t sum = 0;
    uint64_t count = 0;
    uint64_t minimum = ~0ULL;
    uint64_t wake_base = floor;
    if (current != NULL && current->task_level != TASK_IDLE_LEVEL && current->eevdf_vruntime > wake_base)
        wake_base = current->eevdf_vruntime;
    if (fallback != NULL) *fallback = NULL;
    if (idle != NULL) *idle = NULL;

    visit_queue_locked(queue, members, [&](tcb_t candidate) {
        wake_sleeping_task(candidate, now, wake_base);
        if (candidate != current && candidate != NULL && candidate->task_level == TASK_IDLE_LEVEL && idle != NULL &&
            is_current_task_runnable(candidate)) {
            *idle = candidate;
        }
        if (candidate == current)
        {
            if (!is_current_task_runnable(candidate) || candidate->task_level == TASK_IDLE_LEVEL) return;
        }
        else
        {
            if (!is_task_schedulable(candidate, current)) return;
            if (fallback != NULL && deadline_before(candidate, *fallback)) *fallback = candidate;
        }
        sum += candidate->eevdf_vruntime;
        count++;
        if (candidate->eevdf_vruntime < minimum) minimum = candidate->eevdf_vruntime;
    });

    // The last task may already have published WAIT. Preserve its progress
    // when switching to idle. A sleeper's credit must never move the queue's
    // placement clock backwards or compound across successive enqueues.
    if (count == 0) minimum = wake_base;
    if (minimum > floor) floor = minimum;
    if (count == 0) return floor;
    const uint64_t average = sum / count;
    return current == NULL && average < floor ? floor : average;
}

static void init_task_eevdf_entity(tcb_t task, uint64_t base_vruntime, uint64_t now)
{
    if (task == NULL) return;
    uint64_t slice = task_sched_slice(task);
    task->eevdf_slice = slice;
    task->eevdf_vruntime = base_vruntime > EEVDF_WAKEUP_CREDIT ? base_vruntime - EEVDF_WAKEUP_CREDIT : 0;
    task->eevdf_deadline = deadline_after_runtime(task->eevdf_vruntime, slice);
    task->eevdf_last_start = now;
}

void scheduler_init_task(tcb_t task)
{
    init_task_eevdf_entity(task, 0, nanoTime());
}

static void mark_task_dispatched(tcb_t task, uint64_t now)
{
    if (task == NULL) return;
    if (task->eevdf_slice < EEVDF_MIN_SLICE_NS) {
        task->eevdf_slice = EEVDF_BASE_SLICE_NS;
    }
    if (task->eevdf_deadline == 0) {
        task->eevdf_deadline = deadline_after_runtime(task->eevdf_vruntime, task_sched_slice(task));
    }
    task->eevdf_last_start = now;
}

static void begin_eevdf_runtime(PROCESSOR_INFO *cpu, tcb_t task, uint64_t now)
{
    SchedulerRuntimeAccounting *accounting = runtime_for_cpu(cpu);
    if (accounting == NULL || cpu->scheduler_queue == NULL) return;
    if (accounting->active && now < accounting->sampled_at) now = accounting->sampled_at;
    accounting->task = task;
    accounting->sampled_at = now;
    accounting->active = true;
    spin_lock(&cpu->scheduler_queue->lock);
    mark_task_dispatched(task, now);
    spin_unlock(&cpu->scheduler_queue->lock);
}

static tcb_t select_next_task_safe_at(PROCESSOR_INFO *cpu, uint64_t now)
{
    if (cpu == NULL) return NULL;
    lock_queue *queue = cpu->scheduler_queue;
    if (queue == NULL) return NULL;
    SchedulerReferences *references = references_for_cpu(cpu);
    if (references == NULL) return NULL;

    spin_lock(&queue->lock);

    if (queue->size == 0 || queue->head == NULL)
    {
        references->selected = NULL;
        spin_unlock(&queue->lock);
        return NULL;
    }
    
    tcb_t current = __atomic_load_n(&cpu->current_task, __ATOMIC_ACQUIRE);
    wake_sleeping_task(current, now, references->vruntime_floor);

    tcb_t fallback = NULL;
    tcb_t idle = NULL;
    const tcb_t *members = queue_members_locked(queue, references);
    const uint64_t avg_vruntime =
        queue_average_vruntime(queue, current, now, &fallback, &idle, references->vruntime_floor, members);
    tcb_t best = NULL;

    if (fallback != NULL && fallback->eevdf_vruntime <= avg_vruntime) {
        best = fallback;
    }

    if (best == NULL && fallback != NULL) {
        visit_queue_locked(queue, members, [&](tcb_t candidate) {
            if (is_task_schedulable(candidate, current) && candidate->eevdf_vruntime <= avg_vruntime &&
                deadline_before(candidate, best)) {
                best = candidate;
            }
        });
    }

    if (best == NULL) best = fallback;

    tcb_t result = best != NULL ? best : (is_current_task_runnable(current) ? current : idle);
    references->selected = result;
    spin_unlock(&queue->lock);
    return result;
}

tcb_t select_next_task_safe()
{
    PROCESSOR_INFO *cpu = get_current_cpu();
    // Read the clock before taking a scheduler queue's IRQ-saving spin lock.
    uint64_t now = nanoTime();
    return select_next_task_safe_at(cpu, now);
}

tcb_t select_next_task()
{
    tcb_t next = select_next_task_safe();
    
    // 如果没有找到合适的任务，返回当前任务（如果可运行）
    if (next == NULL) {
        tcb_t current = get_current_task();
        if (current && (current->status == RUNNING || current->status == START)) {
            return current;
        }
        return NULL;
    }
    
    return next;
}

extern pcb_t kernel_group;
static void schedule_tasks(registers_t *reg, bool irq_wake)
{
    PROCESSOR_INFO *cpu = get_current_cpu();
    scheduler_interrupt_enter(cpu);
    const bool boot_ready = __atomic_load_n(&scheduler_boot_ready, __ATOMIC_ACQUIRE);
    const uint64_t disable_depth =
        cpu != NULL ? __atomic_load_n(&cpu->scheduler_disable_depth, __ATOMIC_ACQUIRE) : 0;
    if (!boot_ready || cpu == NULL || disable_depth != 0) {
        if (!boot_ready)
        {
            SchedulerRuntimeAccounting *accounting = runtime_for_cpu(cpu);
            if (accounting != NULL) accounting->active = false;
        }
        /*
         * A task may be enqueued while the local CPU is inside a nested
         * critical section. Keep this diagnostic rate limited: it is only
         * intended to distinguish a timer that stopped arriving from a timer
         * that is deliberately declining to schedule.
         */
        if (boot_ready && cpu != NULL && disable_depth != 0)
        {
            uint64_t sample = __atomic_fetch_add(&scheduler_disabled_diag_count, 1ULL, __ATOMIC_RELAXED);
            if ((sample & 0x3ffULL) == 0)
            {
                write_serial_fmt("[sched-debug] timer blocked cpu=%llu lapic=%llu depth=%llu current=%s tid=%llu\n",
                                 (unsigned long long)cpu->processor_id,
                                 (unsigned long long)cpu->lapic_id,
                                 (unsigned long long)disable_depth,
                                 cpu->current_task != NULL ? cpu->current_task->name : "(none)",
                                 cpu->current_task != NULL ? (unsigned long long)cpu->current_task->tid : 0ULL);
            }
        }
        return;
    }

    tcb_t current = cpu->current_task;
    if (current == NULL) {
        return;
    }

    uint64_t now = nanoTime();
    account_current_eevdf_runtime(cpu, current, now);
    const bool running = current->status == RUNNING && current->task_level != TASK_IDLE_LEVEL;
    if (!irq_wake) {
        __atomic_fetch_add(&system_cpu_total_ticks, 1ULL, __ATOMIC_RELAXED);
        if (likely(running)) {
            __atomic_fetch_add(&system_cpu_busy_ticks, 1ULL, __ATOMIC_RELAXED);
            __atomic_fetch_add(&current->runtime_ticks, 1ULL, __ATOMIC_RELAXED);
            cpu->scheduler_ticks++;
            // EEVDF slices use elapsed time. Keep the tick ceiling for a
            // stalled clock and explicit scheduler_yield() requests.
            const uint64_t dispatched = current->eevdf_last_start;
            const bool slice_expired = now >= dispatched && now - dispatched >= task_sched_slice(current);
            if (cpu->scheduler_ticks < TIME_SLICE && !slice_expired) {
                return;
            }
        }
    }
    if (!running) {
        cpu->scheduler_ticks = 0;
    }

    // A device IRQ can make a waiter runnable before the next timer tick.
    // Reconsider eligibility once using the same run queue and EEVDF policy.
    tcb_t best = select_next_task_safe_at(cpu, now);
    if (best == NULL && is_current_task_runnable(current)) best = current;
#if CONFIG_KERNEL_DEBUG_SCHEDULER_FMANAGER_TIMER_LOG
    if ((current != NULL && strcmp(current->name, "fmanager") == 0) ||
        (best != NULL && strcmp(best->name, "fmanager") == 0))
    {
        uint64_t sample = __atomic_fetch_add(&scheduler_fmanager_diag_count, 1ULL, __ATOMIC_RELAXED);
        if ((sample & 0x3fULL) == 0)
        {
            size_t queue_size = 0;
            if (cpu->scheduler_queue != NULL)
            {
                spin_lock(&cpu->scheduler_queue->lock);
                queue_size = cpu->scheduler_queue->size;
                spin_unlock(&cpu->scheduler_queue->lock);
            }
            write_serial_fmt("[sched-debug] fmanager timer cpu=%llu depth=%llu queue=%llu current=%s/%llu/%u "
                             "best=%s/%llu/%u\n",
                             (unsigned long long)cpu->processor_id,
                             (unsigned long long)disable_depth,
                             (unsigned long long)queue_size,
                             current != NULL ? current->name : "(none)",
                             current != NULL ? (unsigned long long)current->tid : 0ULL,
                             current != NULL ? (unsigned)current->status : 0U,
                             best != NULL ? best->name : "(none)",
                             best != NULL ? (unsigned long long)best->tid : 0ULL,
                             best != NULL ? (unsigned)best->status : 0U);
        }
    }
#endif
    if (best == NULL || best == current) {
        if (cpu->scheduler_queue != NULL) scheduler_publish_task(cpu, current, current);
        if (!irq_wake) cpu->scheduler_ticks = 0;
        return;
    }

    if (!is_current_task_runnable(best))
    {
        scheduler_publish_task(cpu, current, current);
        if (!irq_wake) cpu->scheduler_ticks = 0;
        return;
    }

    // 记录当前线程运行时最新的 FSBASE，避免调度后丢失用户态 TLS 环境。
    current->fs_base = read_fsbase();

    // Process collection reparents children under the process/child-list
    // locks. The timer must not dereference an unpinned parent PCB or change
    // parent_task independently of those lists.

    // 正式切换
    if (cpu->current_task != best) {
        // 更新任务状态
        TaskStatus old_status = RUNNING;
        __atomic_compare_exchange_n(&current->status, &old_status, START, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        old_status = START;
        if (!__atomic_compare_exchange_n(&best->status, &old_status, RUNNING, false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE))
        {
            old_status = CREATE;
            __atomic_compare_exchange_n(&best->status, &old_status, RUNNING, false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE);
        }
        
        // 只有上下文有效的任务才切换
        if (best->context0.rip != 0) {
            cpu->scheduler_ticks = 0;
            change_proccess(reg, current, best);
            // Charge selection/context-switch work to the old stack owner
            // before starting the next task's interval. Neither clock read is
            // inside a queue lock, and the next dispatch excludes sleeping time.
            uint64_t handoff = nanoTime();
            account_current_eevdf_runtime(cpu, current, handoff);
            scheduler_publish_task(cpu, current, best);
            begin_eevdf_runtime(cpu, best, handoff);
        } else {
            // 如果上下文无效，不切换并恢复状态
            old_status = START;
            __atomic_compare_exchange_n(&current->status, &old_status, RUNNING, false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE);
            cpu->scheduler_ticks = 0;
            scheduler_publish_task(cpu, current, current);
        }
    }
}

static registers_t *schedule_interrupt(registers_t *reg, bool irq_wake)
{
    // A software INT has no in-service LAPIC entry. Capture its origin before
    // replacing the return frame, then acknowledge each real IRQ exactly once.
    const bool hardware_irq = reg->vector != SCHEDULER_YIELD_VECTOR;
    schedule_tasks(reg, irq_wake);
    if (hardware_irq) send_eoi();
    return reg;
}

extern "C" registers_t *timer_handle(registers_t *reg)
{
    return schedule_interrupt(reg, false);
}

static registers_t *schedule_frame_fpu(registers_t *reg, fpu_context_t *entry_fpu, bool irq_wake)
{
    // The assembly entry captured these registers before any C code could
    // change them. The current/selected/previous scheduler references pin both
    // tasks until the interrupt epilogue has finished using the old stack.
    PROCESSOR_INFO *cpu = get_current_cpu();
    tcb_t entry_task = cpu != NULL ? __atomic_load_n(&cpu->current_task, __ATOMIC_ACQUIRE) : NULL;
    if (entry_task != NULL) memcpy(&entry_task->fpu_context, entry_fpu, sizeof(*entry_fpu));

    registers_t *result = irq_wake ? schedule_interrupt(reg, true) : timer_handle(reg);

    tcb_t selected_task = cpu != NULL ? __atomic_load_n(&cpu->current_task, __ATOMIC_ACQUIRE) : NULL;
    // A declined switch must restore the exact entry image, including during
    // boot or a nested scheduler-disabled section, rather than a stale TCB.
    if (selected_task != NULL && selected_task != entry_task)
        memcpy(entry_fpu, &selected_task->fpu_context, sizeof(*entry_fpu));
    // Deliver only while still on the interrupted task's own kernel stack and
    // address space. A cross-task handoff still uses the previous stack until
    // IRET; defer that selected task's signal to its next hardware tick.
    // The timer path has acknowledged the IRQ and released every queue lock.
    if (!irq_wake && selected_task != NULL && selected_task == entry_task && scheduler_is_enabled())
        signal_deliver_interrupt(result, entry_fpu);
    // Restore in assembly after all C code, not in change_proccess: later C
    // helpers may use SSE and would otherwise corrupt the selected context.
    return result;
}

extern "C" registers_t *timer_handle_fpu(registers_t *reg, fpu_context_t *entry_fpu)
{
    // Scan on the BSP only, outside run-queue locks, even if all users sleep.
    if (scheduler_is_enabled() && get_current_cpu() == get_cpu(0)) syscall_alarm_tick();
    return schedule_frame_fpu(reg, entry_fpu, false);
}

void scheduler_yield()
{
    if (!scheduler_is_enabled()) return;
    PROCESSOR_INFO *cpu = get_current_cpu();
    if (cpu == NULL) return;
    cpu->scheduler_ticks = TIME_SLICE;
    __asm__ volatile("int %0" : : "i"(SCHEDULER_YIELD_VECTOR) : "memory");
}
EXPORT_SYMBOL(scheduler_yield);

uint64_t scheduler_cpu_time_ns(bool process)
{
    // The timer owns this CPU's accounting anchor. Mask local IRQs while
    // sampling it, without disabling the global scheduler or changing depths.
    uint64_t flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    PROCESSOR_INFO *cpu = get_current_cpu();
    tcb_t current = cpu != NULL ? cpu->current_task : NULL;
    uint64_t value = 0;
    if (current != NULL)
    {
        uint64_t now = nanoTime(); // Read the clock before acquiring a queue lock.
        account_current_eevdf_runtime(cpu, current, now);
        value = process && current->parent_group != NULL ?
                    __atomic_load_n(&current->parent_group->cpu_runtime_ns, __ATOMIC_RELAXED) :
                    __atomic_load_n(&current->cpu_runtime_ns, __ATOMIC_RELAXED);
    }
    if (flags & 0x200) asm volatile("sti" : : : "memory");
    return value;
}

void scheduler_sleep_ns(uint64_t nano)
{
    if (!scheduler_is_enabled() || nano == 0) {
        scheduler_yield();
        return;
    }

    tcb_t current = get_current_task();
    if (current == NULL || current->task_level == TASK_IDLE_LEVEL) {
        scheduler_yield();
        return;
    }

    uint64_t now = nanoTime();
    uint64_t wakeup_time = now + nano;
    if (wakeup_time < now) wakeup_time = (uint64_t)-1;

    PROCESSOR_INFO *cpu = get_current_cpu();
    lock_queue *queue = cpu != NULL ? cpu->scheduler_queue : NULL;
    if (queue == NULL) {
        scheduler_yield();
        return;
    }

    // Serialize deadline/state publication with expiry and remote wakeup.
    // Otherwise an IRQ that observed an older WAIT can clear this new
    // deadline before the current thread publishes its next WAIT state.
    spin_lock(&queue->lock);
    TaskStatus expected = __atomic_load_n(&current->status, __ATOMIC_ACQUIRE);
    bool sleeping = false;
    if (expected == RUNNING || expected == START) {
        current->wakeup_time = wakeup_time;
        sleeping = __atomic_compare_exchange_n(&current->status, &expected, WAIT, false, __ATOMIC_RELEASE,
                                                __ATOMIC_RELAXED);
    }
    spin_unlock(&queue->lock);
    if (!sleeping) {
        scheduler_yield();
        return;
    }
    do {
        scheduler_yield();
    } while (__atomic_load_n(&current->status, __ATOMIC_ACQUIRE) == WAIT);

    expected = START;
    __atomic_compare_exchange_n(&current->status, &expected, RUNNING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
EXPORT_SYMBOL(scheduler_sleep_ns);

void scheduler_wait_event(const uint32_t *event, uint64_t nano)
{
    if (!scheduler_is_enabled() || !event || !nano) return;
    tcb_t current = get_current_task();
    PROCESSOR_INFO *cpu = get_current_cpu();
    lock_queue *queue = cpu ? cpu->scheduler_queue : NULL;
    if (!current || !queue || current->task_level == TASK_IDLE_LEVEL) return;
    uint64_t now = nanoTime();
    uint64_t deadline = nano > ~0ULL - now ? ~0ULL : now + nano;
    // Wakers store the event before acquiring this same run-queue lock. A
    // wake either observes WAIT or makes this check decline publication.
    spin_lock(&queue->lock);
    TaskStatus expected = __atomic_load_n(&current->status, __ATOMIC_ACQUIRE);
    bool sleeping = false;
    if (!__atomic_load_n(event, __ATOMIC_ACQUIRE) && !signals_pending_quick(current) &&
        (expected == RUNNING || expected == START))
    {
        current->wakeup_time = deadline;
        sleeping = __atomic_compare_exchange_n(&current->status, &expected, WAIT, false,
                                               __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    spin_unlock(&queue->lock);
    if (!sleeping) return;
    do { scheduler_yield(); } while (__atomic_load_n(&current->status, __ATOMIC_ACQUIRE) == WAIT);
    expected = START;
    __atomic_compare_exchange_n(&current->status, &expected, RUNNING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static uint64_t wakeup_base_vruntime_locked(PROCESSOR_INFO *cpu, uint64_t floor)
{
    // Each run queue has its own vruntime origin. A remote interrupt must not
    // place a sleeper against the calling CPU's unrelated current task.
    tcb_t current = __atomic_load_n(&cpu->current_task, __ATOMIC_ACQUIRE);
    if (current != NULL && current->task_level != TASK_IDLE_LEVEL && is_current_task_runnable(current))
        return current->eevdf_vruntime > floor ? current->eevdf_vruntime : floor;
    uint64_t minimum = ~0ULL;
    for (lock_node *node = cpu->scheduler_queue->head; node != NULL; node = node->next)
    {
        tcb_t candidate = (tcb_t)node->data;
        if (candidate != NULL && candidate->task_level != TASK_IDLE_LEVEL && is_current_task_runnable(candidate) &&
            candidate->eevdf_vruntime < minimum)
            minimum = candidate->eevdf_vruntime;
    }
    return minimum == ~0ULL || minimum < floor ? floor : minimum;
}

int scheduler_wake_task_cpu(tcb_t task)
{
    if (task == NULL) return -1;
    // A waiter can hold its queue lock after reading an unset notification,
    // but before publishing WAIT. Even a currently runnable target requires
    // this lock: an early status check would let that notification be lost.
    // Live published tasks do not migrate. cpu_id is their queue-array index;
    // remove_task's fallback correction happens only after terminal state.
    const size_t cpu_index = task->cpu_id;
    if (cpu_index >= get_cpu_num() || cpu_index >= MAX_CPU_NUM) return -1;
    PROCESSOR_INFO *cpu = get_cpu(cpu_index);
    lock_queue *queue = cpu != NULL ? cpu->scheduler_queue : NULL;
    if (queue == NULL) return -1;

    int wake_cpu = -1;
    spin_lock(&queue->lock);
    // The initial fast check may refer to an earlier sleep. Recheck while
    // owning the same queue lock used to publish a new deadline and WAIT.
    if (__atomic_load_n(&task->status, __ATOMIC_ACQUIRE) == WAIT) {
        task->wakeup_time = 0;
        apply_eevdf_wakeup_credit(task, wakeup_base_vruntime_locked(cpu, scheduler_references[cpu_index].vruntime_floor));
        // A concurrent kill must remain terminal even during preparation.
        TaskStatus waiting = WAIT;
        if (__atomic_compare_exchange_n(&task->status, &waiting, START, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            wake_cpu = static_cast<int>(cpu_index);
    }
    spin_unlock(&queue->lock);
    return wake_cpu;
}

void scheduler_wake_task(tcb_t task)
{
    scheduler_wake_task_cpu(task);
}
EXPORT_SYMBOL(scheduler_wake_task);

void scheduler_request_reschedule(unsigned cpu_index)
{
    PROCESSOR_INFO *target = get_cpu(cpu_index);
    if (target && target != get_current_cpu()) lapic_send_reschedule(target->lapic_id);
}

void debug_sched_queue(lock_queue *q)
{
    if (q == NULL) return;
    spin_lock(&q->lock);
    lock_node *current = q->head;
    write_serial_fmt("Process %d Scheduler Queue: ", get_current_cpu()->lapic_id);
    while (current != NULL)
    {
        write_serial_fmt("-> %s", ((tcb_t)current->data)->name);
        current = current->next;
    }
    write_serial_string("\n");
    spin_unlock(&q->lock);
}

static size_t scheduler_queue_size(lock_queue *queue)
{
    if (queue == NULL) return 0;
    spin_lock(&queue->lock);
    size_t size = queue->size;
    spin_unlock(&queue->lock);
    return size;
}

static size_t scheduler_cpu_index(PROCESSOR_INFO *cpu)
{
    if (cpu == NULL || xsi == NULL) return (size_t)-1;

    size_t cpu_count = get_cpu_num();
    if (cpu_count > MAX_CPU_NUM) cpu_count = MAX_CPU_NUM;
    for (size_t i = 0; i < cpu_count; i++)
    {
        if (&xsi->pcr_inf[i] == cpu) return i;
    }
    return (size_t)-1;
}

static size_t add_task_impl(tcb_t new_task, lock_node *prepared, bool prefer_ap = false)
{
    if (new_task == NULL) return -1;
	    
    spin_lock(&scheduler_lock);
    
    // 确保任务有基本设置
    if (new_task->status == CREATE) {
        new_task->status = START;
    }
    
    /*
     * Keep a newly-created task on the creator's CPU when possible, then
     * balance all task classes by queue length.  Applications used to be
     * forced onto pcr_inf[0], which silently breaks when the BSP is not the
     * first MADT entry and overloads one queue even though every CPU has a
     * timer.  cpu_id is an array index, so derive it from the actual
     * PROCESSOR_INFO pointer rather than from processor_id/LAPIC ID.
     */
    PROCESSOR_INFO *min_cpu = get_current_cpu();
    size_t min_cpu_index = scheduler_cpu_index(min_cpu);
    if (min_cpu == NULL || min_cpu->scheduler_queue == NULL || min_cpu_index == (size_t)-1)
    {
        min_cpu = NULL;
        min_cpu_index = (size_t)-1;
        size_t cpu_count = get_cpu_num();
        if (cpu_count > MAX_CPU_NUM) cpu_count = MAX_CPU_NUM;
        for (size_t i = 0; i < cpu_count; i++)
        {
            PROCESSOR_INFO *cpu = get_cpu(i);
            if (cpu != NULL && cpu->scheduler_queue != NULL)
            {
                min_cpu = cpu;
                min_cpu_index = i;
                break;
            }
        }
    }

    if (min_cpu == NULL || min_cpu->scheduler_queue == NULL || min_cpu_index == (size_t)-1)
    {
        spin_unlock(&scheduler_lock);
        return (size_t)-1;
    }

    size_t min_queue_size = scheduler_queue_size(min_cpu->scheduler_queue);
    size_t cpu_count = get_cpu_num();
    if (cpu_count > MAX_CPU_NUM) cpu_count = MAX_CPU_NUM;
    // Some boot-lived workers do enough work to contend with BSP services.
    // Prefer an initialized AP for an opted-in worker at its initial enqueue.
    const uint64_t bsp_lapic_id = prefer_ap ? get_bsp() : 0;
    bool selected_bsp = prefer_ap && min_cpu->lapic_id == bsp_lapic_id;
    for (size_t i = 0; i < cpu_count; i++)
    {
        PROCESSOR_INFO *cpui = get_cpu(i);
        if (cpui == NULL || cpui->scheduler_queue == NULL || cpui == min_cpu) continue;
        const bool candidate_bsp = prefer_ap && cpui->lapic_id == bsp_lapic_id;
        if (candidate_bsp && !selected_bsp) continue;

        size_t queue_size = scheduler_queue_size(cpui->scheduler_queue);
        if (queue_size < min_queue_size || (selected_bsp && !candidate_bsp))
        {
            min_cpu = cpui;
            min_cpu_index = i;
            min_queue_size = queue_size;
            selected_bsp = candidate_bsp;
        }
    }

    uint64_t now = nanoTime();
    spin_lock(&min_cpu->scheduler_queue->lock);
    uint64_t base_vruntime = queue_average_vruntime(min_cpu->scheduler_queue, NULL, now, NULL, NULL,
                                                   scheduler_references[min_cpu_index].vruntime_floor);
    spin_unlock(&min_cpu->scheduler_queue->lock);
    init_task_eevdf_entity(new_task, base_vruntime, now);
    new_task->cpu_id      = min_cpu_index;
    size_t queue_index;
    if (prepared)
        queue_index = queue_enqueue_preallocated(min_cpu->scheduler_queue, new_task, prepared,
                                                 &new_task->sched_node, &new_task->queue_index);
    else
        new_task->queue_index = queue_index =
            queue_enqueue_ref(min_cpu->scheduler_queue, new_task, &new_task->sched_node);
    // A prepared worker can finish immediately after queue publication.
    // Never inspect its TCB again once another CPU can execute it.
    if (!prepared && strcmp(new_task->name, "fmanager") == 0)
    {
        write_serial_fmt("[sched-debug] enqueue fmanager task=%p tid=%llu cpu=%llu lapic=%llu queue=%llu "
                         "status=%u rip=%llx rsp=%llx depth=%llu\n",
                         (void *)new_task,
                         (unsigned long long)new_task->tid,
                         (unsigned long long)min_cpu_index,
                         (unsigned long long)min_cpu->lapic_id,
                         (unsigned long long)new_task->queue_index,
                         (unsigned)new_task->status,
                         (unsigned long long)new_task->context0.rip,
                         (unsigned long long)new_task->context0.rsp,
                         (unsigned long long)scheduler_disable_depth());
    }

    // debug_sched_queue(min_cpu->scheduler_queue);
    
    spin_unlock(&scheduler_lock);
    return queue_index;
}

size_t add_task(tcb_t new_task)
{
    return add_task_impl(new_task, NULL);
}

size_t add_task_preallocated(tcb_t new_task, lock_node *prepared)
{
    if (!prepared) return (size_t)-1;
    return add_task_impl(new_task, prepared);
}

size_t add_task_preallocated_prefer_ap(tcb_t new_task, lock_node *prepared)
{
    if (!prepared) return (size_t)-1;
    return add_task_impl(new_task, prepared, true);
}

void remove_task(tcb_t task)
{
    if (task == NULL) return;
    spin_lock(&scheduler_lock);

    if (task->cpu_id < get_cpu_num()) {
        PROCESSOR_INFO *cpu = get_cpu(task->cpu_id);
        if (cpu != NULL && cpu->scheduler_queue != NULL &&
            queue_remove_data(cpu->scheduler_queue, task) == task) {
            task->sched_node = NULL;
            spin_unlock(&scheduler_lock);
            return;
        }
    }

    for (size_t i = 0; i < get_cpu_num(); i++) {
        PROCESSOR_INFO *cpu = get_cpu(i);
        if (cpu == NULL || cpu->scheduler_queue == NULL) continue;
        if (queue_remove_data(cpu->scheduler_queue, task) == task)
        {
            task->cpu_id = i;
            task->sched_node = NULL;
            break;
        }
    }

    spin_unlock(&scheduler_lock);
}
