cmake_minimum_required(VERSION 3.25)
project(brook-bootloader C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT DEFINED BROOK_ROOT)
    set(BROOK_ROOT "${CMAKE_SOURCE_DIR}/../..")
endif()

set(UEFI_INCLUDE_DIRS
    "${BROOK_ROOT}/vendor/uefi-headers/Include"
    "${BROOK_ROOT}/vendor/uefi-headers/Include/X64"
)

set(SHARED_INCLUDE_DIRS
    "${BROOK_ROOT}/src/shared"
    "${BROOK_ROOT}/src/shared/inc_km"
)

find_program(BOOT_PYTHON python3 REQUIRED)
set(BOOT_LOGO_HEADER "${CMAKE_CURRENT_BINARY_DIR}/brook_boot_logo_data.h")
add_custom_command(OUTPUT "${BOOT_LOGO_HEADER}"
    COMMAND ${BOOT_PYTHON} "${BROOK_ROOT}/scripts/bake_logo.py"
            "${BROOK_ROOT}/data/branding/brook-mark.png" "${BOOT_LOGO_HEADER}" 300
    DEPENDS "${BROOK_ROOT}/scripts/bake_logo.py" "${BROOK_ROOT}/data/branding/brook-mark.png"
    VERBATIM)
add_executable(bootloader
    "${BOOT_LOGO_HEADER}"
    src/main.cpp
    src/config.cpp
    src/console.cpp
    src/graphics.cpp
    src/memory.cpp
    src/acpi.cpp
    src/update_slots.cpp
    src/stick_sets.cpp
    src/boot_catalog_load.cpp
    src/loader_breadcrumb.cpp
    src/recovery_firmware_reader.cpp
    src/recovery_firmware_discovery.cpp
    src/fs.cpp
    src/elf_loader.cpp
    src/boot_payload.cpp
    src/paging.cpp
    src/runtime.cpp
)

# Configured loaders trust one build-time public key for compressed artifacts.
# Raw payloads and the ordinary default-configured loader remain supported.
set(BROOK_BOOT_COMPRESSION_KEY "" CACHE STRING "Ed25519 boot compression public key (hex)")
set(BROOK_BOOT_ENCRYPTION_KEY "" CACHE STRING "Ed25519 RTX boot-encryption public key (hex)")
set(BROOK_BOOT_ENCRYPTION_MIN_VERSION "" CACHE STRING "Lowest authorized RTX encryption security version")
set(BROOK_BOOT_ENCRYPTION_VOLUME_V1 "" CACHE STRING "136 hex digits pinning one GPT and BRKVOL1 volume")
if(NOT BROOK_BOOT_ENCRYPTION_KEY STREQUAL "" OR NOT BROOK_BOOT_ENCRYPTION_MIN_VERSION STREQUAL "")
    string(LENGTH "${BROOK_BOOT_ENCRYPTION_KEY}" PIN_LENGTH)
    if(NOT PIN_LENGTH EQUAL 64 OR BROOK_BOOT_ENCRYPTION_KEY MATCHES "[^0-9a-f]" OR
       BROOK_BOOT_ENCRYPTION_KEY MATCHES "^0+$")
        message(FATAL_ERROR "Boot encryption key must contain 64 lowercase hex digits and be nonzero")
    endif()
    string(LENGTH "${BROOK_BOOT_ENCRYPTION_MIN_VERSION}" FLOOR_LENGTH)
    if(NOT BROOK_BOOT_ENCRYPTION_MIN_VERSION MATCHES "^[1-9][0-9]*$" OR FLOOR_LENGTH GREATER 10 OR
       BROOK_BOOT_ENCRYPTION_MIN_VERSION GREATER 4294967295)
        message(FATAL_ERROR "Boot encryption requires a security version floor of 1 through 4294967295")
    endif()
    set(BOOT_ENCRYPTION_VERIFIER "${BROOK_ROOT}/src/shared/update/boot_encryption_authority.cpp")
    set(BOOT_ENCRYPTION_CRYPT
        "${BROOK_ROOT}/src/shared/crypt/crypt_prims.c"
        "${BROOK_ROOT}/src/third_party/bearssl/aes_ct64.c"
        "${BROOK_ROOT}/src/third_party/bearssl/aes_ct64_enc.c"
        "${BROOK_ROOT}/src/third_party/bearssl/aes_ct64_dec.c"
        "${BROOK_ROOT}/src/third_party/bearssl/ghash_ctmul64.c")
    set(BOOT_ENCRYPTION_SOURCES src/boot_encryption.cpp src/boot_encryption_measurement.cpp src/boot_tcg2.c
        "${BOOT_ENCRYPTION_VERIFIER}")
    target_sources(bootloader PRIVATE ${BOOT_ENCRYPTION_SOURCES} ${BOOT_ENCRYPTION_CRYPT})
    add_compile_definitions(BROOK_BOOT_ENCRYPTION_KEY="${BROOK_BOOT_ENCRYPTION_KEY}"
        BROOK_BOOT_ENCRYPTION_MIN_VERSION=${BROOK_BOOT_ENCRYPTION_MIN_VERSION}u)
