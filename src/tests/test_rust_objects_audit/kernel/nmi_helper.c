/* A static function with the same name as one in handlers.c. Only this one
 * calls Rust; it is reached from the NMI handler through NmiHelper. The audit
 * must key functions by address, not by name, to see the path. */
unsigned brook_rust_fixture_probe(unsigned seed);

__attribute__((noinline)) static void SharedName(void)
{
    (void)brook_rust_fixture_probe(3);
    __asm__ volatile("" ::: "memory");
}

__attribute__((noinline)) void NmiHelper(void)
{
    SharedName();
    __asm__ volatile("" ::: "memory");
}
