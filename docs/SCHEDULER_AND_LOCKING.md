# Scheduler, allocator, and GUI locking invariants

This document records failure boundaries that are easy to break during an
otherwise local refactor. Read it before changing scheduler state, allocator
wrappers, exec/image publication, lock queues, or sheet composition.

## Scheduler state has two different scopes

The scheduler has a global boot/fatal gate and a per-CPU runtime nesting
counter. They solve different problems:

- `scheduler_start()` opens scheduling after boot has initialized all CPUs and
  queues. `scheduler_stop()` closes scheduling for fatal/panic handling.
- `disable_scheduler()` increments only the current CPU's
  `scheduler_disable_depth`; `enable_scheduler()` decrements it without
  underflow.
- `scheduler_is_enabled()` is true only when the global gate is open and the
  current CPU's depth is zero.
- `scheduler_global_enabled()` reads only the global gate. A service that has
  already started may use it to detect fatal shutdown; a nonzero local depth
  must never be mistaken for system-wide shutdown.

At the final boot handoff, clear `no_interrupt` before `scheduler_start()`,
then enable BSP interrupts. Opening the global gate can dispatch workers on
an AP, and a pending BSP timer can preempt immediately after `sti`. If the
boot IRQ policy is still set, thread creation can leave a worker's IF cleared
when restoring its caller state. Changing the policy later does not repair
that worker's saved flags. Both product and provider startup use this order.

Never use `enable_scheduler()` to start the system scheduler. Never replace a
save/restore pair with a naked enable: the caller may have entered with a
nonzero depth. A function that changes the depth must restore its entry value
on every error path and before a non-returning user-mode handoff.

`PROCESSOR_INFO.current_task`, `syscall_user_rsp`, and `syscall_user_rax` have
fixed offsets consumed by `kernel/intr/handler.S`. The compile-time assertions
in `kernel/task/scheduler.cpp` are intentional ABI checks. New per-CPU state
belongs after those assembly fields unless every assembly offset is reviewed
and updated together.

For application threads, preemptible code runs with the user GS base active
and the CPU pointer in IA32_KERNEL_GS_BASE. The syscall entry stub uses
`swapgs` for its CPU-local accesses and swaps back before calling C.
The return stub masks interrupts before swapping again and restores user GS
on both SYSRET and IRET paths. Keep these pairs balanced. The scheduler
saves the live GS base and restores it even when resuming a blocked syscall.
Use `get_current_cpu()` in C code because the application controls GS.

