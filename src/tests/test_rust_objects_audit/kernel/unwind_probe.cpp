// A C++ kernel object built with unwind tables (the test compiles it with
// -fasynchronous-unwind-tables): the audit must reject it even though
// linker.ld discards its .eh_frame from the image.
extern "C" int fixture_unwind_probe(int value)
{
    return value * 3;
}