endif()

# Optional ENCBOOT.BIN v2 proof compiled into the loader (12 Dec): the RTX
# stick updater carries only its seven set files, so a root set has no way to
# ship ENCBOOT.BIN. The loader uses this proof only for the root set and only
# when no ENCBOOT.BIN file exists; it is verified exactly like the file.
set(BROOK_BOOT_ENCRYPTION_PROOF "" CACHE STRING "312 hex digits: one signed ENCBOOT.BIN v2 for the root set")
if(NOT BROOK_BOOT_ENCRYPTION_PROOF STREQUAL "")
    string(LENGTH "${BROOK_BOOT_ENCRYPTION_PROOF}" PROOF_LENGTH)
    if(NOT BROOK_BOOT_ENCRYPTION_KEY OR NOT PROOF_LENGTH EQUAL 312 OR
       BROOK_BOOT_ENCRYPTION_PROOF MATCHES "[^0-9a-f]")
        message(FATAL_ERROR "BROOK_BOOT_ENCRYPTION_PROOF needs the encryption key and 312 lowercase hex digits")
    endif()
    add_compile_definitions(BROOK_BOOT_ENCRYPTION_PROOF="${BROOK_BOOT_ENCRYPTION_PROOF}")
endif()
if(NOT BROOK_BOOT_ENCRYPTION_VOLUME_V1 STREQUAL "")
    string(LENGTH "${BROOK_BOOT_ENCRYPTION_VOLUME_V1}" VOLUME_PIN_LENGTH)
    if(NOT BROOK_BOOT_ENCRYPTION_KEY OR NOT VOLUME_PIN_LENGTH EQUAL 136 OR
       BROOK_BOOT_ENCRYPTION_VOLUME_V1 MATCHES "[^0-9a-f]")
        message(FATAL_ERROR "Boot volume unlock requires an authority and 136 lowercase hex identity digits")
    endif()
    set(BOOT_VOLUME_SOURCES
        src/boot_volume_unlock.cpp src/boot_volume_console.cpp
        "${BROOK_ROOT}/src/shared/crypt/brkvol.c"
        "${BROOK_ROOT}/src/kernel/src/tpm2/tpm2_client.cpp"
        "${BROOK_ROOT}/src/kernel/src/tpm2/tpm2_brkvol.cpp")
    target_sources(bootloader PRIVATE ${BOOT_VOLUME_SOURCES})
    set_source_files_properties(${BOOT_VOLUME_SOURCES} PROPERTIES COMPILE_OPTIONS "-mno-stack-arg-probe")
    if(DEFINED ENV{BROOK_CLANG_RESOURCE_DIR})
        set_property(SOURCE src/main.cpp APPEND PROPERTY COMPILE_OPTIONS "-resource-dir=$ENV{BROOK_CLANG_RESOURCE_DIR}")
    endif()
    add_compile_definitions(BROOK_BOOT_ENCRYPTION_VOLUME_V1="${BROOK_BOOT_ENCRYPTION_VOLUME_V1}")
