/* A C object built with unwind tables (the test compiles it with
   -fasynchronous-unwind-tables): the audit must reject it even though
   linker.ld would discard its .eh_frame. */
int fixture_unwind_probe(int value)
{
    return value * 3;
}
