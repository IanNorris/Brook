/* Stand-in kernel for the BROOK.elf checks: IST handler entry points and an entry. */
unsigned brook_rust_fixture_probe(unsigned seed);
void* memcpy(void* destination, const void* source, unsigned long count);
void* memset(void* destination, int value, unsigned long count);
void* memmove(void* destination, const void* source, unsigned long count);

void NmiHelper(void);

/* Same name as the Rust-calling static in nmi_helper.c; this one is harmless. */
__attribute__((noinline)) static void SharedName(void)
{
    __asm__ volatile("" ::: "memory");
}

__attribute__((noinline)) void ExceptionHandler2(void)
{
#ifdef NMI_CALLS_HELPER
    NmiHelper();
#endif
#ifdef NMI_CALLS_RUST
    (void)brook_rust_fixture_probe(2);
#endif
    __asm__ volatile("" ::: "memory");
}

__attribute__((noinline)) void ExceptionHandler8(void)
{
#ifdef DF_CALLS_RUST
    (void)brook_rust_fixture_probe(8);
#endif
    __asm__ volatile("" ::: "memory");
}

/* The live NMI handler: assembly that calls C, as in smp.cpp. */
void (*volatile g_nmiHook)(void);
void PanicNmiHandlerAsm(void);

__attribute__((noinline)) void BrookRuntimeNmi(void)
{
#ifdef LIVE_NMI_CALLS_RUST
    (void)brook_rust_fixture_probe(4);
#endif
#ifdef LIVE_NMI_CALLS_POINTER
    g_nmiHook();
#endif
    __asm__ volatile("" ::: "memory");
}

__asm__(".text\n"
        /* No .type and .size: the audit cannot search it. */
        "UnsizedNmiHelper:\n"
        "    ret\n"
        ".global PanicNmiHandlerAsm\n"
        ".type PanicNmiHandlerAsm,@function\n"
        "PanicNmiHandlerAsm:\n"
        "    call BrookRuntimeNmi\n"
        "    call NmiSwitch\n"
#ifdef LIVE_NMI_CALLS_TABLE
        "    call NmiTableCall\n"
#endif
#ifdef LIVE_NMI_CALLS_UNSIZED
        "    call UnsizedNmiHelper\n"
#endif
        "    iretq\n"
        ".size PanicNmiHandlerAsm,.-PanicNmiHandlerAsm\n"
        /* The two forms clang gives a switch: the audit must not take them for calls. */
        ".type NmiSwitch,@function\n"
        "NmiSwitch:\n"
        "    testl %edi, %edi\n"
        "    je 1f\n"
        "    jmp *NmiSwitchTable(,%rax,8)\n"
        "1:  movq NmiSwitchTable(,%rax,8), %rax\n"
        "    jmp *%rax\n"
        "2:  ret\n"
        ".size NmiSwitch,.-NmiSwitch\n"
        /* A tail call through a table of functions, which looks like a switch. */
        ".type NmiTableCall,@function\n"
        "NmiTableCall:\n"
        "    jmp *NmiFunctionTable(,%rax,8)\n"
        ".size NmiTableCall,.-NmiTableCall\n"
        ".section .rodata.nmi,\"a\"\n"
        "NmiSwitchTable: .quad 2b\n"
        "NmiFunctionTable: .quad brook_rust_fixture_probe\n"
        ".text\n");

/* #MC: writes through function pointers, as FaultGuardMachineCheck does. */
__attribute__((noinline)) void ExcPutsRaw(const char* text)
{
    __asm__ volatile("" :: "r"(text) : "memory");
}

__attribute__((noinline)) void ExcPutHex(unsigned long value)
{
#ifdef MC_CALLBACK_CALLS_RUST
    (void)brook_rust_fixture_probe(18);
#endif
    __asm__ volatile("" :: "r"(value) : "memory");
}

__attribute__((noinline)) void FaultGuardMachineCheck(void (*put)(const char*), void (*hex)(unsigned long))
{
    /* Hide the values, or the compiler turns the calls into direct ones. */
    __asm__ volatile("" : "+r"(put), "+r"(hex));
    put("");
    hex(0);
    __asm__ volatile("" ::: "memory");
}

__attribute__((noinline)) void ExceptionHandler18(void)
{
#ifdef MC_CALLS_RUST
    (void)brook_rust_fixture_probe(18);
#endif
    FaultGuardMachineCheck(ExcPutsRaw, ExcPutHex);
    __asm__ volatile("" ::: "memory");
}

/* Installs the live NMI handler in the real kernel. */
__attribute__((noinline)) void SmpInit(void)
{
    PanicNmiHandlerAsm();
    __asm__ volatile("" ::: "memory");
}

unsigned kernel_entry(void* destination, const void* source)
{
    ExceptionHandler2();
    ExceptionHandler8();
    SmpInit();
    ExceptionHandler18();
    SharedName();
    memcpy(destination, source, 16);
    memmove(destination, source, 16);
    memset(destination, 0, 16);
    return brook_rust_fixture_probe(1);
}