endif()

if(BROOK_BOOT_COMPRESSION_KEY OR BROOK_BOOT_ENCRYPTION_KEY)
    set(CRYPTO "${BROOK_ROOT}/src/third_party/monocypher")
    target_sources(bootloader PRIVATE "${CRYPTO}/monocypher.c" "${CRYPTO}/monocypher-ed25519.c")
    include_directories("${CRYPTO}")
    set(BOOT_CRYPTO_OPTIONS -O2 -mno-stack-arg-probe -ffunction-sections)
    if(DEFINED ENV{BROOK_CLANG_RESOURCE_DIR})
        set(BOOT_CRYPTO_RESOURCE "-resource-dir=$ENV{BROOK_CLANG_RESOURCE_DIR}")
        list(APPEND BOOT_CRYPTO_OPTIONS "${BOOT_CRYPTO_RESOURCE}")
        set_property(SOURCE src/boot_payload.cpp ${BOOT_ENCRYPTION_SOURCES} ${BOOT_VOLUME_SOURCES} APPEND PROPERTY
            COMPILE_OPTIONS "${BOOT_CRYPTO_RESOURCE}")
    endif()
    set_source_files_properties("${CRYPTO}/monocypher.c" "${CRYPTO}/monocypher-ed25519.c" ${BOOT_ENCRYPTION_CRYPT}
        PROPERTIES COMPILE_OPTIONS "${BOOT_CRYPTO_OPTIONS}")
endif()

if(BROOK_BOOT_COMPRESSION_KEY)
    string(LENGTH "${BROOK_BOOT_COMPRESSION_KEY}" PIN_LENGTH)
    if(NOT PIN_LENGTH EQUAL 64 OR BROOK_BOOT_COMPRESSION_KEY MATCHES "[^0-9a-f]")
        message(FATAL_ERROR "Boot compression key must contain 64 lowercase hex digits")
    endif()
    set(LZ4 "${BROOK_ROOT}/src/third_party/lz4/lz4.c")
    target_sources(bootloader PRIVATE "${LZ4}")
    add_compile_definitions(BROOK_BOOT_COMPRESSION_KEY="${BROOK_BOOT_COMPRESSION_KEY}")
    set_source_files_properties("${LZ4}" PROPERTIES
        COMPILE_DEFINITIONS "LZ4_FREESTANDING=1;LZ4_memcpy=__builtin_memcpy;LZ4_memset=__builtin_memset;LZ4_memmove=__builtin_memmove")
    set_source_files_properties("${LZ4}" PROPERTIES COMPILE_OPTIONS "${BOOT_CRYPTO_OPTIONS}")
endif()

target_include_directories(bootloader PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}"
    ${UEFI_INCLUDE_DIRS}
    ${SHARED_INCLUDE_DIRS}
    src   # so files can include each other without path prefix
)

target_compile_options(bootloader PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wshadow
    -Wno-unused-parameter
)

set_target_properties(bootloader PROPERTIES
    OUTPUT_NAME "BOOTX64"
    SUFFIX      ".efi"
)

target_link_options(bootloader PRIVATE
    "/entry:EfiMain"
)

