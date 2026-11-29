// The two stubs are copied into an executable mapping below 4 GiB.
.text
.global ia32_call_blob
.type ia32_call_blob, @function
ia32_call_blob:
    pushq %rbx
    pushq %r12
    movq %rsp, %r12
    movq %rdx, %rsp
    pushq $0x23
    pushq %rdi
    lretq
.size ia32_call_blob, .-ia32_call_blob

.global ia32_probe_start, ia32_probe_end, ia32_probe_native
.code32
ia32_probe_start:
    movw $0x2b, %ax
    movw %ax, %ds
    movw %ax, %es
    movl $20, %eax                // i386 getpid
    int $0x80
    movl %eax, 0(%esi)
    movl $224, %eax               // i386 gettid is outside this checkpoint
    int $0x80
    movl %eax, 4(%esi)
    xorl %eax, %eax
    movw %cs, %ax
    movl %eax, 8(%esi)
    movw %ss, %ax
    movl %eax, 12(%esi)
    movl $1, 16(%esi)             // ready
1:  pause
    cmpl $0, 20(%esi)             // release
    jz 1b
    ljmpl *24(%esi)               // EIP and CS of the low native return
.code64
ia32_probe_native:
    movq %r12, %rsp
    popq %r12
    popq %rbx
    ret
ia32_probe_end:

.global ia32_tls_start, ia32_tls_end, ia32_tls_native
.code32
ia32_tls_start:
    movw $0x2b, %ax
    movw %ax, %ds
    movw %ax, %es
    movw 28(%esi), %ax
    movw %ax, %fs
    movw %ax, %gs

    // Give the timer a chance to preempt a subset of these calls in CS32.
    movl 52(%esi), %ecx
1:  pause
    decl %ecx
    jnz 1b

    movl $243, %eax
    movl %esi, %ebx
    int $0x80
    movl %eax, 56(%esi)
    movl %fs:0, %eax
    movl %eax, 16(%esi)
    movl %gs:0, %eax
    movl %eax, 20(%esi)

    // i386 get_thread_area copies the current slot into the packet.
    movl $244, %eax
    movl %esi, %ebx
    int $0x80
    movl %eax, 24(%esi)

    // Clearing the active stack descriptor must leave a valid IRET frame.
    movw $0x6b, %ax
    movw %ax, %ss
    movl $243, %eax
    leal 60(%esi), %ebx
    int $0x80
    movl %eax, 76(%esi)
    movw $0x2b, %ax
    movw %ax, %ss
    ljmpl *40(%esi)
.code64
ia32_tls_native:
    // Restore the native libc FS base and the C-caller's RBX/stack.
    movq 32(%rsi), %rsi
    movl $0x1002, %edi
    movl $158, %eax
    syscall
    movq %r12, %rsp
    popq %r12
    popq %rbx
    ret
ia32_tls_end:

.global ia32_signal_start, ia32_signal_end, ia32_signal_native, ia32_signal_ud2
.code32
ia32_signal_start:
    movw $0x2b, %ax
    movw %ax, %ds
    movw %ax, %es
    movw $0x63, %ax
    movw %ax, %fs
    movw %ax, %gs
    movd 24(%esi), %xmm0
    movl $0xaa55beef, %eax
ia32_signal_ud2:
    ud2
    movl %eax, 28(%esi)
    movl %fs:0, %eax
    movl %eax, 32(%esi)
    movl %gs:0, %eax
    movl %eax, 36(%esi)
    movd %xmm0, 40(%esi)
    pushfl
    popl %eax
    movl %eax, 44(%esi)
    movw %cs, %ax
    movw %ax, 48(%esi)
    movw %ss, %ax
    movw %ax, 50(%esi)
    ljmpl *16(%esi)
.code64
ia32_signal_native:
    movq %rsi, %r8
    movq 0(%r8), %rsi
    movl $0x1002, %edi
    movl $158, %eax
    syscall
    movq 8(%r8), %rsi
    movl $0x1001, %edi
    movl $158, %eax
    syscall
    movq %r12, %rsp
    popq %r12
    popq %rbx
    ret
ia32_signal_end:

.global ia32_sigreturn_from
.type ia32_sigreturn_from, @function
ia32_sigreturn_from:
    movq %rdi, %rsp
    movl $15, %eax
    syscall
    ud2
.size ia32_sigreturn_from, .-ia32_sigreturn_from

.global ia32_fault_start, ia32_fault_end
.code32
ia32_fault_start:
    ud2
ia32_fault_end:
.code64

.section .note.GNU-stack,"",@progbits
