// runtime.cpp -- Compiler runtime builtins for freestanding kernel.
//
// The compiler generates implicit calls to memset/memcpy/memmove for
// struct initialization, large copies, etc.  In a freestanding environment
// we must provide them as linkable symbols.
//
// We use x86 `rep movsb` / `rep stosb` which modern CPUs (Ivy Bridge+)
// microcode into wide-store loops via ERMS (Enhanced REP MOVSB/STOSB).
// This beats hand-rolled qword loops by 2-5× for large copies and works
// regardless of alignment.  QEMU KVM passes through the host CPU's ERMS;
// QEMU TCG still benefits since rep movsb is a single instruction the
// translator can optimize.

#include <stdint.h>
#include <stddef.h>

extern "C" void* memset(void* s, int c, size_t n)
{
    void* ret = s;
    asm volatile("rep stosb"
                 : "+D"(s), "+c"(n)
                 : "a"(static_cast<unsigned char>(c))
                 : "memory");
    return ret;
}

extern "C" void* memcpy(void* __restrict__ dst, const void* __restrict__ src, size_t n)
{
    void* ret = dst;
    asm volatile("rep movsb"
                 : "+D"(dst), "+S"(src), "+c"(n)
                 :
                 : "memory");
    return ret;
}

extern "C" void* memmove(void* dst, const void* src, size_t n)
{
    auto* d = static_cast<unsigned char*>(dst);
    auto* s = static_cast<const unsigned char*>(src);
    if (d < s) {
        asm volatile("rep movsb"
                     : "+D"(d), "+S"(s), "+c"(n)
                     :
                     : "memory");
    } else if (d > s) {
        // Backward copy: point to last byte, set direction flag
        d += n - 1;
        s += n - 1;
        asm volatile("std; rep movsb; cld"
                     : "+D"(d), "+S"(s), "+c"(n)
                     :
                     : "memory");
    }
    return dst;
}

// Linkable memcmp, bcmp and strlen for code that calls them by symbol: Rust
// slice comparison lowers to memcmp/bcmp, and compiler_builtins would
// otherwise provide them. One kernel provider for every mem* symbol keeps the
// behaviour and the audit simple (scripts/check_rust_objects.py enforces it).
// C++ keeps using the static inline versions in string.h, which this file
// must not include: they would clash with these definitions.
extern "C" int memcmp(const void* a, const void* b, size_t n)
{
    const auto* pa = static_cast<const unsigned char*>(a);
    const auto* pb = static_cast<const unsigned char*>(b);
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i])
            return pa[i] < pb[i] ? -1 : 1;
    }
    return 0;
}

// bcmp only reports equal (0) or different (non-zero); memcmp satisfies that.
extern "C" int bcmp(const void* a, const void* b, size_t n)
{
    return memcmp(a, b, n);
}

extern "C" size_t strlen(const char* s)
{
    const char* p = s;
    while (*p) ++p;
    return static_cast<size_t>(p - s);
}