# Generic Dell lanes require a standalone release trust pin. The alternate
# EFI target has no legacy file selectors or raw-payload fallback.
set(BROOK_GENERIC_BOOT_PUBLIC_KEY "" CACHE STRING "Generic Dell release Ed25519 key (hex)")
if(NOT BROOK_GENERIC_BOOT_PUBLIC_KEY STREQUAL "")
    string(LENGTH "${BROOK_GENERIC_BOOT_PUBLIC_KEY}" GENERIC_KEY_LENGTH)
    if(NOT GENERIC_KEY_LENGTH EQUAL 64 OR
       BROOK_GENERIC_BOOT_PUBLIC_KEY MATCHES "[^0-9a-f]" OR
       BROOK_GENERIC_BOOT_PUBLIC_KEY MATCHES "^0+$")
        message(FATAL_ERROR "Generic boot requires a nonzero 64-digit lowercase hex release public key")
    endif()
    if(BROOK_BOOT_COMPRESSION_KEY)
        message(FATAL_ERROR "Configure the generic release pin separately from legacy compression")
    endif()
    get_target_property(GENERIC_SOURCES bootloader SOURCES)
    list(REMOVE_ITEM GENERIC_SOURCES src/config.cpp src/update_slots.cpp src/stick_sets.cpp
        src/boot_catalog_load.cpp src/loader_breadcrumb.cpp
        src/recovery_firmware_reader.cpp src/recovery_firmware_discovery.cpp)
    set(GENERIC_CRYPTO "${BROOK_ROOT}/src/third_party/monocypher")
    set(GENERIC_LZ4 "${BROOK_ROOT}/src/third_party/lz4/lz4.c")
    add_executable(bootloader_generic_dell ${GENERIC_SOURCES} src/generic_signed_boot.cpp
        "${GENERIC_CRYPTO}/monocypher.c" "${GENERIC_CRYPTO}/monocypher-ed25519.c" "${GENERIC_LZ4}")
    set_source_files_properties("${GENERIC_LZ4}" PROPERTIES
        COMPILE_DEFINITIONS "LZ4_FREESTANDING=1;LZ4_memcpy=__builtin_memcpy;LZ4_memset=__builtin_memset;LZ4_memmove=__builtin_memmove")
    target_include_directories(bootloader_generic_dell PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}" ${UEFI_INCLUDE_DIRS} ${SHARED_INCLUDE_DIRS} "${GENERIC_CRYPTO}" src)
    target_compile_options(bootloader_generic_dell PRIVATE
        -Wall -Wextra -Werror -Wshadow -Wno-unused-parameter -mno-stack-arg-probe)
    if(DEFINED ENV{BROOK_CLANG_RESOURCE_DIR})
        target_compile_options(bootloader_generic_dell PRIVATE "-resource-dir=$ENV{BROOK_CLANG_RESOURCE_DIR}")
    endif()
    target_compile_definitions(bootloader_generic_dell PRIVATE
        BROOK_GENERIC_BOOT_PUBLIC_KEY="${BROOK_GENERIC_BOOT_PUBLIC_KEY}"
        BROOK_BOOT_COMPRESSION_KEY="${BROOK_GENERIC_BOOT_PUBLIC_KEY}")
    target_link_options(bootloader_generic_dell PRIVATE "/entry:EfiMain")
    set_target_properties(bootloader_generic_dell PROPERTIES OUTPUT_NAME "BROOKGEN" SUFFIX ".efi")
endif()

