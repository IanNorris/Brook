/* Brook kernel linker script - high virtual address */
ENTRY(KernelMain)

/* Segments are named so their permissions are stated here, not inferred from
   section flags: .got is writable by section flags but the static link fills
   it with constants, so it belongs in the read-only segment (task #21). */
PHDRS
{
    text   PT_LOAD FLAGS(5);      /* R X */
    rodata PT_LOAD FLAGS(4);      /* R */
    data   PT_LOAD FLAGS(6);      /* R W */
    stack  PT_GNU_STACK FLAGS(6); /* R W, no X: marks the stack non-executable */
}

SECTIONS
{
    . = 0xFFFFFFFF80000000;

    .text : {
        __text_start = .;
        *(.text .text.*)
        __text_end = .;
    } :text

    .rodata : ALIGN(4096) {
        __kernel_ro_start = .;
        *(.rodata .rodata.*)
    } :rodata

    /* Kernel symbol export table — bounded by __start/__stop for KsymLookup. */
    .ksymtab : ALIGN(8) {
        __start_ksymtab = .;
        KEEP(*(.ksymtab))
        __stop_ksymtab = .;
    } :rodata

    /* Rust: the prebuilt core for x86_64-unknown-none is PIC, so its code
       reaches statics through GOTPCREL. In this static link the GOT holds
       link-time constants and is never written, so it stays inside the
       read-only range, which the running-pair check also hashes. See
       scripts/check_kernel_segments.py. */
    .got : ALIGN(8) {
        *(.got) *(.got.plt)
    } :rodata
    __kernel_ro_end = .;

    .data : ALIGN(4096) {
        __kernel_writable_start = .;
        *(.data .data.*)
    } :data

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

    /* Unwind tables are dropped. The kernel never unwinds: Rust is built
       with panic=abort, nothing in the kernel reads .eh_frame, and kernel
       backtraces walk frame pointers. C++ is compiled without unwind tables
       (-fno-asynchronous-unwind-tables, -fno-exceptions) and Rust code with
       -C force-unwind-tables=no; the one source left is rustc's
       #[global_allocator] shim, whose functions rustc does not mark nounwind.
       The objects audit (scripts/check_rust_objects.py) checks the Rust
       archive before this discard and accepts .eh_frame only in that shim
       object. The rule is not limited to libbrook_kernel.a because ld.lld
       ignores file patterns for .eh_frame in /DISCARD/ (an archive-qualified
       pattern kept the shim's tables, and EXCLUDE_FILE did not keep a C
       object's), so a narrower rule would silently do nothing. */
    /DISCARD/ : {
        *(.eh_frame .eh_frame_hdr)
    }

    /* Host build metadata. Keep it outside the loaded kernel image. */
    .brook_capabilities 0 (INFO) : {
        KEEP(*(.brook_capabilities))
    }
}