CPU identity can use a tagged array index in IA32_TSC_AUX when every online
CPU advertises RDPID and verifies its own register during startup. AP setup
runs after cache restoration; the BSP finalizes the firmware topology before
publishing the fast path. Partial startup, missing features or failed readback
retain the existing CPUID/LAPIC lookup. Tokens are bounded by the final CPU
count and require an initialized scheduler queue. Preserve user GS state and
the fixed entry ABI; the register stores CPU identity independently of the
selected clock source. The contract follows the [Intel RDPID instruction reference](https://www.intel.com/content/dam/www/public/us/en/documents/manuals/64-ia-32-architectures-software-developer-vol-2b-manual.pdf).
`tests/test_cpu_identity_aux.py` covers publication ordering, mixed feature
support, readback failures, sparse APIC IDs and invalid-token fallback. The
legacy identity fixture continues to exercise the CPUID/LAPIC paths.
`set_kernel_stack()` also uses the published single-CPU identity or a
validated AUX token to select the BSP or AP TSS. Until publication, or on
an invalid token, it reads the local APIC ID. A temporary CPU count of one
during AP startup cannot establish that the caller is the BSP.

Each AP must restore the BSP's MTRR/PAT snapshot and clear CR0.CD/NW before
LAPIC calibration or runnable task publication. INIT leaves the AP's caches
disabled; the trampoline and FPU setup do not enable them. `mtrr_save()` records
the exact BSP default memory type, enable bits and optional fixed/PAT state.
`mtrr_restore()` runs only during AP startup with IRQs disabled, flushes cache
and TLB state (including global translations), restores supported memory-type
MSRs, and enables caching while preserving other CR0/CR4 bits. Do not use it as
a live runtime MTRR reconfiguration API.

`tests/test_cpu_cache_init.py` checks the production restore sequence against
traced register adapters. `python3 tests/run_cpu_cache_qemu.py` checks actual
CR0 on all four CPUs after application startup; `--accel kvm` uses normal KVM
device permissions. The runner changes only a temporary image. TCG checks
architectural state but does not establish real cache-performance gains. KVM
handling of guest cache controls also varies by host/backend configuration;
do not infer a measured speedup solely from register values. See the
[Intel SDM](https://cdrdv2-public.intel.com/868137/325462-089-sdm-vol-1-2abcd-3abcd-4.pdf)
cache-control/MTRR sections and the
[KVM memory-type policy](https://github.com/torvalds/linux/blob/v6.8/arch/x86/kvm/vmx/vmx.c#L7109).

Terminal status alone does not make a task or process reclaimable. The timer
publishes its selected task under the CPU queue lock before releasing that
lock. When it publishes a new `current_task`, it retains the previous stack
owner until the next interrupt entry proves that `iretq` completed. Private
reference arrays preserve the fixed `PROCESSOR_INFO` layout and use CPU array
indices rather than ACPI IDs. `scheduler_task_referenced()` and
`scheduler_process_referenced()` include all three references. Mark a task
terminal before checking, and remove it from its scheduler queue before free.
Never call these queries while holding any CPU scheduler queue lock. Queries
perform bounded scans without allocation, yielding or I/O.

Timed sleep publishes its deadline and `WAIT` under the task's CPU scheduler
queue lock. Remote wake rechecks `WAIT` under that same lock before clearing
the deadline and preparing wakeup credit; an observation of an older sleep
must not clear a newer deadline. Published runnable tasks do not migrate, so
their `cpu_id` remains the queue-array index until terminal removal. Wake,
timer expiry and the sleep return path use CAS to preserve a concurrent
`DEATH`/`OUT` publication. Compute the sleep time before locking; these short
publication sections must not read clocks, log, yield or allocate. The expiry
helper already runs under the queue lock and must not acquire it recursively.
`tests/test_scheduler_sleep_wake.py` covers the delayed-old-wake interleaving
and terminal publication at sleep, expiry and the final resume CAS.

EEVDF runtime is measured from actual elapsed nanoseconds on each CPU, including
voluntary blocking before the next hardware tick. A task publishes `WAIT` before
entering the software yield interrupt, so status alone cannot decide whether its
last CPU burst needs accounting. The timer charges its pinned current task even
after `WAIT`, `DEATH` or `OUT` publication. A private per-CPU anchor advances once
per accounted interval; actual handoff charges residual scheduler work before
starting the selected task's interval. Resuming a task never charges its off-CPU
sleep. Same-task publication and stale clock samples must not reset or rewind
the anchor. Read the clock before acquiring a scheduler queue lock; charge TCB
vruntime under that lock to serialize remote wake placement. No TCB or
`PROCESSOR_INFO` field or assembly offset is added for this accounting.

Voluntary yields use a dedicated ring-zero interrupt gate (`0xe2`). Reserve
this vector for software. The timer, yield and reschedule IPI (`0xe1`) share
the register and FPU entry path. The scheduler records the interrupt source
before it can replace the return frame. Hardware interrupts require one LAPIC
EOI even on early returns. A software yield has no in-service LAPIC entry
and must never acknowledge one.

On a KVM vCPU with [PV EOI](https://docs.kernel.org/virt/kvm/x86/msr.html)
support, the kernel registers a separate aligned word in persistent guest RAM.
The feature is independent of pvclock. With IRQs masked and a trusted local
CPU identity, a single atomic test-and-clear of bit zero can acknowledge an
interrupt. A missing hint, uncertain identity, or unregistered CPU always
uses the LAPIC write. The fast lookup never relies on a user GS base.

The scheduler can reuse an ordered array of up to 128 task pointers per CPU.
Only read these pointers under the owning queue lock after matching the queue,
its size, and its next insertion index. Scheduler queues live for the life of
their CPUs. Every insertion advances the nonwrapping index and every removal
reduces the size. A change that reorders members or reuses indices must also
invalidate the array. Larger queues use the linked list. Both scans recheck
task state and scheduling eligibility on every selection. The array grants
no references and cannot protect a task after unlocking.

Wake placement caps old sleeper lag with `max(old_vruntime, queue_base - credit)`
and preserves consumed CPU time. Under the owning queue lock, each CPU retains
a monotonic placement floor based on the minimum runnable non-idle vruntime.
When the last task blocks, its final accounted progress survives the switch to
idle. Idle time never advances the floor or contributes to eligibility averages.
External wakes use the target CPU's runnable non-idle current task or its minimum
runnable vruntime. External wakes, timer expiry and new enqueues all apply the
target queue's floor before granting credit, so a burst of wakes cannot compound
credit. Keep this state outside the assembly-visible CPU and task layouts.
CPU accounting and placement retain terminal-state CAS rules.
The native timer runs at 250 Hz. KVM guests with stable
pvclock support target 4000 Hz. The timer reconsiders a running task at
slice expiry or after four ticks, whichever comes first. This bounds the
interval to 1 ms on a 4000 Hz guest. CPU accounting uses elapsed nanoseconds
at every rate. An explicit yield can still request immediate selection.
At 250Hz, waiting four interrupts would stretch that slice to sixteen ms and
delay both runnable competitors and expired short sleepers. The product's
`tests/test_scheduler_quantum.py` executes the production timer and selector at
250 Hz, 1000 Hz and 4000 Hz, with the old four-tick condition as a failing control. It also
checks short slices, between-tick dispatch, blocking, yield and disabled gates.
`tests/test_scheduler_fairness.py` executes the production timer and selection
with sixteen sub-tick sleepers competing against an ordinary four-ms-slice
producer. An old-policy control reproduces starvation; the fixed policy has
bounded dispatch. It also checks exact interval accounting, residual switch
work, sleep exclusion, clock anomalies, remote queue domains and saturation.
In a second replay a lone task runs for 15 seconds, blocks, then wakes behind
two peers after an idle interval. Discarding only the idle queue's progress
reproduces a 30-second dispatch delay with explicit wakes, timer expiry and
new-task placement. The production policy must dispatch within eight slices
in each case. These are simulated scheduler intervals, independent of host speed.

Each CPU chooses the LAPIC period from the advertised stable KVM clock features.
The BSP switches nanoTime to pvclock only after all vCPUs register their own
records and a bounded HPET sample anchors the two time domains. An invalid or
unstable sample switches readers back to HPET with a monotonic offset. The
timer period chosen during calibration is independent of that fallback.

During LAPIC calibration each endpoint brackets a
current-count read with HPET reads; subtract two observed counts from the same
continuous one-shot interval and normalize by their actual midpoint elapsed
time. Never assume the minimum wait was the full calibration interval: MMIO
latency before/after HPET samples previously produced different timer periods
on identical CPUs. Three bounded 10ms samples select the narrowest relative
brackets; combined uncertainty above 10% is rejected. Clock/counter failures
retain the existing finite fallback. `tests/test_apic_calibration.py` covers
delayed endpoints, overshoot, non-QEMU frequencies and failed clocks.

Linux process/thread CPU clocks use execution intervals from this same timer
accounting path, not EEVDF vruntime: wake placement can adjust vruntime and is
not elapsed CPU work. Saturating atomic totals live on the TCB and process PCB;
each timer interval is charged once, and the process total remains after a
thread retires. `scheduler_cpu_time_ns()` masks local IRQs while sampling the
current TCB and that CPU's accounting anchor, preserving the caller's IF state
without changing scheduler nesting. Never add wall-clock sleep to these totals.
The scheduler fairness fixture checks interval, process aggregation,
saturation, and independence from wake-placement state.

Exception, IRQ and syscall entry must preserve x87/MMX/MXCSR/XMM/YMM state before
calling C: optimized kernel helpers, including page clearing for a lazy user
fault, use SSE. Each nesting level owns a separate 64-byte-aligned 832-byte
image on its kernel stack; the existing GPR frame offsets stay fixed. The BSP
selects FXSAVE64 or standard XSAVE with x87/SSE and optional AVX; every AP must
support that format. AVX-512/AMX remain disabled. `fpu_layout.h` defines the
shared allocation contract, including the legacy fallback.
The timer publishes its entry image to the interrupted task before scheduling,
then restores the selected task's image only after all C helpers return. A
declined switch restores the private entry image. Do not move FPU save/restore
back into the middle of `change_proccess`, or share an exception image with a
TCB or per-CPU scratch buffer: C code and nested entries can overwrite it.

Fork and Linux clone must inherit that protected user entry image, not live
kernel registers or the TCB image last published by a timer. The original GPR
frame identifies the image immediately below it through `entry_fpu_context()`.
Do not derive this address from a local copy of the GPR frame. Clone captures a
private value before its preemptible preparation and copies it into the new
TCB before publication. Native new-thread initialization keeps its separate
path. The same freestanding Linux ELF checks fork/clone parent and child x87,
MXCSR and XMM state on Linux and one/four-CPU guests.

A fresh Linux executable has a separate contract: its floating-point environment
starts at the architectural default. `switch_task_to_user_mode` restores an
aligned initial FPU image only in the final IRQ-disabled assembly handoff,
after stack construction, VFS work and boundary cleanup. No C helper may run
between that restore and `iretq`. Fork/clone resume saved user contexts through
their separate paths and must retain the caller's non-default environment.
The exec probe snapshots the new image before C and checks x87 control/status,
MXCSR and XMM registers after self-exec; its old-kernel failure and one/four-CPU
passes are separate from the fork/clone inheritance regression.

## Lock and allocator rules

Initial user stacks store argument strings contiguously in increasing `argv`
order, followed by environment strings in increasing `envp` order. Only the
pointer tables, auxiliary vector and final stack pointer need ABI alignment.
Do not align or reverse individual strings: libuv bounds process-title writes
using the complete first-to-last argument range. Reversed strings let a title
write corrupt adjacent environment data during `npm run`. The stack-string
harness and guest Express environment probe exercise that boundary.

liballoc's internal lock does not mask interrupts. If an interrupt arrives
while a CPU owns that lock and the interrupt path allocates or frees memory,
the same CPU can spin forever waiting for the interrupted owner. Kernel
allocation entry points therefore use IRQ-saving wrappers in
`kernel/memory/heap.cpp`; the kernel link must retain `--wrap=malloc`,
`--wrap=calloc`, `--wrap=free`, `--wrap=realloc`, and `--wrap=aligned_alloc`.
The root and `OpenXJ380` Ninja generators both produce kernel link rules.
`__real_*` calls in the wrapper implementation are the deliberate raw-liballoc
entry points. Do not add bypasses elsewhere. `calloc` is currently exported as
a normal symbol; its implementation must continue to route the underlying
allocation through wrapped `malloc`. If changing that ABI, preserve overflow
checking as well as IRQ safety.

Never call malloc/free, VFS, image decoding, rendering, sleep/yield, or a
blocking mutex while holding a spin lock. Never do blocking work with scheduler
preemption disabled. If a protected operation needs a large copy or allocation,
capture/pin the required state, release the spin lock, do the work, then
validate the generation/lifetime before publishing the result.

Mmap address selection and VMA publication, munmap VMA/lazy/PTE teardown, brk,
mremap and mprotect use the same preemptible memory-operation mutex. Range search reads
the mutable VMA list and cursor, so it belongs inside that scope as well as
insertion/removal. Descriptor acquisition precedes the mutex, and all errors
release it before FD-operation destruction. Never replace this blocking scope
with a spin lock: VMA allocation, lazy metadata and frame reclamation may allocate
or free memory. Concurrent TLS callback mappings and joins exercise this boundary.
If a page-table conflict lies outside the VMA list, address selection must use
the discovered page address to advance past it. Retrying each 4 KiB candidate
before that page can hold the VM mutex for millions of iterations on a TB-sized
V8 reservation, even when the sparse page-table walk itself skips empty tables.
The gate lives with lazy allocation and is recursive, covering reservation
lookup/split/merge/removal as well. User-copy or VFS work can fault from an
existing memory-operation scope. A not-present user fault may wait/allocate
only with inherited preemption depth zero; restore that depth before the slow
path and close IRQs before exception return. Its private exception/FPU frame
must remain intact across scheduling. Initialize a new frame through HHDM
before publishing a present user PTE, and recheck pages another CPU already
faulted in. Protection faults must not enter this allocation path.

Ordinary ext4 shared mappings retain cache frames independently of descriptors.
The VMA captures original write rights; mprotect must not consult a closed or
reused FD number. MS_SYNC retains the PTE under the recursive VM mutex and
invokes the shared-frame writeback callback outside the registry spin lock,
with an additional frame reference. The callback takes the sleeping ext4 Guard.
Cache metadata, direct file reads/writes and writeback use that guard; unmap and
frame release never call the filesystem. Final cache pruning flushes before
releasing its vnode/frame pins and retains the cache after an I/O error. This
preserves the VM -> filesystem order without reclaiming an in-flight callback's
context. Unsupported asynchronous/invalidating sync and EOF fault behavior
must fail explicitly rather than acknowledge work that was not performed.

User mapping replacement, unmap and permission changes synchronously invalidate
remote translations before returning or releasing the old physical frame.
`memory/tlb.cpp` reserves IDT vector 0xf1 and uses per-source CPU mailboxes with
release/acquire acknowledgments. The source masks IRQs while its mailbox is in
use; simultaneous senders service each other's requests while awaiting replies.
The IPI handler only invalidates, acknowledges and sends LAPIC EOI: no allocation,
locks, task switching, logging or VFS. Invoke the completion path outside spin
locks and allocator critical sections, retaining the page-directory lifetime and
the existing preemptible VM writer gate. No PROCESSOR_INFO offsets change.
PCID is disabled; CR3 switches discard inactive user translations. This protocol
does not extend to shared kernel/MMIO mappings or concurrent-exec teardown.
Initialize a new page-table frame before publishing its parent entry.
The independent Linux mapping probe pins both backing frames and verifies that
a running thread on another CPU observes a completed MAP_FIXED replacement.

For range unmap and mprotect, a request covers at most 64 consecutive 4 KiB
user leaves, stopping at a hole or the end of the leaf table. A retained
PROT_NONE frame counts as a mapping. The sender publishes all PTE changes
before the request sequence. Every participating CPU executes INVLPG for
each page before acknowledging that sequence. An unmap keeps the original
entries on the caller's stack until the synchronous request returns, then
releases ordinary and shared frames according to their ownership bits.
Huge mappings and kernel addresses keep their single-page handling.
The host fixtures in `tests/test_tlb_shootdown.py` and `tests/test_epf_pages.py`
exercise concurrent requests, delayed IPIs, sparse ranges and retirement order.

## Termination during protected kernel operations

User-memory operations and AHCI admission enter a shared termination protocol
before acquiring their sleeping mutexes. Kill requests and admission serialize
under a short metadata lock. A protected owner or waiter remains schedulable;
whole-process exit keeps the parent nonterminal until those operations drain.
Pending exit rejects new operation admission and new user-thread preparation.
The reaper also checks the process operation pins, including off-CPU owners.

Syscall and page-fault boundaries retain a pending owner's pin after the final
mutex release while caller-owned resources unwind. At the outer boundary the
thread publishes death and parks without returning to user mode. Final parent
notification runs with local IRQs masked after dropping the metadata gate, so
a timer cannot strand a terminal current thread before publishing its exit.
New state is appended to PCB/TCB tails; existing assembly offsets stay fixed.
Successful exec explicitly finishes its syscall boundary after old image,
descriptor and IPC reclamation and new stack/stdio preparation, with IRQs
masked at the final user-mode handoff. That transfer abandons the dispatcher
stack, so its C++ destructor does not run. Failed exec returns through the
ordinary dispatcher cleanup.
Leaving stale boundary depth strands a later protected owner's exit pin.
This handles ordinary termination requests, not arbitrary interrupted corrupt
kernel state. Never steal these mutexes or release DMA storage on terminal
status alone. AHCI runtime diagnostics use nonwaiting serial publication.

Native XFILE and stack-reservation allocation use the same recursive VM gate
as mmap: select an address, update the cursor, and publish PTEs or reservations
inside one scope. XFILE teardown and failed-open rollback share that gate; VFS
I/O remains outside the XFILE mapping scopes. This does not provide concurrent
same-XFILE close semantics or protect a buffer explicitly unmapped by its user.
`tests/test_kernel_operation_exit.py` executes the actual mutex/termination/kill
paths; `tests/test_xfile_mapping.py` reproduces the unlocked allocation race as
a control and checks production open/close isolation and allocation rollback.

## Runtime serial transport

Normal serial output formats into a private per-call writer and publishes
bounded chunks to static FIFO records. The queue lock protects metadata and
short copies only; never format, poll UART, render, notify observers, allocate
or wait while holding it. Only the permanent consumer accesses UART at runtime,
outside locks, with bounded FIFO batches and cooperative waits. IRQ, nested
preemption and consumer-reentrant producers must never wait for queue space.
Log acceptance is decided when a record is enqueued. Keep prompt state and
console/observer delivery in FIFO record order; raw output retains its original
log-filter behavior.

Input workers and window-lifetime diagnostics use `try_write_serial_fmt()`.
It formats into one private bounded record and publishes a closed copy without
retaining a TCB. Queue saturation rejects the new record; oversize diagnostics
retain a truncated prefix, with both losses counted. A false return indicates
rejection or truncation. This entry point never waits, polls UART, or invokes
console/observer delivery, including before runtime startup and during fatal
shutdown. Ordinary serial entry points retain streaming and panic behavior.

`try_vprintk()` uses the same bounded publication with normal log filtering and
prefixing. Netserver's first-party platform override uses it for opt-in tracing,
rate-limited failures and nonblocking-retry summaries; protocol sources remain
unchanged. The runtime consumer services up to 64 FIFO batches or 250 microseconds
per turn, reading the clock outside queue locks. It yields on exhausted budgets
and sleeps when the queue cannot progress. Bootstrap/panic polling remains
separate, and every individual UART FIFO access retains its existing bound.

The separate serial owner-lifetime lock pins an incomplete record's TCB during
recovery. The consumer releases the serial queue lock before checking scheduler
references, then revalidates the record generation before closing it. Producers
never acquire the lifetime lock. `serial_task_quiescent_exit()` takes that same
lifetime lock before a TCB is freed, outside CPU scheduler queue locks. A dead
task may still execute a syscall: terminal status without scheduler quiescence
is insufficient. The worker also recovers abandoned heads so cleanup logging
cannot block a reaper before it reaches the before-free hook.

`scheduler_stop()` may call the weak serial panic hook only to publish an atomic
emergency flag. It must not acquire a lock, wait, allocate or perform I/O. This
explicit notification covers fatal shutdown before the consumer first runs.
Emergency output bypasses unfinished FIFO ownership and uses bounded raw UART;
it must not call console/observer callbacks that the interrupted context may
already own. An ordinary local preemption depth is never a panic transition.
`tests/test_serial_transport.py` exercises the actual transport and formatter
under ASan/UBSan, including these startup, shutdown and lifetime boundaries.

## Recovering abandoned UI locks

`mutex_lock_recoverable()` is opt-in for state that can be rebuilt, currently
image decoding, task-dock painting, and the input-method service. Ordinary
`mutex_lock()` retains its original semantics. A terminal thread may still be
executing a kernel call on another CPU, so recovery checks both DEATH/OUT status
and absence from the scheduler's current, selected and previous-stack
references. The mutex metadata spin lock pins
the owner pointer during this check: each participating subsystem must retain
its process-exit hook, clearing the lock before its owner's TCB is freed.
Never retain `mutex_get_owner()` outside that lifetime boundary for recovery.
The CPU scan is bounded; yielding and rebuilding happen after unlocking.
Recovery transfers the mutex directly to the recovering waiter while its
metadata lock is held. Publishing an unlocked mutex first would allow another
waiter to enter without learning that protected state needs recovery.

Ext4 uses this mechanism to fail closed, rather than rebuild an interrupted
in-memory transaction. An abandoned operation permanently rejects ext4 I/O
and new mounts until reboot, marks existing mounts failed and quarantines the
writer/device buffers. It never clean-closes or checkpoints that session.
`ext4fs_quiescent_exit()` must run before descriptor cleanup and before a
terminal owner's TCB is freed, so no mutex retains a dangling owner pointer.

The ext4 operation guard uses `mutex_trylock_recoverable()` to retry the
same atomic handoff after each wait. The first busy attempt yields. Further
busy attempts request a 100 microsecond sleep only when scheduling and
interrupts are enabled. The actual delay depends on timer resolution and
run queue load. The wait runs outside the mutex spin lock and before the
storage privilege is entered. Never retain an owner pointer across this
wait. Other callers of `mutex_lock_recoverable()` keep the yield loop.

Ordinary file syscalls hold kernel-private heap operation tickets while using
an FD. Close removes the descriptor immediately; its handle and VFS reference
survive until the final ticket is released. Ticket owners are reclaimed only
after the scheduler reference scan proves quiescence. Process exit drains FDs
from task context in the reaper, outside spin locks and scheduler-disabled
sections. PCB collection and waitpid claims must retain their private lifetime
pins while any cleanup or user-memory copy is in progress.
A zombie becomes waitable only after the reaper publishes descriptor cleanup
state 2 (drained). Leave it ZOMBIE during that drain: claiming WAIT earlier
can prevent cleanup or return waitpid success while file locks and endpoints
remain live. Both blocking and WNOHANG selection use this readiness gate. The
native orphan collector retains its separate drain-to-collection transfer.
The state-2 publication wakes a Linux parent with SIGCHLD again: an earlier
exit signal may already have produced WNOHANG=0 before cleanup was ready.
Hold the process-list lifetime gate through publication and that bounded wake;
after unlocking, the drain must not dereference the now-collectable PCB.

Blocking Linux `wait4` releases the CPU through a bounded scheduler sleep when
no matching exit is ready. It retains no child/message pointer across that wait;
the next iteration repeats the existing lifetime-pinned claim. The syscall IRQ
scope makes this wait preemptible and restores the entry state before return.
Keep WNOHANG immediate, check pending signals outside locks, and never replace
this sleep with a runnable yield loop that competes with the child on one CPU.

Orphan adoption must not wait for the original parent's eventual waitpid
collection. After that parent's operations, preparations and CPU references
are quiescent and its descriptors have drained, retain its drain pin while
moving existing child nodes under process-list, old-child and kernel-child
queue locks. Do not allocate/free, notify or call VFS in that transfer. Keep
the dead parent's own status waitable. Direct collection uses the same helper
for any children that remain. Publish the cached numeric ppid atomically;
getppid must not follow an old parent pointer that collection can retire.

For a noninitial PID namespace, a live PID 1 in the exiting parent's scope
adopts those nodes. Use the parent's scope even when a child is PID 1 in a
nested scope. Preserve adopted Linux exit statuses as zombies and notify the
new parent after releasing both family locks. The process-list lock keeps the
parent alive through that wake. When no such init is available, the permanent
kernel parent adopts the nodes and collects them using the existing operation
pin, CPU reference and wait owner checks. Children belonging to a namespaced
process must drain descriptors before the permanent reaper can remove them.

Termination of a PID namespace init closes its scope to reservations. The
reservation lock never leads back to the task registry. Fork and thread clone
recheck the scope before publication with `create_thread_lock` held. The exit
sweep acquires that gate before the process-list lock, so a publication already
in progress cannot be missed. It requests termination through the normal
boundary protocol, preserves active wait claims, and returns to the reaper
without blocking. PID 1's exit becomes collectable only after the descendant
PCBs are withdrawn, including those in nested scopes. PID projections remain
available through independently retained identities after shutdown.

Process PID is immutable after publication. POSIX PGID and SID are separate
append-only PCB fields. Value-only queries and changes retain the process-list
lifetime lock through validation and publication; no allocation, VFS or wait
belongs in those scopes. Fork and native creation capture the parent's group
and session under this gate. Successful exec preserves them and atomically
marks the child ineligible for parent-initiated setpgid; fork clears that mark.
Group kill holds the same lifetime gate through bounded thread notification,
using list -> thread -> scheduler lock order. Group waits select children by
PGID, never by changing PID, and capture waitpid(0)'s group at syscall entry.
setpgid does not change a terminal's foreground group; that is TIOCSPGRP's job.
Signal routing admits SIGKILL and SIGSTOP to a namespace init only from a
permitted sender in an ancestor scope. For other signals, the fast pending
check and final default disposition check both respect PID 1's protection,
including when exec or a concurrent sigaction removes the handler.

Linux signal termination carries a private tagged reason through the existing
termination publication; ordinary user exit values are masked to
eight bits before that boundary. wait4 decodes the signal reason separately
from normal exit status. Native IPC observers retain their existing 128+signal
presentation. Do not infer signal death from an ordinary exit code of 128+signal.

Kernel-private bindings associate duplicated/forked descriptors with one open
file description. Independent opens have separate descriptions, even when they
reference the same VFS node. Keep the public 32-byte `fd_file_handle` prefix
unchanged. Its offset is a cache valid inside `FdPositionScope`; every syscall
that consumes or changes an implicit position must acquire that scope after
pinning the descriptor. Positioned IO does not publish a new cursor. File status
flags belong to the description; descriptor numbers and CLOEXEC remain local.

Position ownership is recorded in heap operation tickets, never stack pointers.
The registry spin lock protects bindings, references, cursor ownership and short
cache publication only. VFS, user copies, allocation, free and yielding happen
after unlocking. Two-file operations acquire both descriptions in one metadata
transaction, so opposite-direction copies cannot deadlock while holding one.
Aliases of one description are acquired once with explicit per-handle cursor
commit rules. The final binding/lease releases description storage outside locks.

A quiescent abandoned position owner may have stopped inside a write. Its ticket
cleanup releases ownership and poisons that description with EIO rather than
guessing a cursor and silently overwriting data. Never dereference another
ticket's FD during abandoned pair cleanup: its handle may already be retired;
the pair's description references must outlive that handle. Normal IO commits
before dropping the operation pins and does not poison descriptions.

Fork prepares its FD table outside the publication gate with IRQs and
preemption available. Preallocate snapshot tickets/nodes, pin the entire table
under registry-then-table locks, then duplicate VFS references after unlocking.
Preserve the captured descriptor numbers/CLOEXEC, including close/reuse races;
never look those numbers up again while constructing the child. All allocation
failures unwind the complete private table before returning. Publishing the
prepared table/reference counter performs no FD allocation or VFS operation.
The complete fork draft remains inside a kernel-operation scope, so termination
keeps its owner schedulable until private resources and operation pins unwind.

Known limit: forced termination of a waiter after it claims exclusive PCB
collection can retain that partially collected child until reboot. Collection
is not a resumable transaction, so another task must not blindly take over its
pin and repeat frees. This conservative retention is distinct from normal
waitpid/exit cleanup and from journal replay after reboot.
The input-method service reloads its verified settings journal and revokes the
old engine session when a caller dies while holding its service mutex.
Learning storage uses its own recoverable mutex with the same process-exit hook.
The service mutex must be released before storage/VFS operations. The storage
transaction may briefly acquire the service mutex to revalidate identity, so
never acquire the storage mutex while holding the service mutex. The async
save queue spin lock protects job publication/status only; snapshot allocation,
free, thread creation and VFS work happen after releasing it. Delayed writes
must check the policy generation under the storage mutex before writing.

The product window lifetime gate pins `WINDOWLS`, its controls and its sheet
across preemptible GUI calls. Only the same non-null TCB may acquire it
recursively; inner releases do not publish an unlocked gate or reset its hold
timer. Recovery and process-exit cleanup require a terminal owner and absence
from all scheduler current, selected and previous-stack references. The short
metadata spin lock protects ownership only: allocation, VFS, painting, logging
and yielding happen after unlocking. Keep the lock order window gate before
toast/IME state locks; toast desktop-presence checks take a short window
snapshot before taking the toast mutex.

GUI input, animation completion and notification actions share a private
asynchronous message publication queue. Publication copies a record and pins
the original descriptor, then transfers its operation ticket to kernel
ownership (`owner == NULL`) while holding the queue metadata lock. Thread-exit
cleanup must skip those tickets; the permanent delivery worker releases them.
Queued state retains no PCB or TCB pointer and never resolves a numeric FD
again. Descriptor retirement cancels pending delivery; private message pipe
endpoints use `O_CLOEXEC` so old callbacks do not survive exec.

Each original pipe has one FIFO. Only the delivery worker writes these GUI
records, using an all-or-nothing nonblocking packet write outside the window
gate. It rotates among pipes with a fixed work budget; one full destination
cannot block another application. Pipe spin locks cover only packet copies and
wait-list detachment. Waking detached waiters verifies numeric task identity
under process/thread list locks before dereferencing a TCB; freeing nodes
occurs after unlocking. Wait/wake status publication must not replace a
concurrently published terminal state.

Pending GUI delivery is bounded to 4096 records per pipe and 32768 globally.
At capacity the kernel returns `-EAGAIN` or `-ENOBUFS` and rejects new records
while retaining the existing FIFO; legacy void entry points receive a bounded
serial diagnostic. Allocation failure returns `-ENOMEM`. These bounds cannot
guarantee lossless delivery to an application that permanently stops reading;
never wait for pipe capacity while holding the window gate or silently grow
an unbounded queue to conceal that condition.

## Exec and IPC publication

Native process creation prepares a complete PCB before publishing it in the
process/family lists. A private `ProcessPreparation` ticket pins that PCB and
its page directory through ELF loading and the first thread's publication.
The same TCB may recurse; another preparer waits outside spin locks. Collection
and exec publication must check these tickets. Check the cleanup claim again
under the preparation registry lock before linking a new ticket, so collection
cannot claim an apparently unpinned PCB between validation and publication.
An abandoned ticket's draft may be reclaimed only after its owner is terminal
and no scheduler reference retains that owner.

TCB allocation, kernel/syscall stacks, user-stack reservation, VFS operations,
message-entry mapping and queue-node allocation belong to the preemptible
preparation phase. The creation spin lock protects only validation and prepared
node publication. Cache IDs before publication: another CPU may run and reclaim
the new thread immediately. Rollback detaches metadata under the lock and frees
resources after unlocking. A caller with nonzero preemption depth is rejected
without consuming its arguments, rather than relaxing its enclosing scope.

ELF loading writes through an explicit target page directory and HHDM, without
borrowing the child's CR3. A timer restores the current TCB's process CR3, so
large copies through child virtual addresses cannot safely remain preemptible.
`clone_page_directory(kernel, false)` uses permanent bootstrap mappings outside
the whole-tree lock; its legacy all-copy mode retains the existing protocol.
Fork instead holds the parent's `ProcessPreparation` pin and the recursive
memory-operation mutex across `clone_pinned_user_directory`, VMA/lazy reservation
copies and allocation-cursor capture. The pin excludes exec publication and
collection; the mutex excludes normal mapping, protection, remap and fault
writers. A page-table entry snapshot alone is not a lifetime pin. Explicit user
range mapping also uses this mutex. Copies preserve private ordinary pages,
shared-frame references, PROT_NONE ownership and existing huge-page handling.
All frames, stacks, strings and process/thread/run-queue nodes are prepared
before the short creation-lock commit. A construction pin precedes process-list
publication and remains through procfs observation; cache the PID before making
the TCB runnable. Failed publication detaches nodes before preemptible cleanup
and restores any user TID stores. Release both preparations before vfork waits
for the child to publish exec or exit. A vfork completion and shared-directory
lease are bound while the child is private, before it can run. If publication
fails, unbind that lease before releasing the draft PCB. Exec completes only
after old-image cleanup; exit completes after its threads are quiescent. These
per-child completions are independent of wait4's child-exit records, and the
directory lease prevents parent teardown from freeing an image still used by a
vfork child.

`free_page_directory` requires an unpublished/private or
quiescent, withdrawn address space. It detaches the table under a short lock
and reclaims its private low-half tables afterward, preserving shared high-half
and huge entries. These rules do not solve arbitrary concurrent fork/exec or
unsynchronized legacy native image loaders.

`process_execve()` prepares a private ELF image while scheduling is available,
then publishes the complete image in a short `create_thread_lock` section.
Keep filesystem reads, allocation, and other blocking work out of that commit
section.

The process IPC queue object remains stable across exec. Exec detaches its old
message nodes under the queue lock and frees detached nodes after unlocking.
`ipc_send()` transfers message ownership to the queue at publication; sender
code must not read or write the message afterward. Queue enqueue routines copy
the node index before unlocking because a consumer may remove and free the node
immediately.

CLONE_THREAD creation uses the same preparation transaction as native user
threads. The caller's register frame and CLONE_SETTLS base are copied into the
private draft; user TID stores occur outside the publication lock and are
withdrawn on failure. A user-supplied clone stack is never owned by the kernel
thread draft. Preserve the selector-zero rule for an explicit user FS base.

Fork, vfork and CLONE_THREAD acquire the caller's Linux credential reference
while the draft TCB is private. A null reference reads the application's live
native UID/GID pair under the permission lock. Procfs copies explicit IDs while
holding the thread queue lock; it reads the native fallback after unlocking.
Exec preserves the survivor's reference and detaches retired siblings' references
under the queue lock. Final release belongs outside spin locks, after rollback
or after a TCB is withdrawn or quiesced. Supported `CLONE_NEWUSER` and
`unshare(CLONE_NEWUSER)` operations derive a child credential from the
authenticated non-root session and retain the existing filesystem context,
including any restricted root. Namespace capabilities affect credential checks;
they do not replace that root. A later `chroot` still resolves inside the
retained root and `task_fs_set_root` accepts only a descendant. For a running
thread already holding a noninitial credential, `capset` copies and validates
its complete request, then prepares an immutable replacement before taking the
thread queue lock. Only that thread can replace its own reference. Save and
restore IRQ state around the short locked swap, and release the old reference
outside the lock. Other threads' references stay unchanged.

An explicit credential owns its user namespace, and each namespace owns its
parent. A map open description retains the opening credential, so neither the
target namespace nor the opener can change through task exit or exec. The
writer must independently hold the effective map capability in that same
namespace, in addition to meeting the owner and session checks. A retained
opening credential never substitutes for the current writer's authority. Parse the
entire buffer and resolve the parent ID before taking the target namespace
lock; parent ranges are immutable after their ready bit is published. The
namespace lock orders the one-time map commits and setgroups denial. No
allocation, user-memory copying, or final release belongs under that lock.

Linux filesystem contexts share or copy both the root and cwd. The VFS child
lock protects those anchors and their vnode references. Root replacement
rechecks the previous root and target ancestry under that lock, publishes
root and cwd together, and closes the old anchors after unlocking. A confined
path lookup uses those retained vnodes; the legacy path-to-string helpers
reject confined callers. Both syscall dispatchers use one shared admission
check for confined callers. The limited procfs metadata path accepts an
already-held genuine mount or self descriptor directory, verifies the live
process with a procfs operation ticket, and never resolves a general
out-of-root pathname.

Clearing a child TID is a user TLS/stack reclamation boundary. `kill_thread()`
marks terminal state only. The reaper clears TIDs after scheduler references
show quiescence, including workers in otherwise live processes. Its scan links
a preallocated preparation ticket under create-thread/process-list/preparation
locks, drops those locks, checks CPU references, then performs user-memory I/O.
Collection and exec must keep respecting that ticket. Individual kernel TCBs
retain the existing process-collection lifetime; a cleared TID does not mean a
raw TCB pointer is free to reclaim or retain outside its own lifetime protocol.

Known limitation: simultaneous `execve()` from multiple threads in one process
and stale threads still entering user mode after another thread commits exec
need stronger page-directory lifetime references/deferred reclamation. Do not
claim this race is solved by the boot/readiness or allocator fixes.

## Linux futex and signal entry

Futex address translation/comparison and wait publication use the preemptible
memory-operation mutex. Fault in user words and allocate waiter records before
acquiring a bucket spin lock. The lock order is memory-operation mutex, futex
bucket, then target CPU run queue; no path may acquire a futex bucket while
holding a run-queue lock. Waiter records pin their TCB pointers until the caller
withdraws them or a quiescent terminal-thread cleanup removes them.

`scheduler_wait_event()` checks the notification word while owning the same
run-queue lock used by remote wake. A waker stores notification before taking
that lock, so wake-before-WAIT cannot be lost. The pending-signal quick check
must remain allocation-free and must not acquire the signal disposition lock:
it is called inside this publication scope. Linux signal handler pointers are
published atomically, while complete disposition snapshots use the PCB lock.

Protected termination publishes `kernel_exit_pending` with release ordering.
The quick wait-interruption check observes it even when no Linux signal is
pending. A timer also wakes WAIT owners with that flag, including indefinite
waits, so cancellation racing wait publication cannot strand an operation pin.
Keep the owner live while it withdraws its wait record and unwinds caller
resources; the outer syscall boundary drops the pin and publishes final death.
Group death must also wait for unpinned syscall boundaries, including futex and
poll waiters. While holding the existing thread-list and termination gates,
`process_request_termination()` checks every boundary depth before publishing a
terminal parent state. Zero operation pins alone is insufficient: a terminal
parent makes those cancellation-ready START threads unschedulable. The final
boundary retries the same termination check; no parent notification or process
collection may precede that drain. The termination fixture covers both zombie
and deferred collection, with and without a protected requester.
Cancellation rejects new dispatcher admission. An already admitted boundary
may still enter later protected operations to finish caller-owned cleanup;
parking at that inner admission would abandon the boundary being drained.
Those operations retain their pin until the outer boundary unwinds. Tests also
cover an existing protected owner entering a nested dispatcher boundary, race
two unpinned boundary returns, and require one exit-record publication.

Pipe read/write waits check that same cancellation flag before blocking and
after scheduler wakes. Preserve available-data, EOF and broken-peer results;
interruption after a partial large write returns the bytes already written.
Every wait return withdraws its still-linked record under the pipe lock. The
caller and the published/detached list hold separate private references: an
unrelated wake can let the caller return before a detached waker finishes.
Release both references outside metadata locks. A published thread remains
in its original process group. Use the saved group address only to filter
the live PCB list under its lock. Without a group, scan all live processes.
Never dereference a saved address or skip the thread address and TID checks
under the live thread queue lock. Capture the CPU index only on a successful
WAIT-to-START transition. Drop both task-list locks before requesting remote
rescheduling and never reuse the unpinned task pointer at that point.
Never retain one new wait record per wake.
`tests/test_pipe_wait_cancellation.py` executes production waits under
ASan/UBSan, including repeated unrelated wakes, native exit cancellation,
partial writes, allocation fallback, and the detached-waker/return race.

`scheduler_wake_task()` must acquire the target queue lock even if an initial
status observation would find RUNNING/START. The waiter can already own that
lock after checking an unset event but before publishing WAIT. Returning before
the lock in that window loses the notification. Recheck WAIT only under the
queue lock; preserve the terminal-state CAS rules. The sleep/wake regression
pauses exactly in this window and also rejects the old early-return policy.

Clear abandoned futex records before publishing child-TID zero, after all CPU
references disappear. TID zero permits libc to unmap/reuse the old TLS/stack;
an older waiter must not consume a wake intended for a new use of that address.
Keep process-wide exit cleanup as an idempotent final withdrawal path.

Kernel readiness waits use the same bucket publication, scheduler wake and
quiescent exit cleanup, with a distinct kernel-word key namespace. A matching
numeric user address must never consume a kernel notification. Kernel words
must remain alive through every wait; the poll generation has static lifetime.
`futex_wait_kernel()` retains a kernel-operation pin until its record is
withdrawn and freed. Its deadline is an absolute `bootNanoTime()` value;
`~0ULL` means indefinite. Read the clock outside bucket/run-queue locks.

Capture the readiness generation before scanning pinned descriptors, then
release every descriptor/watch snapshot before waiting. Compare and publish
under the futex bucket lock. Notification increments the generation before
acquiring that bucket, then wakes under the existing bucket-to-run-queue order.
An increment before registration returns EAGAIN; an increment after comparison
finds the published waiter. EAGAIN and EWOULDBLOCK share a value, so check
scheduling availability separately and never turn a raced EAGAIN into polling.
Spurious wakes rescan against the original absolute deadline.

Pipe data notifications use the same generation and a kernel waiter bitset.
Poll and epoll subscribe when a pinned descriptor is a pipe or a nested epoll
that may contain pipes. Other waits can stay asleep across pipe traffic.
Ordinary notifications, including close, descriptor retirement and watch
changes, still match all masks. A pipe transition before publication changes
the generation even if the eventual waiter will filter pipe events.
Only empty-to-nonempty and full-to-nonfull transitions make new data or space
visible to pipe polling. Direct blocked readers and writers retain their
separate wake lists on every successful transfer. In particular, a writer
may need more than one free byte before a whole packet fits.

An epoll watch pins the open file description. Under the FD registry lock,
check the last successful binding bucket first and verify the live description
before acquiring an operation. On a miss, scan the remaining buckets for a
surviving alias and update the hint. A bucket number conveys no ownership of
a handle, binding or descriptor number.

Only proven notifying providers may use an indefinite readiness wait: Unix
stream/seqpacket sockets, eventfd, timerfd, inotify, pipes and recursively
supported epoll watches. Mixed or unknown providers retain the bounded 1 ms fallback;
allocation failure also falls back without extending the absolute deadline.
An armed timerfd shortens the poll or epoll wait to its monotonic deadline,
including through nested watches. Rearming or disarming publishes an ordinary
readiness notification so waiters rescan with the new deadline.
Publish notifications after provider/table locks are released, including
epoll control changes and descriptor retirement. Inotify's locked VFS hooks
only set a pending flag; `vfs_child_unlock()` flushes it after releasing the
child lock. Explicit inotify removal/close flush after their own locks. Never
wake a futex/run-queue while holding a provider or VFS child spin lock.

`test_futex_exit.py` executes the production kernel-word wait and poll primitive
with registration races, wake-before-WAIT, broadcast, cancellation, namespace
separation, allocation failures and finite deadlines. Provider/lifetime fixtures
check notification lock boundaries. `linux_poll_readiness.c` keeps producers
alive until acknowledgement, so their exit cannot hide a missing notification.

Linux signal delivery/return uses the private FPU image immediately below
the saved GPR frame in `handler.S`. Changing exception/syscall frame allocation
or enabling additional XCR0 components requires updating that contract and its
tests. XSAVE signal frames carry Linux software metadata and a trailing magic;
return validates their sizes, features and reserved header before XRSTOR.
Legacy frames remain supported and reset upper YMM state. The Linux frame
contains only user addresses, sanitized FPU state and user-modifiable flags;
native XAPI retains its existing signal-frame format.

Returning from a signal can restore arbitrary RCX/R11 independently of RIP
and RFLAGS. SYSRET consumes those two registers; use the full IRET restore
when their saved values differ, or when RF/TF requires it. The shared return
path validates user selectors and sanitizes privileged flags before IRET.
Keep the frame offsets and normal syscall fast path intact. The first-party
Linux signal-roundtrip probe checks live GPRs, arithmetic flags and XMM state
through an actual fault/handler/rt_sigreturn sequence in the guest.

## Sheet composition and GUI state

The sheet manager spin lock protects list links, positions, sizes, and types.
Composition does image-sized allocation and copies, so it cannot hold that
lock for the full render. The compositor now:

1. Measures a bounded snapshot under the lock.
2. Allocates snapshot storage with the lock released.
3. Re-locks, verifies the sheet generation, and copies clipped source pixels.
4. Unlocks before alpha composition, peek overlay, framebuffer copy, and free.

Any sheet list, type, position, or size mutation must be performed through the
locked API or a documented locked transaction and advance the generation.
Position/type changes currently use `setBX`, `setBY`, and `change_sheet_type`;
creation initializes an unpublished sheet before linking it, while resize
updates its backing buffer and geometry in a manager-locked transaction.
Unpublished construction is the exception. If a snapshot changes during
capture, reject it and retry; do not dereference sheet/buffer pointers after
unlock unless they are copied or otherwise pinned.

For a retained GPU scene, a dirty rectangle fully covered by one opaque,
nonrecoverable native image can be captured in one sheet-manager critical
section. Check for an active window transaction under that lock and only
carry copied geometry and a retained image reference out. The window flag
alone grants no lifetime pin. Any overlapping content above the image,
any need for CPU pixels, or an active transaction uses the gated snapshot.
Do not release image references or wait for the GPU under the spin lock.

The task-dock spin lock protects metadata only. Rendering icons or refreshing
the compositor while holding it can recursively allocate and acquire unrelated
locks. Copy the needed dock state, unlock, and render from the copy.

## Review and validation checklist

For changes touching these paths:

- Search for every `disable_scheduler()` and prove exact depth restoration on
  all returns and handoffs.
- Search for `malloc`, `free`, VFS, mutex, sleep/yield, decoding, and refresh
  calls inside spin-lock or scheduler-disabled regions.
- Confirm both Ninja generators still link all five allocator wrappers.
- Keep assembly offsets and their static assertions in sync.
- Build with `python3 tools/gen_ninja.py --out build.ninja` and
  `ninja -f build.ninja all`.
- Run relevant unit tests and inspect `git diff --check`.
- For scheduler/GUI startup changes, boot through the GUI login in QEMU,
  inspect serial output, exercise repeated application launches and the
  control center, then verify QEMU exits normally.

Build success alone does not validate scheduler liveness or graphical
interaction.


## Current runtime regression evidence

An earlier QEMU run completed GUI login and desktop startup, launched 15
fmanager instances with 15/15 user-stack builds, then started the control center.
GDB observed the scheduler boot gate open and all four CPU disable depths at zero;
QEMU exited normally. Artifacts were kept outside the source tree under
`/tmp/xj380-fixed-20261002-03/`. The project does not yet have an automated QEMU
regression target, so repeat these steps after changes to the invariants above.

The native ext4 integration regression also passed with the final scheduler,
FD and process-lifetime changes: real first-account creation, a second boot and
password login, desktop/dock startup, 15/15 ordinary file-manager launches and
control-center System/Appearance/App Showcase navigation. Both QEMU sessions
exited normally through QMP with code zero. The four-CPU TCG run reported no
page fault, panic, assertion or recovery tripwire. Evidence is in
`/tmp/xj380-ext4-gui-regression-1k4_872v/result.json`, with serial logs, screenshots
and staged artifact hashes beside it. This is GUI liveness evidence, not a
claim that arbitrary interrupted kernel cleanup is resumable.

## Unix socketpair polling and retirement

Opposite AF_UNIX endpoints must never hold both endpoint spin locks. Nodemon's
fork IPC puts the parent and child in concurrent epoll waits; the old poll path
held its endpoint lock while acquiring its peer's lock and deadlocked both CPUs.
Capture/pin a peer under the local lock, release that lock, inspect the peer
under its own lock, then dispose the temporary pin outside all spin locks.

Each published stream peer link owns one independent endpoint reference, in
addition to the provider's original open-endpoint reference. Close clears its
local link while locked and transfers that reference to a local until peer
backlink detachment finishes. A simultaneous opposite-end close may already
own the other backlink: only the thread that actually clears it drops that
reference. Atomically decrement/reclaim after unlock. Accepted and pending
connections use the same reference ownership; a listener disposes pending
endpoints in ordinary task context. The existing vnode/FD lifetime contract
keeps the provider implementation alive through an individual FD operation.

Socket descriptor allocation consumes a valid provider implementation on both
success and failure. Socketpair construction must retire an already installed
first descriptor if the second install fails, and must not close an
implementation twice after allocator cleanup. The production host adapters in
`tests/test_unix_socketpair.py` and `tests/test_socket_ownership.py` cover opposite
polls, poll versus peer close, simultaneous final closes, EOF/EPIPE, allocation
failures, and partial installation with ASan/UBSan and exact endpoint disposal.
This does not establish complete Unix datagram/pathname/nonblocking semantics.

Peer close on a stream/seqpacket endpoint reports `POLLIN` as well as
`POLLHUP`, including after buffered bytes/records drain. The next receive can
complete with zero bytes, so callers that check readability before receiving
must observe EOF. Keep input conditional on the caller's requested events and
hangup unconditional. The actual provider host tests cover both socket types,
empty and buffered close, draining and final disposal; the identical Linux ELF
in `tests/linux_poll_readiness.c` covers poll, ppoll and epoll against Linux and
XJ380. A readiness wake alone cannot compensate for an incorrect returned mask.

Unix stream namespace publication now uses intrusive endpoint links. Bind,
connect and close take the namespace lock before at most one endpoint lock;
never enter the namespace with an endpoint lock already held. Connect prepares
the server endpoint and snapshots credentials before locking, publishes its
peer references before enqueueing, then transfers its original reference to
the listener's intrusive pending queue. Accept transfers that queue reference
without allocating/freeing a queue node. Listener close detaches pending peers
under the lock and retires them after unlocking. Empty nonblocking accept
returns EAGAIN; a blocking wait sleeps with every publication lock released.
The provider table is completely initialized statically before concurrency.
The stream host regression covers backlog pressure, pending-peer close,
connect-time credentials, abstract byte names and racing duplicate binds, and
rejects allocation/free or opposite-endpoint nesting under these locks.
