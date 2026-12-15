# Post-link kernel size report and guard (see BROOK_KERNEL_SIZE_LIMIT).
file(SIZE "${KERNEL_ELF}" size)
math(EXPR mib_x100 "${size} * 100 / 1048576")
math(EXPR whole "${mib_x100} / 100")
math(EXPR frac "${mib_x100} % 100")
if(frac LESS 10)
    set(frac "0${frac}")
endif()
if(LIMIT GREATER 0)
    math(EXPR headroom "${LIMIT} - ${size}")
    message(STATUS "kernel size: ${size} B (${whole}.${frac} MiB), limit ${LIMIT} B, headroom ${headroom} B")
    if(size GREATER LIMIT)
        message(FATAL_ERROR "kernel size ${size} B exceeds BROOK_KERNEL_SIZE_LIMIT ${LIMIT} B")
    endif()
else()
    message(STATUS "kernel size: ${size} B (${whole}.${frac} MiB), no limit")
endif()

# The Rust archive's size is not the kernel's share (the link pulls only the
# referenced members, and --gc-sections trims those); it is printed so a jump
# in what Cargo produces is visible next to the guard.
if(RUST_ARCHIVE AND EXISTS "${RUST_ARCHIVE}")
    file(SIZE "${RUST_ARCHIVE}" rust_size)
    message(STATUS "rust archive: ${rust_size} B (${RUST_ARCHIVE})")
endif()
