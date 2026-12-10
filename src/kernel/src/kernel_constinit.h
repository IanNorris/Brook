#pragma once
// Kernel globals must be constant-initialized: the kernel never runs
// .init_array, so a dynamically initialized global silently stays zero
// (Dell d2ea6990: the -Os kernel left g_synGesture's touch thresholds at 0 and
// every touchpad packet was classed as a palm). BROOK_CONSTINIT turns a global
// that would need a static constructor into a compile error; the post-link
// check scripts/check_kernel_init_array.py rejects any that slip through.
// Aggregates: write `BROOK_CONSTINIT T g{};` (value-initialized members).
#if defined(__clang__)
#define BROOK_CONSTINIT [[clang::require_constant_initialization]]
#elif defined(__GNUC__) && __GNUC__ >= 10
#define BROOK_CONSTINIT __constinit
#else
#define BROOK_CONSTINIT
#endif
