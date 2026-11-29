// context_switch.S — Low-level context switch for Brook OS scheduler.
//
// void context_switch(SavedContext* old, SavedContext* new,
//                     FxsaveArea* oldFx, FxsaveArea* newFx,
//                     volatile int32_t* oldRunningOnCpu);
//
// Saves callee-saved registers + x87/SSE/AVX state into old/oldFx,
// restores from new/newFx.
// If old->cr3 != new->cr3, writes CR3 to switch page tables.
// Sets IA32_FS_BASE MSR from new->fsBase for TLS.
//
// SavedContext layout (must match process.h):
//   offset  0: r15
//   offset  8: r14
//   offset 16: r13
//   offset 24: r12
//   offset 32: rbx
//   offset 40: rbp
//   offset 48: rsp
//   offset 56: rip
//   offset 64: rflags
//   offset 72: cr3
//   offset 80: fsBase
//   offset 88: gsBase (user GS, inactive while kernel GS is active)

.text
.global context_switch
.type context_switch, @function

context_switch:
    // RDI = old SavedContext*, RSI = new SavedContext*
    // RDX = old FxsaveArea*,  RCX = new FxsaveArea*
    // R8  = &oldProc->runningOnCpu; released only after leaving the old stack

    // --- Save x87/SSE/AVX state first (before any vector clobber) ---
    movq %rdx, %r9
    movl $0x7, %eax              // XCR0 mask: x87 | SSE | AVX
    xorl %edx, %edx
    xsave64 (%r9)

    // --- Save callee-saved GPRs ---
    movq %r15,  0(%rdi)
    movq %r14,  8(%rdi)
    movq %r13, 16(%rdi)
    movq %r12, 24(%rdi)
    movq %rbx, 32(%rdi)
    movq %rbp, 40(%rdi)

    // Save stack pointer
    movq %rsp, 48(%rdi)

    // Save resume address
    leaq .Lresume(%rip), %rax
    movq %rax, 56(%rdi)

    // Save RFLAGS
    pushfq
    popq %rax
    movq %rax, 64(%rdi)

    // Save CR3
    movq %cr3, %rax
    movq %rax, 72(%rdi)

    // Save FS base (IA32_FS_BASE = 0xC0000100) — must happen before
    // we clobber RCX/RDX. Keep newFx in R10; R8 still points at
    // oldProc->runningOnCpu.
    movq %rcx, %r10             // stash new FxsaveArea*
    movl $0xC0000100, %ecx
    rdmsr
    movl %eax, %ecx
    shlq $32, %rdx
    orq  %rcx, %rdx
    movq %rdx, 80(%rdi)         // old->fsBase

    // The kernel's active GS remains the CPU-local KernelCpuEnv. SWAPGS
    // parked the interrupted thread's user GS in IA32_KERNEL_GS_BASE.
    movl $0xC0000102, %ecx
    rdmsr
    movl %eax, %ecx
    shlq $32, %rdx
    orq %rcx, %rdx
    movq %rdx, 88(%rdi)

#ifdef BROOK_IA32_ENTRY
    // Install the incoming CPU-local GDT slots and reload selectors after
    // saving both outgoing bases. The three pushes also align the C call.
    pushq %r8
    pushq %r10
    pushq %rsi
    call Ia32SwitchTls
    popq %rsi
    popq %r10
    popq %r8
#endif

    // --- Restore new context ---

    // Switch CR3 if different
    movq 72(%rsi), %rax
    movq %cr3, %rcx
    cmpq %rax, %rcx
    je .Lsame_cr3
    movq %rax, %cr3
.Lsame_cr3:

    // Set FS base (IA32_FS_BASE = 0xC0000100). Always, including zero: a
    // task whose base is 0 (ARCH_SET_FS 0, kernel threads) must not inherit
    // the previous task's FS. Bases are validated as canonical user
    // addresses at every entry (arch_prctl, clone), so wrmsr cannot #GP.
    movq 80(%rsi), %rax
    movl $0xC0000100, %ecx
    movq %rax, %rdx
    shrq $32, %rdx
    wrmsr

    // Always restore user GS, including zero; never migrate kernel GS.
    movq 88(%rsi), %rax
    movq %rax, %rdx
    shrq $32, %rdx
    movl $0xC0000102, %ecx
    wrmsr

    // Restore RFLAGS — but force a known-good kernel flag state. We clear IF
    // (bit 9) so a timer interrupt cannot fire in the middle of the register
    // restore (interrupts are re-enabled later by iretq or sti). We ALSO clear
    // TF (bit 8), NT (bit 14), DF (bit 10) and AC (bit 18): a resumed KERNEL
    // execution context must never carry these (BRO-207). NT is the critical one
    // — a context whose saved RFLAGS has NT=1 (e.g. leaked from user via SYSCALL,
    // whose FMASK historically did not clear NT) would, on resuming and later
    // executing a naked interrupt handler's IRETQ, fault #GP(0): IRETQ with
    // RFLAGS.NT=1 attempts an unsupported nested-task return. DF/AC are
    // normalized for the same reason (interrupt gates do not clear them, so
    // they can be inherited from a preempted user thread and propagate here).
    // TF (BRO-208): a saved RFLAGS with TF=1 (corruption, or a leaked user trap
    // flag) makes the resumed kernel thread single-step, raising a #DB on the
    // very next instruction — observed as a #DB in ReschedIpiHandler on the futex
    // resume path. Kernel code must never single-step, so force TF=0 here.
    // This does NOT affect the user RFLAGS of a context returning to ring 3 —
    // that is restored separately from the IRETQ frame, not from this popfq.
    movq 64(%rsi), %rax
    andq $~0x44700, %rax        // clear IF | TF | DF | NT | AC
    pushq %rax
    popfq

    // Restore callee-saved GPRs
    movq  0(%rsi), %r15
    movq  8(%rsi), %r14
    movq 16(%rsi), %r13
    movq 24(%rsi), %r12
    movq 32(%rsi), %rbx
    movq 40(%rsi), %rbp

    // Restore stack pointer
    movq 48(%rsi), %rsp

    // Release the old process only after its context is saved AND this CPU has
    // left its stack. In particular, the pushq/popfq above must precede this
    // store: a remote CPU can resume the old process as soon as it observes -1
    // and reuse that same stack slot. No old context, XSAVE area, or stack may
    // be accessed after publication. This aligned x86 store supplies release
    // ordering for the preceding context saves without a locked instruction.
    movl $-1, (%r8)

    // Restore x87/SSE/AVX state (R10 = new FxsaveArea*)
    movl $0x7, %eax              // XCR0 mask: x87 | SSE | AVX
    xorl %edx, %edx
    xrstor64 (%r10)

    // Validate saved RIP is a canonical kernel address before jumping.
    movq 56(%rsi), %rax
    movq %rax, %rcx
    shrq $47, %rcx
    cmpq $0x1FFFF, %rcx
    je .Lrip_ok
    // RIP is corrupted — halt.
    cli
    ud2
.Lrip_ok:
    // Jump to saved RIP
    jmpq *56(%rsi)

.Lresume:
    // Switched back to this context. C++ call frame is intact.
    ret

.size context_switch, . - context_switch
