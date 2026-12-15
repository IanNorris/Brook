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
    __asm__ volatile("" ::: "memory");
}

unsigned kernel_entry(void* destination, const void* source)
{
    ExceptionHandler2();
    ExceptionHandler8();
    SharedName();
    memcpy(destination, source, 16);
    memmove(destination, source, 16);
    memset(destination, 0, 16);
    return brook_rust_fixture_probe(1);
}