# Separate one-time diagnostic: does not alter the regular or guarded target.
option(BROOK_BUILD_BOOT_INVENTORY "Build a boot-variable inventory loader" OFF)
if(BROOK_BUILD_BOOT_INVENTORY)
    include("${BROOK_ROOT}/cmake/BrookRust.cmake")
    option(BROOK_INVENTORY_PANIC_TEST "Force a Rust panic in the OVMF inventory fixture" OFF)
    set(inventory_features "")
    if(BROOK_INVENTORY_PANIC_TEST)
        list(APPEND inventory_features test-panic-hook)
    endif()
    file(REAL_PATH "${BROOK_ROOT}" inventory_root)
    brook_rust_staticlib(brook_loader CRATE brook_loader TRIPLE x86_64-unknown-uefi
        PROFILE loader-release FEATURES ${inventory_features}
        ENVIRONMENT "CARGO_ENCODED_RUSTFLAGS=--remap-path-prefix=${inventory_root}=/brook")
    find_program(inventory_cbindgen cbindgen REQUIRED)
    add_custom_target(inventory_header_check
        COMMAND ${inventory_cbindgen} --config loader/cbindgen.toml
            loader/src/exports/InventoryExports.rs -o "${CMAKE_CURRENT_BINARY_DIR}/brook_rust_loader.h"
        COMMAND ${CMAKE_COMMAND} -E compare_files "${CMAKE_CURRENT_BINARY_DIR}/brook_rust_loader.h"
            "${BROOK_ROOT}/src/rust_interface/generated/brook_rust_loader.h"
        WORKING_DIRECTORY "${BROOK_ROOT}/rust"
        VERBATIM)
    get_target_property(INVENTORY_SOURCES bootloader SOURCES)
    add_executable(bootloader_inventory ${INVENTORY_SOURCES} src/boot_variable_inventory.cpp)
    target_include_directories(bootloader_inventory PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" ${UEFI_INCLUDE_DIRS} ${SHARED_INCLUDE_DIRS} src)
    add_dependencies(bootloader_inventory inventory_header_check)
    target_link_libraries(bootloader_inventory PRIVATE brook_loader)
    target_compile_options(bootloader_inventory PRIVATE -Wall -Wextra -Werror -Wshadow -Wno-unused-parameter)
    target_compile_definitions(bootloader_inventory PRIVATE BROOK_EFI_BOOT_INVENTORY=1)
    target_link_options(bootloader_inventory PRIVATE "/entry:EfiMain")
    set_target_properties(bootloader_inventory PROPERTIES OUTPUT_NAME "BROOKINV" SUFFIX ".efi")
endif()

# Separate experimental binary: never replace the generic EFI target by
# enabling this build option. Deployment requires every firmware-reachable EFI
# entrypoint to be inventoried and migrated independently.
option(BROOK_GUARD_LEGACY_KERNEL_CAPACITY "Keep the old 8 MiB guarded kernel limit for fixture comparisons" OFF)
option(BROOK_BUILD_GUARDED_BOOTLOADER "Build a mandatory recovery-guard EFI variant" OFF)
option(BROOK_GUARD_CHECK_DATA "Experimental: select verified recovery for dirty or invalid data" OFF)
option(BROOK_GUARD_ALTERNATE_RECOVERY "Try independently staged RECOV2 before legacy recovery" OFF)
if(BROOK_GUARD_CHECK_DATA AND NOT BROOK_BUILD_GUARDED_BOOTLOADER)
    message(FATAL_ERROR "Data inspection requires the guarded bootloader")
endif()
if(BROOK_GUARD_ALTERNATE_RECOVERY AND NOT BROOK_BUILD_GUARDED_BOOTLOADER)
    message(FATAL_ERROR "Alternate recovery requires the guarded bootloader")
endif()
if(BROOK_BUILD_GUARDED_BOOTLOADER)
    set(BROOK_GUARD_IDENTITY "" CACHE STRING "96 lowercase hex digits: disk GUID, partition GUID, ext2 UUID (on-disk byte order)")
    string(LENGTH "${BROOK_GUARD_IDENTITY}" BROOK_GUARD_IDENTITY_LENGTH)
    if(NOT BROOK_GUARD_IDENTITY_LENGTH EQUAL 96 OR BROOK_GUARD_IDENTITY MATCHES "[^0-9a-f]")
        message(FATAL_ERROR "BROOK_GUARD_IDENTITY must contain exactly 96 lowercase hexadecimal digits")
    endif()
    get_target_property(BOOTLOADER_SOURCES bootloader SOURCES)
    add_executable(bootloader_guarded ${BOOTLOADER_SOURCES})
    target_include_directories(bootloader_guarded PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}" ${UEFI_INCLUDE_DIRS} ${SHARED_INCLUDE_DIRS} src)
    target_compile_options(bootloader_guarded PRIVATE
        -Wall -Wextra -Werror -Wshadow -Wno-unused-parameter)
    target_compile_definitions(bootloader_guarded PRIVATE BROOK_RECOVERY_GUARD_REQUIRED=1
        BROOK_GUARD_IDENTITY="${BROOK_GUARD_IDENTITY}")
    if(BROOK_GUARD_LEGACY_KERNEL_CAPACITY)
        target_compile_definitions(bootloader_guarded PRIVATE BROOK_UPDATE_KERNEL_MAX=BROOK_UPDATE_LEGACY_KERNEL_MAX)
    endif()
    if(BROOK_GUARD_ALTERNATE_RECOVERY)
        target_compile_definitions(bootloader_guarded PRIVATE BROOK_GUARD_ALTERNATE_RECOVERY=1)
    endif()
    if(BROOK_GUARD_CHECK_DATA)
        set(BROOK_GUARD_DATA_FIRST "" CACHE STRING "Expected data partition first LBA")
        set(BROOK_GUARD_DATA_SECTORS "" CACHE STRING "Expected data partition sector count")
        if(NOT BROOK_GUARD_DATA_FIRST MATCHES "^[1-9][0-9]*$" OR NOT BROOK_GUARD_DATA_SECTORS MATCHES "^[1-9][0-9]*$")
            message(FATAL_ERROR "Guarded data inspection requires positive decimal partition bounds")
        endif()
        target_compile_definitions(bootloader_guarded PRIVATE BROOK_GUARD_CHECK_DATA=1
            BROOK_GUARD_DATA_FIRST=${BROOK_GUARD_DATA_FIRST} BROOK_GUARD_DATA_SECTORS=${BROOK_GUARD_DATA_SECTORS})
    endif()
    target_link_options(bootloader_guarded PRIVATE "/entry:EfiMain")
    set_target_properties(bootloader_guarded PROPERTIES OUTPUT_NAME "BROOKGUARD" SUFFIX ".efi")
endif()

# Private QEMU-only probe. It writes its result to QEMU's debugcon and halts;
# it is never installed as a normal or recovery bootloader.
option(BROOK_BUILD_RECOVERY_PROBE "Build private OVMF disk-inspection probe" OFF)
if(BROOK_BUILD_RECOVERY_PROBE)
    set(BROOK_RECOVERY_PROBE_IDENTITY "" CACHE STRING "96 lowercase hex identity digits")
    set(BROOK_RECOVERY_PROBE_FIRST "" CACHE STRING "Expected data partition first LBA")
    set(BROOK_RECOVERY_PROBE_SECTORS "" CACHE STRING "Expected data partition sector count")
    string(LENGTH "${BROOK_RECOVERY_PROBE_IDENTITY}" BROOK_RECOVERY_PROBE_IDENTITY_LENGTH)
    if(NOT BROOK_RECOVERY_PROBE_IDENTITY_LENGTH EQUAL 96 OR BROOK_RECOVERY_PROBE_IDENTITY MATCHES "[^0-9a-f]" OR
       NOT BROOK_RECOVERY_PROBE_FIRST MATCHES "^[1-9][0-9]*$" OR NOT BROOK_RECOVERY_PROBE_SECTORS MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "Probe requires a 96-digit identity and positive decimal data geometry")
    endif()
    add_executable(recovery_probe src/recovery_probe_main.cpp src/recovery_firmware_discovery.cpp src/runtime.cpp)
    target_include_directories(recovery_probe PRIVATE ${UEFI_INCLUDE_DIRS} ${SHARED_INCLUDE_DIRS} src)
    target_compile_options(recovery_probe PRIVATE -Wall -Wextra -Werror -Wshadow -Wno-unused-parameter)
    target_compile_definitions(recovery_probe PRIVATE BROOK_RECOVERY_PROBE_IDENTITY="${BROOK_RECOVERY_PROBE_IDENTITY}"
        BROOK_RECOVERY_PROBE_FIRST=${BROOK_RECOVERY_PROBE_FIRST} BROOK_RECOVERY_PROBE_SECTORS=${BROOK_RECOVERY_PROBE_SECTORS})
    target_link_options(recovery_probe PRIVATE "/entry:EfiMain")
    set_target_properties(recovery_probe PROPERTIES OUTPUT_NAME "BROOKPROBE" SUFFIX ".efi")
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE BOOL "" FORCE)
