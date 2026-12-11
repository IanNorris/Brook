/* Brook kernel linker script - high virtual address */
ENTRY(KernelMain)

SECTIONS
{
    . = 0xFFFFFFFF80000000;

    .text : {
        __text_start = .;
        *(.text .text.*)
        __text_end = .;
    }

    .rodata : ALIGN(4096) {
        __kernel_ro_start = .;
        *(.rodata .rodata.*)
    }

    /* Kernel symbol export table — bounded by __start/__stop for KsymLookup. */
    .ksymtab : ALIGN(8) {
        __start_ksymtab = .;
        KEEP(*(.ksymtab))
        __stop_ksymtab = .;
        __kernel_ro_end = .;
    }

    .data : ALIGN(4096) {
        __kernel_writable_start = .;
        *(.data .data.*)
    }

    /* Syscall dispatch table — its own page so we can mark it
       read-only after SyscallTableInit. Bounded by start/stop
       symbols so the runtime knows the exact page range. */
    .syscall_table : ALIGN(4096) {
        __syscall_table_start = .;
        KEEP(*(.syscall_table))
        . = ALIGN(4096);
        __syscall_table_end = .;
    }

    .bss : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    }

    . = ALIGN(4096);
    __kernel_end = .;

    /* Host build metadata. Keep it outside the loaded kernel image. */
    .brook_capabilities 0 (INFO) : {
        KEEP(*(.brook_capabilities))
    }
}
