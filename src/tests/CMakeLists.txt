cmake_minimum_required(VERSION 3.25)
project(brook-tests C CXX)

if(NOT DEFINED BROOK_ROOT)
    set(BROOK_ROOT "${CMAKE_SOURCE_DIR}/../..")
endif()

set(SHARED_INCLUDE_DIRS
    "${BROOK_ROOT}/src/shared"
    "${BROOK_ROOT}/src/shared/inc_km"
    "${BROOK_ROOT}/src/tests/common"
    "${BROOK_ROOT}/src/rust_interface/generated"
)

# Helper function to add a test binary.
# Usage: add_brook_test(TEST_NAME [extra_source1 extra_source2 ...])
function(add_brook_test TEST_NAME)
    add_executable(${TEST_NAME}
        ${TEST_NAME}/main.cpp
        "${BROOK_ROOT}/src/shared/src_km/serial.cpp"
        "${BROOK_ROOT}/src/tests/common/panic.cpp"
        "${BROOK_ROOT}/src/kernel/src/runtime.cpp"
        ${ARGN}
    )
    target_include_directories(${TEST_NAME} PRIVATE
        ${SHARED_INCLUDE_DIRS}
        "${BROOK_ROOT}/src/kernel/src"
        "${BROOK_ROOT}/src/kernel/src/memory"
    )
    target_compile_options(${TEST_NAME} PRIVATE
        -Wall -Wextra -Werror -Wshadow -Wno-unused-parameter
        -mno-sse -mno-sse2 -mgeneral-regs-only -fno-builtin
    )
    set_target_properties(${TEST_NAME} PROPERTIES
        OUTPUT_NAME "${TEST_NAME}"
        SUFFIX ".elf"
    )
    target_link_options(${TEST_NAME} PRIVATE
        -T "${BROOK_ROOT}/src/kernel/linker.ld"
        -nostdlib -static -z max-page-size=0x1000
    )
endfunction()

add_brook_test(test_memory_map)
add_brook_test(test_pmm
    "${BROOK_ROOT}/src/kernel/src/memory/physical_memory.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/virtual_memory.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/heap.cpp"
)
add_brook_test(test_vmm
    "${BROOK_ROOT}/src/kernel/src/memory/physical_memory.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/virtual_memory.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/heap.cpp"
)
add_brook_test(test_heap
    "${BROOK_ROOT}/src/kernel/src/memory/physical_memory.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/virtual_memory.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/heap.cpp"
)

# BRO-179: the PMM quarantine drain thread references scheduler/apic symbols
# (KernelThreadCreate, SchedulerSleepMs, TlbFlushAllCpusBarrier) that host
# tests don't link. BROOK_HOST_TEST compiles it out and defaults quarantine off.
# Standalone tests still execute real CR3/direct-map/IRQ operations inside QEMU.
target_compile_definitions(test_pmm  PRIVATE BROOK_HOST_TEST BROOK_STANDALONE_TEST)
target_compile_definitions(test_vmm  PRIVATE BROOK_HOST_TEST BROOK_STANDALONE_TEST)
target_compile_definitions(test_heap PRIVATE BROOK_HOST_TEST BROOK_STANDALONE_TEST)
foreach(target test_pmm test_vmm test_heap)
    target_sources(${target} PRIVATE "${BROOK_ROOT}/src/tests/common/standalone_dependencies.cpp")
endforeach()

add_brook_test(test_string)

add_brook_test(test_device_registry
    "${BROOK_ROOT}/src/kernel/src/device.cpp"
    "${BROOK_ROOT}/src/tests/common/standalone_dependencies.cpp"
)

# FatFS build-directory copy for tests (same approach as kernel — see kernel CMakeLists)
set(FATFS_SRC_DIR "${BROOK_ROOT}/src/third_party/fatfs/source")
set(FATFS_TEST_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/fatfs")
include("${BROOK_ROOT}/cmake/PrepareFatFs.cmake")
brook_prepare_fatfs("${FATFS_TEST_BUILD_DIR}")

add_brook_test(test_vfs
    "${BROOK_ROOT}/src/kernel/src/vfs.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/file_object.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/mapping_pin_registry.cpp"
    "${BROOK_ROOT}/src/kernel/src/fatfs_glue.cpp"
    "${BROOK_ROOT}/src/kernel/src/device.cpp"
    "${BROOK_ROOT}/src/kernel/src/ramdisk.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/heap.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/physical_memory.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/virtual_memory.cpp"
    "${BROOK_ROOT}/src/kernel/src/sync/kmutex.cpp"
    "${BROOK_ROOT}/src/kernel/src/sync/krwlock.cpp"
)
target_include_directories(test_vfs PRIVATE
    "${FATFS_TEST_BUILD_DIR}"
)
target_compile_definitions(test_vfs PRIVATE BROOK_HOST_TEST BROOK_STANDALONE_TEST)
target_sources(test_vfs PRIVATE "${BROOK_ROOT}/src/tests/common/standalone_dependencies.cpp")
set(VFS_TEST_FAT_IMAGE "${CMAKE_CURRENT_BINARY_DIR}/vfs_test_image.cpp")
add_custom_command(OUTPUT "${VFS_TEST_FAT_IMAGE}"
    COMMAND python3 "${BROOK_ROOT}/scripts/make_fat_image.py" "${VFS_TEST_FAT_IMAGE}" 360
    DEPENDS "${BROOK_ROOT}/scripts/make_fat_image.py" VERBATIM)
target_sources(test_vfs PRIVATE
    "${BROOK_ROOT}/src/kernel/src/fatfs_vfs.cpp" "${VFS_TEST_FAT_IMAGE}"
    "${BROOK_ROOT}/src/kernel/src/fs_context.cpp"
    "${FATFS_TEST_BUILD_DIR}/ff.c"
    "${FATFS_TEST_BUILD_DIR}/ffunicode.c"
)
set_source_files_properties(
    "${FATFS_TEST_BUILD_DIR}/ff.c"
    "${FATFS_TEST_BUILD_DIR}/ffunicode.c"
    TARGET_DIRECTORY test_vfs
    PROPERTIES COMPILE_OPTIONS
        "-Wno-unused-parameter;-Wno-unused-function;-Wno-sign-compare;-Wno-implicit-fallthrough;-Wno-unused-variable"
)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE BOOL "" FORCE)
