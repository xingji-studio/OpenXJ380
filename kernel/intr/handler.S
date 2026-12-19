#include "handler.h"
#include "../../include/cpu/fpu_layout.h"
#include "../../include/apic/irq.h"

.code64

R15 =   0x00
R14 =   0x08
R13 =   0x10
R12 =   0x18
R11 =   0x20
R10 =   0x28
R9  =   0x30
R8  =   0x38
RBX =   0x40
RCX =   0x48
RDX =   0x50
RSI =   0x58
RDI	=	0x60
RBP	=	0x68
DS	=	0x70
ES	=	0x78
RAX	=	0x80
FUNC	=	0x88
ERRCODE	=	0x90
RIP	    =	0x98
CS	    =	0xa0
RFLAGS	=	0xa8
OLD_RSP	=	0xb0
OLDSS	=	0xb8
CPU_CURRENT_TASK = 0x4c0
CPU_SYSCALL_USER_RSP = 0x4e0
CPU_SYSCALL_USER_RAX = 0x4e8
THREAD_SYSCALL_STACK = 0xc88
THREAD_SYSCALL_USER_RSP = 0xc90

Restore_all:
    // === 恢复调用现场 ===
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbx
    popq %rcx
    popq %rdx
    popq %rsi
    popq %rdi
    popq %rbp

    popq %rax   //  不允许直接pop到ds
    movq %rax, %ds

    popq %rax
    movq %rax, %es

    popq %rax
    addq $0x10, %rsp // 弹出变量FUNC和errcode

    iretq

ret_from_exception:

ENTRY(ret_from_intr)
    jmp Restore_all

Err_Code:
    cli

    pushq	%rax
	movq	%es,	%rax
	pushq	%rax
	movq	%ds,	%rax
	pushq	%rax
	xorq	%rax,	%rax

	pushq	%rbp
	pushq	%rdi
	pushq	%rsi
	pushq	%rdx
	pushq	%rcx
	pushq	%rbx
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15

    cld

    // C handlers may use SSE, including memset while satisfying a lazy #PF.
    // Keep a private image for every entry, including nested kernel faults.
    // R12's interrupted value is already in the unchanged X64_REGS frame.
    movq %rsp, %r12
    subq $FPU_CONTEXT_BYTES, %rsp
    andq $-FPU_CONTEXT_ALIGNMENT, %rsp
    movq %rsp, %rdi
    call save_fpu_context

    movq ERRCODE(%r12), %rsi    // 把错误码装进rsi，作为函数的第二个参数
    movq FUNC(%r12), %rdx
    
    movq $0x10, %rdi    // 加载内核段的地址
    movq %rdi, %ds
    movq %rdi, %es

    movq %r12, %rdi // 把原始寄存器帧装入rdi，作为函数的第一个参数

    callq *%rdx //调用服务程序 带*号表示调用的是绝对地址
    movq %rsp, %rdi
    call restore_fpu_context
    movq %r12, %rsp
    jmp ret_from_exception


// 0 #DE 除法错误
ENTRY(divide_error)
    pushq $0                                    // 由于#DE不会产生错误码，但是为了保持弹出结构的一致性，故也压入一个错误码0
    pushq %rax                                  // 先将rax入栈
    leaq wsod_divide_error(%rip), %rax     // 获取中断服务程序的地址
    xchgq %rax, (%rsp)                          // 把FUNC的地址换入栈中
    jmp Err_Code

