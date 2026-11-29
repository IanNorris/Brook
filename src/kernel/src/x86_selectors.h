#pragma once

// Numeric forms are shared by C++ descriptors and assembly return frames.
#define BROOK_SEL_KERNEL_CODE 0x08
#define BROOK_SEL_KERNEL_DATA 0x10

#ifdef BROOK_IA32_ENTRY
#define BROOK_SEL_USER32_CODE 0x23
#define BROOK_SEL_USER_DATA 0x2b
#define BROOK_SEL_USER_CODE 0x33
#define BROOK_SEL_STAR_USER 0x20
#define BROOK_SEL_TSS 0x38
#else
#define BROOK_SEL_USER_DATA 0x23
#define BROOK_SEL_USER_CODE 0x2b
#define BROOK_SEL_STAR_USER 0x18
#define BROOK_SEL_TSS 0x30
#endif

#define BROOK_SEL_LITERAL_(value) #value
#define BROOK_SEL_LITERAL(value) BROOK_SEL_LITERAL_(value)
