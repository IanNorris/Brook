cmake_minimum_required(VERSION 3.25)
project(Brook NONE)
option(BROOK_MAPPING_TEST_HOOKS "Enable mapping fault barriers in test kernels only" OFF)
option(BROOK_IA32_ENTRY "Enable the mixed-mode IA-32 entry checkpoint" OFF)
option(BROOK_REGISTER_TEST_HOOKS "Enable controlled kernel register probes in test kernels only" OFF)
option(BROOK_USB_SEAL_TEST_HOOKS "Disposable QEMU USB-system seal write test (never use on hardware)" OFF)
option(BROOK_RUST_PANIC_TEST_HOOK "Kernel calls a Rust export that panics, to prove the Rust panic path (QEMU test kernels only)" OFF)
option(BROOK_SCHED_START_TEST_HOOKS "Force delayed-AP first-dispatch regression cases (test kernels only)" OFF)
set(BROOK_SMP_BOOT_TEST_STAGE "0" CACHE STRING "Test-only AP3 delay: 0 disabled, 1 trampoline, 2 private stack")
if(NOT BROOK_SMP_BOOT_TEST_STAGE MATCHES "^[012]$")
    message(FATAL_ERROR "BROOK_SMP_BOOT_TEST_STAGE must be 0, 1 or 2")
endif()

include(ExternalProject)

set(BROOK_ROOT ${CMAKE_SOURCE_DIR})
include("${BROOK_ROOT}/cmake/EevdfExperiment.cmake")
set(BROOK_BUILD_TYPE ${CMAKE_BUILD_TYPE})

if(NOT BROOK_BUILD_TYPE)
    set(BROOK_BUILD_TYPE "Debug")
endif()

# The checked-in C header for the Rust kernel crate must match its exports (task #22). Skipped
# outside nix-shell, where cbindgen is absent.
find_program(BROOK_CBINDGEN cbindgen)
# The pinned cargo from the dev shell wins over whatever is first on PATH, as in cmake/BrookRust.cmake;
# the header check runs cargo to read the crate metadata.
# Cached with FORCE like cmake/BrookRust.cmake: a build directory configured in the dev shell and
# reconfigured outside it must not quietly fall back to whichever cargo is on PATH.
if(DEFINED ENV{BROOK_CARGO} AND NOT "$ENV{BROOK_CARGO}" STREQUAL "")
    set(BROOK_CARGO "$ENV{BROOK_CARGO}" CACHE FILEPATH "Pinned cargo for the Rust header check" FORCE)
elseif(NOT BROOK_CARGO)
    find_program(BROOK_CARGO cargo)
endif()
if(BROOK_CARGO)
    message(STATUS "Rust header check cargo: ${BROOK_CARGO}")
endif()
if(BROOK_CBINDGEN AND BROOK_CARGO)
    add_custom_target(rust_interface_header_check ALL
        COMMAND "${CMAKE_COMMAND}" -E env "BROOK_CARGO=${BROOK_CARGO}" "BROOK_CBINDGEN=${BROOK_CBINDGEN}"
            "${BROOK_ROOT}/scripts/check_rust_interface_header.sh"
        COMMENT "Checking src/rust_interface/generated/brook_rust.h"
        VERBATIM)
endif()

# Bootloader - UEFI PE/COFF target
ExternalProject_Add(bootloader
    SOURCE_DIR  ${BROOK_ROOT}/src/bootloader
    BINARY_DIR  ${CMAKE_BINARY_DIR}/bootloader
    CMAKE_ARGS
        -DCMAKE_TOOLCHAIN_FILE=${BROOK_ROOT}/cmake/toolchains/uefi-x86_64-clang.cmake
        -DCMAKE_BUILD_TYPE=${BROOK_BUILD_TYPE}
        -DBROOK_ROOT=${BROOK_ROOT}
    BUILD_ALWAYS  TRUE
    INSTALL_COMMAND ""
)

# Kernel - bare metal ELF target
ExternalProject_Add(kernel
    SOURCE_DIR  ${BROOK_ROOT}/src/kernel
    BINARY_DIR  ${CMAKE_BINARY_DIR}/kernel
    CMAKE_ARGS
        -DCMAKE_TOOLCHAIN_FILE=${BROOK_ROOT}/cmake/toolchains/kernel-x86_64-clang.cmake
        -DCMAKE_BUILD_TYPE=${BROOK_BUILD_TYPE}
        -DBROOK_ROOT=${BROOK_ROOT}
        -DBROOK_MAPPING_TEST_HOOKS=${BROOK_MAPPING_TEST_HOOKS}
        -DBROOK_REGISTER_TEST_HOOKS=${BROOK_REGISTER_TEST_HOOKS}
        -DBROOK_USB_SEAL_TEST_HOOKS=${BROOK_USB_SEAL_TEST_HOOKS}
        -DBROOK_IA32_ENTRY=${BROOK_IA32_ENTRY}
        -DBROOK_SCHED_START_TEST_HOOKS=${BROOK_SCHED_START_TEST_HOOKS}
        -DBROOK_RUST_PANIC_TEST_HOOK=${BROOK_RUST_PANIC_TEST_HOOK}
        -DBROOK_SMP_BOOT_TEST_STAGE=${BROOK_SMP_BOOT_TEST_STAGE}
        -DBROOK_EEVDF_NORMAL_REQUEST_NS=${BROOK_EEVDF_NORMAL_REQUEST_NS}
    BUILD_ALWAYS  TRUE
    INSTALL_COMMAND ""
)

# Tests - use same kernel toolchain
ExternalProject_Add(tests
    SOURCE_DIR  ${BROOK_ROOT}/src/tests
    BINARY_DIR  ${CMAKE_BINARY_DIR}/tests
    CMAKE_ARGS
        -DCMAKE_TOOLCHAIN_FILE=${BROOK_ROOT}/cmake/toolchains/kernel-x86_64-clang.cmake
        -DCMAKE_BUILD_TYPE=${BROOK_BUILD_TYPE}
        -DBROOK_ROOT=${BROOK_ROOT}
    BUILD_ALWAYS  TRUE
    INSTALL_COMMAND ""
    DEPENDS kernel
)

# Host-native tests are built separately (see scripts/build.sh).
# They require a working host C++ compiler with pthreads support.