// 1 #DB 调试异常
ENTRY(debug)
    pushq $0    
    pushq %rax  
    leaq wsod_debug(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 2 不可屏蔽中断
ENTRY(nmi)
    // 不可屏蔽中断不是异常，而是一个外部中断，不会产生错误码
    // 应执行中断处理流程
    pushq $0  //占位err_code

    pushq %rax
    leaq wsod_nmi(%rip), %rax
    xchgq %rax, (%rsp)
    jmp Err_Code

// 3 #BP 断点异常
ENTRY(int3)
    pushq $0
    pushq %rax
    leaq wsod_debug(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 4 #OF 溢出异常
ENTRY(overflow)
    pushq $0
    pushq %rax
    leaq wsod_unexpect_intrrupt(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 5 #BR 越界异常
ENTRY(bounds)
    pushq $0
    pushq %rax
    leaq wsod_unexpect_intrrupt(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 6 #UD 无效/未定义的机器码
ENTRY(undefined_opcode)
    pushq $0
    pushq %rax
    leaq wsod_undefined_opcode(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 7 #NM 设备异常（FPU不存在）
ENTRY(dev_not_avaliable)
    pushq $0
    pushq %rax
    leaq c_device_not_avaliable(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    // Preserve the existing #NM recovery before the common FXSAVE can itself
    // fault with CR0.TS set. The C handler repeats the same initialization.
    pushq %rax
    movq %cr0, %rax
    andq $-13, %rax // clear CR0.EM and CR0.TS
    orq $2, %rax   // set CR0.MP
    movq %rax, %cr0
    popq %rax
    jmp Err_Code

// 8 #DF 双重错误
ENTRY(double_fault)
    pushq %rax
    leaq wsod_double_fault(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 9 协处理器越界（保留）
ENTRY(coprocessor_segment_overrun)
    pushq $0
    pushq %rax
    leaq wsod_unexpect_intrrupt(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 10 #TS 无效的TSS段
ENTRY(invalid_TSS)
    // === 不正确的任务状态段 #TS ==
    // 有错误码,处理器已经自动在异常处理程序栈中压入错误码
    pushq %rax
    leaq wsod_system_kernel_error(%rip), %rax
    xchgq %rax, (%rsp)
    jmp Err_Code

// 11 #NP 段不存在
ENTRY(segment_not_exists)
    pushq %rax
    leaq wsod_system_kernel_error(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 12 #SS 段错误
ENTRY(stack_segment_fault)
    pushq %rax
    leaq wsod_system_kernel_error(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 13 #GP 通用保护性异常
ENTRY(general_protection)
    pushq %rax
    leaq wsod_general_protection(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 14 #PF 页错误
ENTRY(page_fault)
    // === 页故障 #PF ==
    // 有错误码
    pushq %rax
    leaq handle_page_fault(%rip), %rax
    xchgq %rax, (%rsp)
    jmp Err_Code

// 15 Intel保留，请勿使用

// 16 #MF X87 FPU错误（计算错误）
ENTRY(x87_FPU_error)
    pushq $0
    pushq %rax
    leaq wsod_unexpect_intrrupt(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 17 #AC 对齐检测
ENTRY(alignment_check)
    pushq %rax
    leaq wsod_unexpect_intrrupt(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 18 #MC 机器检测
ENTRY(machine_check)
    pushq $0
    pushq %rax
    leaq wsod_unexpect_intrrupt(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 19 #XM SIMD浮点异常
ENTRY(SIMD_exception)
    pushq $0
    pushq %rax
    leaq wsod_unexpect_intrrupt(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// 20 #VE 虚拟化异常
ENTRY(virtualization_exception)
    pushq $0
    pushq %rax
    leaq wsod_unexpect_intrrupt(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

// other
ENTRY(undefined_interrupt)
    pushq $0
    pushq %rax
    leaq default_isr(%rip), %rax    // 获取中断服务程序的地址
    xchgq %rax, (%rsp)  // 把FUNC的地址换入栈中
    jmp Err_Code

ENTRY(keyboard_handler)
    pushq $0
    pushq %rax
    leaq c_keyboard_handler(%rip), %rax
    xchgq %rax, (%rsp)
    jmp Err_Code

ENTRY(mouse_handler)
    pushq $0
    pushq %rax
    leaq c_mouse_handler(%rip), %rax
    xchgq %rax, (%rsp)
    jmp Err_Code

ENTRY(tlb_shootdown_interrupt)
    pushq $0
    pushq %rax
    leaq tlb_shootdown_handler(%rip), %rax
    xchgq %rax, (%rsp)
    jmp Err_Code

ENTRY(hda_interrupt)
    pushq $0
    pushq %rax
    leaq hda_interrupt_handler(%rip), %rax
    xchgq %rax, (%rsp)
    jmp Err_Code

.irp slot,0,1,2,3,4,5,6,7
.Llevel_irq_\slot:
    // The scheduler frame reserves zero for the LAPIC timer.
    pushq $0
    pushq $(\slot + 1)
    jmp scheduler_irq_entry
.endr

.pushsection .rodata
.p2align 3
.globl level_irq_entries
level_irq_entries:
.irp slot,0,1,2,3,4,5,6,7
    .quad .Llevel_irq_\slot
.endr
.popsection

ENTRY(scheduler_reschedule_interrupt)
    pushq $0
    pushq $SCHEDULER_RESCHEDULE_VECTOR
    jmp scheduler_irq_entry

ENTRY(scheduler_yield_interrupt)
    pushq $0
    pushq $SCHEDULER_YIELD_VECTOR
    jmp scheduler_irq_entry

ENTRY(sb16_interr)
    pushq $0
    pushq %rax
    leaq sb16_handler(%rip), %rax
    xchgq %rax, (%rsp)
    jmp Err_Code

ENTRY(syscall_handler)
    cli
    cld
    swapgs

    movq %rax, %gs:CPU_SYSCALL_USER_RAX

    movq %gs:CPU_CURRENT_TASK, %rax
    movq %rsp, THREAD_SYSCALL_USER_RSP(%rax)
    movq THREAD_SYSCALL_STACK(%rax), %rsp
    subq $0x38, %rsp

    movq %gs:CPU_SYSCALL_USER_RAX, %rax
    pushq %rax

    movq %es, %rax
    pushq %rax
    movq %ds, %rax
    pushq %rax

    pushq %rbp
    pushq %rdi
    pushq %rsi
    pushq %rdx
    pushq %rcx
    pushq %rbx
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    // This stack belongs to the syscall until it returns, even if it sleeps
    // and the scheduler temporarily runs another task or nested IRQ handler.
    movq %rsp, %r12
    subq $FPU_CONTEXT_BYTES, %rsp
    andq $-FPU_CONTEXT_ALIGNMENT, %rsp
    movq %rsp, %rdi
    call save_fpu_context

    movq %r12, %rdi
    movq %gs:CPU_CURRENT_TASK, %rax
    movq THREAD_SYSCALL_USER_RSP(%rax), %rsi
    // Keep the CPU pointer in KGSBASE in all preemptible code, just as on
    // IRQ entry. Only the masked entry/return stubs dereference CPU-local GS.
    swapgs
    call c_syscall_handler
    // Slow syscalls may enable IRQs after the entry image is complete. Mask
    // them again before restoring user FPU state and touching return scratch.
    cli
    swapgs
    lfence
    movq %rsp, %rdi
    call restore_fpu_context
    movq %r12, %rsp

ENTRY(ret_from_syscall)
    cli
    movq RIP(%rsp), %rcx
    movq RFLAGS(%rsp), %r11
    // Signal return can restore RCX/R11 values unrelated to RIP/RFLAGS.
    // SYSRET would overwrite those live registers in resumed JIT code.
    cmpq RCX(%rsp), %rcx
    jne .Lsyscall_full_return
    cmpq R11(%rsp), %r11
    jne .Lsyscall_full_return
    testq $0x10100, %r11           // RF/TF also require the full return path.
    jne .Lsyscall_full_return
.Lsyscall_fast_return:
    // Signal delivery and sigreturn may replace the saved user stack.
    movq OLD_RSP(%rsp), %rax
    movq %rax, %gs:CPU_SYSCALL_USER_RSP

    movq R15(%rsp), %r15
    movq R14(%rsp), %r14
    movq R13(%rsp), %r13
    movq R12(%rsp), %r12
    movq R9(%rsp), %r9
    movq R8(%rsp), %r8
    movq RBX(%rsp), %rbx
    movq RDX(%rsp), %rdx
    movq RSI(%rsp), %rsi
    movq RDI(%rsp), %rdi
    movq RBP(%rsp), %rbp

    movq DS(%rsp), %rax
    movq %rax, %ds
    movq ES(%rsp), %rax
    movq %rax, %es

    movq R10(%rsp), %r10
    movq RAX(%rsp), %rax
    movq %gs:CPU_SYSCALL_USER_RSP, %rsp
    swapgs
    sysretq

.Lsyscall_full_return:
    // Match SELECTOR_USER_CS/DS from pctable/gdt.h. Legacy native signal
    // frames must never introduce privileged selectors through this path.
    cmpq $0x23, CS(%rsp)
    jne .Lsyscall_fast_return
    cmpq $0x1b, OLDSS(%rsp)
    jne .Lsyscall_fast_return
    andq $0x250dd5, RFLAGS(%rsp)
    orq $0x202, RFLAGS(%rsp)
    swapgs
    jmp Restore_all
