cmake_minimum_required(VERSION 3.25)
project(brook-host-tests CXX)
set(CMAKE_ASM_COMPILER "${CMAKE_CXX_COMPILER}")
enable_language(ASM)
enable_language(C)

if(NOT DEFINED BROOK_ROOT)
    set(BROOK_ROOT "${CMAKE_SOURCE_DIR}/../../..")
endif()

include("${BROOK_ROOT}/cmake/EevdfExperiment.cmake")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# These executables use assert for both checks and fixture operations. Release
# builds must execute them too, rather than removing checks or failing -Werror
# because variables used only by assertions become unused.
add_compile_options(-UNDEBUG)

# Host-native tests — compiled with the system compiler, linked with pthreads.
# These test kernel data structures in isolation without booting a kernel.

find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# ThreadSanitizer layer (opt-in via -DBROOK_SANITIZE_THREAD=ON).
# Several of these tests drive the kernel lock primitives (kmutex/krwlock/
# ksemaphore) and lock-free paths under real pthreads, so TSan can flag data
# races and lock-order inversions that the assertions alone won't. TSan
# understands C++11 std::atomic (unlike valgrind/helgrind, which false-positives
# on it), making it the correct race detector for this codebase.
#
# Use scripts/run-tsan-tests.sh to build+run this variant. NOTE: TSan must
# disable ASLR via the personality() syscall at startup; environments that
# block that syscall (some sandboxes/containers) cannot run TSan binaries.
option(BROOK_SANITIZE_THREAD "Build host tests with ThreadSanitizer" OFF)
if(BROOK_SANITIZE_THREAD)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g -O1)
    add_link_options(-fsanitize=thread)
endif()

function(add_host_test TEST_NAME)
    add_executable(${TEST_NAME}
        "${BROOK_ROOT}/src/tests/${TEST_NAME}/main.cpp"
        ${ARGN}
    )
    target_compile_options(${TEST_NAME} PRIVATE
        -Wall -Wextra -Werror -O2
    )
    target_link_libraries(${TEST_NAME} PRIVATE Threads::Threads)
    add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
endfunction()

enable_testing()

# Registers a ctest that re-runs the C++ capture program for MODULE and compares
# it byte for byte with src/tests/goldens/rust/<MODULE>.bin (scripts/rust_golden.py).
# The test passes the host compiler through, because the script builds the capture
# program itself.
function(add_golden_test)
    cmake_parse_arguments(GOLDEN "" "NAME;MODULE" "" ${ARGN})
    if(NOT GOLDEN_NAME OR NOT GOLDEN_MODULE)
        message(FATAL_ERROR "add_golden_test needs NAME and MODULE")
    endif()
    add_test(NAME ${GOLDEN_NAME}
        COMMAND ${CMAKE_COMMAND} -E env "HOST_CXX=${CMAKE_CXX_COMPILER}"
            python3 "${BROOK_ROOT}/scripts/rust_golden.py" verify ${GOLDEN_MODULE})
    set_tests_properties(${GOLDEN_NAME} PROPERTIES TIMEOUT 120 LABELS golden)
endfunction()

# Every golden's sha256 must match GoldenDigests.sha256, so a golden cannot change without the manifest.
add_test(NAME golden_digests
    COMMAND python3 "${BROOK_ROOT}/scripts/rust_golden.py" digests)
set_tests_properties(golden_digests PROPERTIES LABELS golden)

add_golden_test(NAME golden_signal_fp_state MODULE signal_fp_state)
add_golden_test(NAME golden_ahci_completion_wait MODULE ahci_completion_wait)
add_golden_test(NAME golden_brkvol_ext2_format MODULE brkvol_ext2_format)
add_golden_test(NAME golden_memfd_seals MODULE memfd_seals)
add_golden_test(NAME golden_seek_position MODULE seek_position)
add_golden_test(NAME golden_sysv_sem_ops MODULE sysv_sem_ops)
add_golden_test(NAME golden_posix_mqueue_order MODULE posix_mqueue_order)
add_golden_test(NAME golden_netlink_route MODULE netlink_route)
add_golden_test(NAME golden_arp_neighbor MODULE arp_neighbor)
add_golden_test(NAME golden_netlink_notify MODULE netlink_notify)
add_golden_test(NAME golden_ext2_trim_plan MODULE ext2_trim_plan)
add_golden_test(NAME golden_ext2_trim_plan_multigroup MODULE ext2_trim_plan_multigroup)
add_golden_test(NAME golden_ext2_trim_plan_edges MODULE ext2_trim_plan_edges)
add_golden_test(NAME golden_partition_bounds MODULE partition_bounds)
add_golden_test(NAME golden_strict_gpt_inventory MODULE strict_gpt_inventory)
add_golden_test(NAME golden_tpm_wire MODULE tpm_wire)
add_golden_test(NAME golden_ata_flush_ext MODULE ata_flush_ext)
add_golden_test(NAME golden_inject_parse MODULE inject_parse)
add_golden_test(NAME golden_hw_inventory_tables MODULE hw_inventory_tables)
add_golden_test(NAME golden_smbios_dmi MODULE smbios_dmi)
add_golden_test(NAME golden_hw_inventory_pci MODULE hw_inventory_pci)
add_golden_test(NAME golden_hw_inventory_pci_resume MODULE hw_inventory_pci_resume)
add_golden_test(NAME golden_panic_journal_io MODULE panic_journal_io)
add_golden_test(NAME golden_panic_journal_pure MODULE panic_journal_pure)
add_golden_test(NAME golden_large_ext2_geometry MODULE large_ext2_geometry)
add_golden_test(NAME golden_volume_probe MODULE volume_probe)

if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    set(GLASS_STRESS_SOURCES "${BROOK_ROOT}/tools/brook-glass-stress-pkg")
    set(GLASS_STRESS_ABI "${CMAKE_CURRENT_BINARY_DIR}/stress-abi")
    configure_file("${BROOK_ROOT}/src/shared/brook_sched_run_probe.h"
        "${GLASS_STRESS_ABI}/brook_sched_run_probe.h" COPYONLY)
    add_executable(test_glass_stress_config
        "${GLASS_STRESS_SOURCES}/test_config.c" "${GLASS_STRESS_SOURCES}/stress.c"
        "${GLASS_STRESS_SOURCES}/stress_metrics.c")
    target_include_directories(test_glass_stress_config PRIVATE "${GLASS_STRESS_ABI}")
    target_compile_features(test_glass_stress_config PRIVATE c_std_11)
    target_compile_options(test_glass_stress_config PRIVATE -Wall -Wextra -Werror)
    add_test(NAME test_glass_stress_config COMMAND test_glass_stress_config)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_executable(brook_glass_stress_headless
            "${GLASS_STRESS_SOURCES}/main.c" "${GLASS_STRESS_SOURCES}/stress.c"
            "${GLASS_STRESS_SOURCES}/stress_metrics.c")
        target_include_directories(brook_glass_stress_headless PRIVATE "${GLASS_STRESS_ABI}")
        target_compile_features(brook_glass_stress_headless PRIVATE c_std_11)
        target_compile_options(brook_glass_stress_headless PRIVATE -Wall -Wextra -Werror)
        add_test(NAME test_glass_stress_headless
            COMMAND "${Python3_EXECUTABLE}" "${GLASS_STRESS_SOURCES}/test_headless.py"
                    "$<TARGET_FILE:brook_glass_stress_headless>")
        set_tests_properties(test_glass_stress_headless PROPERTIES LABELS stress TIMEOUT 25)
    endif()
endif()
# Build the selector fixture under both maps, regardless of the kernel gate.
foreach(map native compat)
    add_executable(test_ia32_entry_${map} "${BROOK_ROOT}/src/tests/test_ia32_entry/main.cpp")
    target_compile_options(test_ia32_entry_${map} PRIVATE -Wall -Wextra -Werror -O2)
    add_test(NAME test_ia32_entry_${map} COMMAND test_ia32_entry_${map})
endforeach()
target_compile_definitions(test_ia32_entry_compat PRIVATE BROOK_IA32_ENTRY=1)
add_host_test(test_boot_paths)
target_compile_options(test_boot_paths PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_executable(test_boot_paths_generic "${BROOK_ROOT}/src/tests/test_boot_paths/main.cpp")
target_compile_options(test_boot_paths_generic PRIVATE -UNDEBUG -DBROOK_GENERIC_INSTALL=1 "-iquote${BROOK_ROOT}/src/kernel/src")
add_test(NAME test_boot_paths_generic COMMAND test_boot_paths_generic)
add_host_test(test_ia32_policy)
target_compile_options(test_ia32_policy PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_capture_policy)
add_host_test(test_drm_discovery)
add_host_test(test_agent_status)
add_host_test(test_agent_status_wait "${BROOK_ROOT}/src/kernel/src/agent_status.cpp")
target_compile_definitions(test_agent_status_wait PRIVATE BROOK_HOST_TEST)
target_compile_options(test_agent_status_wait PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_ext2_trim_split)
target_compile_options(test_ext2_trim_split PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/tests/rust_parity")
# BROOK_SYSTEM admission geometry (usb_system.cpp), up to the grown 3759 groups.
add_host_test(test_large_ext2_geometry)
target_compile_options(test_large_ext2_geometry PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_large_data_session)
target_compile_options(test_large_data_session PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_immutable_image_snapshot)
add_host_test(test_ramdisk "${BROOK_ROOT}/src/kernel/src/ramdisk.cpp")
target_include_directories(test_ramdisk PRIVATE "${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_usb_bot_recovery)
add_host_test(test_usb_scsi_cache)
add_host_test(test_update_payload)
add_host_test(test_boot_catalog)
add_host_test(test_install_boot_config)
target_compile_options(test_install_boot_config PRIVATE -UNDEBUG)
add_host_test(test_generic_esp_update_plan)
add_host_test(test_generic_running_pair
    "${BROOK_ROOT}/src/third_party/lz4/lz4.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher-ed25519.c")
target_include_directories(test_generic_running_pair PRIVATE "${BROOK_ROOT}/src/third_party/monocypher")
target_compile_options(test_generic_running_pair PRIVATE -UNDEBUG)
add_host_test(test_install_volume_resolver)
add_executable(test_generic_startup "${BROOK_ROOT}/src/tests/test_generic_startup/main.cpp"
    "${BROOK_ROOT}/src/kernel/src/generic_startup.cpp")
target_compile_options(test_generic_startup PRIVATE -Wall -Wextra -Werror -UNDEBUG -DBROOK_HOST_TEST -DBROOK_GENERIC_INSTALL -DBROOK_GENERIC_DELL_MEDIA
    "$<$<CXX_COMPILER_ID:GNU>:-Wno-class-memaccess>"
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
# -iquote, not -I: src/shared/stdint.h would shadow libc++'s <stdint.h> for <cstdint>.
target_compile_options(test_generic_startup PRIVATE "-iquote${BROOK_ROOT}/src/shared")
foreach(mode default early keyless recovery recovery-invalid recovery-early recovery-keyless
             failed-early degraded headless desktop-failed early-posix marker-directory marker-symlink
             marker-special marker-vnode-device optional-types identity identity-zero identity-symlink
             identity-sync-fail identity-recovery diagnostic-xhci diagnostic-absent diagnostic-off)
    add_test(NAME test_generic_startup_${mode} COMMAND test_generic_startup ${mode})
endforeach()
add_executable(test_generic_startup_glass "${BROOK_ROOT}/src/tests/test_generic_startup/main.cpp"
    "${BROOK_ROOT}/src/kernel/src/generic_startup.cpp")
target_compile_options(test_generic_startup_glass PRIVATE -Wall -Wextra -Werror -UNDEBUG -DBROOK_HOST_TEST -DBROOK_GENERIC_INSTALL
    -DBROOK_GENERIC_DELL_MEDIA -DBROOK_GENERIC_DELL_GLASS
    "$<$<CXX_COMPILER_ID:GNU>:-Wno-class-memaccess>"
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
# -iquote, not -I: src/shared/stdint.h would shadow libc++'s <stdint.h> for <cstdint>.
target_compile_options(test_generic_startup_glass PRIVATE "-iquote${BROOK_ROOT}/src/shared")
foreach(mode default recovery headless desktop-failed glass-opt-out glass-no-intel glass-no-renderer glass-late-bootstrap glass-no-icd glass-stock-hasvk)
    add_test(NAME test_generic_startup_glass_${mode} COMMAND test_generic_startup_glass ${mode})
endforeach()
add_host_test(test_generic_shell_path)
target_compile_options(test_generic_shell_path PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared")
add_host_test(test_generic_storage_boot)
target_include_directories(test_generic_storage_boot PRIVATE "${BROOK_ROOT}/src/shared")
target_compile_options(test_install_volume_resolver PRIVATE -UNDEBUG)
add_host_test(test_install_recovery_storage)
target_compile_options(test_install_recovery_storage PRIVATE -UNDEBUG)
add_host_test(test_signed_boot_pair
    "${BROOK_ROOT}/src/bootloader/src/generic_signed_boot.cpp"
    "${BROOK_ROOT}/src/bootloader/src/boot_payload.cpp"
    "${BROOK_ROOT}/src/third_party/lz4/lz4.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher-ed25519.c")
target_include_directories(test_signed_boot_pair PRIVATE
    "${BROOK_ROOT}/src/third_party/monocypher" "${BROOK_ROOT}/src/third_party/lz4")
# -iquote, not -I: src/shared/stdint.h would shadow libc++'s <stdint.h> for <cstdint>.
target_compile_options(test_signed_boot_pair PRIVATE "-iquote${BROOK_ROOT}/src/shared")
target_include_directories(test_signed_boot_pair SYSTEM PRIVATE
    "${BROOK_ROOT}/vendor/uefi-headers/Include" "${BROOK_ROOT}/vendor/uefi-headers/Include/X64")
# Public test fixture key derived from the deterministic seed in the paired test.
target_compile_definitions(test_signed_boot_pair PRIVATE
    BROOK_GENERIC_BOOT_PUBLIC_KEY="03a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8"
    BROOK_BOOT_COMPRESSION_KEY="03a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8")
target_compile_options(test_signed_boot_pair PRIVATE -UNDEBUG)
add_test(NAME test_signed_boot_pair_python COMMAND python3 "${BROOK_ROOT}/scripts/test_signed_boot_pair.py")
add_host_test(test_recovery_guard)
add_host_test(test_recovery_guard_transaction)
add_host_test(test_guard_readonly_view "${BROOK_ROOT}/src/kernel/src/guard_readonly_view.cpp")
target_compile_options(test_guard_readonly_view PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_generic_fsck_view "${BROOK_ROOT}/src/kernel/src/usb_system_fsck.cpp")
target_compile_options(test_generic_fsck_view PRIVATE -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_generic_fsck_view PRIVATE -Wl,--gc-sections)
add_host_test(test_guard_checker_session "${BROOK_ROOT}/src/kernel/src/guard_checker_session.cpp" "${BROOK_ROOT}/src/kernel/src/guard_readonly_view.cpp")
target_compile_options(test_guard_checker_session PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_guard_fat_profile "${BROOK_ROOT}/src/kernel/src/guard_fat_profile.cpp")
add_test(NAME test_analyze_gpu_wait_profile COMMAND python3 "${BROOK_ROOT}/scripts/test_analyze_gpu_wait_profile.py")
add_test(NAME test_kernel_capabilities COMMAND python3 "${BROOK_ROOT}/scripts/test_kernel_capabilities.py")
add_test(NAME test_brook_features COMMAND python3 "${BROOK_ROOT}/scripts/test_brook_features.py")
# Kernel option sets per image profile, and the ratchet on machine #if gates
# (PLAN quirks-12dec step 0).
add_test(NAME test_kernel_profiles COMMAND python3 -B "${BROOK_ROOT}/scripts/test_kernel_profiles.py")
add_test(NAME test_check_wire_schema COMMAND python3 -B "${BROOK_ROOT}/scripts/test_check_wire_schema.py")
add_test(NAME test_machine_gates COMMAND python3 -B "${BROOK_ROOT}/scripts/check_machine_gates.py" --root "${BROOK_ROOT}")
add_test(NAME test_selected_qemu COMMAND python3 "${BROOK_ROOT}/scripts/test_selected_qemu.py")
add_test(NAME test_vmware_network COMMAND python3 "${BROOK_ROOT}/scripts/test_vmware_network.py")
add_test(NAME test_rtx_dp_image COMMAND python3 -B "${BROOK_ROOT}/scripts/test_rtx_dp_image.py")
add_test(NAME test_rtx_release_notes COMMAND python3 "${BROOK_ROOT}/scripts/test_rtx_release_notes.py")
add_test(NAME test_stage_selected_launchers
    COMMAND python3 "${BROOK_ROOT}/tools/nix-install/test_stage_selected_launchers.py")
add_test(NAME test_stage_usb_nar
    COMMAND python3 "${BROOK_ROOT}/tools/nix-install/test_stage_usb_nar.py")
add_test(NAME test_stage_selected_profile
    COMMAND python3 "${BROOK_ROOT}/scripts/test_stage_selected_profile.py")
add_test(NAME test_brook_profile
    COMMAND nix-instantiate --eval --strict --expr "import ./nix/test-brook-profile.nix {}")
# Gallery/installer compatibility: package classification, launcher export
# and the package index join (x86_64-linux only).
add_test(NAME test_nix_classify COMMAND python3 "${BROOK_ROOT}/tools/nix-install/test_classify.py")
add_test(NAME test_nix_desktop COMMAND python3 "${BROOK_ROOT}/tools/nix-install/test_desktop.py")
add_test(NAME test_nix_install_links COMMAND python3 "${BROOK_ROOT}/tools/nix-install/test_install_links.py")
add_test(NAME test_gen_nix_index COMMAND python3 "${BROOK_ROOT}/tools/nix-index/test_gen_nix_index.py")
add_test(NAME test_nv_gsp_mmiotrace COMMAND python3 -I "${BROOK_ROOT}/scripts/test_nv_gsp_mmiotrace.py")
add_test(NAME test_nv_gsp_trace_diff COMMAND python3 -I "${BROOK_ROOT}/scripts/test_nv_gsp_trace_diff.py")
set_tests_properties(test_stage_selected_launchers test_stage_usb_nar test_stage_selected_profile test_brook_profile
    PROPERTIES LABELS nix WORKING_DIRECTORY "${BROOK_ROOT}")
set_tests_properties(test_stage_selected_launchers PROPERTIES SKIP_REGULAR_EXPRESSION "OK [()]skipped=")
add_host_test(test_profiler_write_all)
target_compile_options(test_profiler_write_all PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_profiler_output_dir)
target_compile_options(test_profiler_output_dir PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_profiler_drain_stats)
target_compile_options(test_profiler_drain_stats PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_flight_recorder "${BROOK_ROOT}/src/kernel/src/flight_recorder.cpp")
target_compile_options(test_flight_recorder PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_flight_recorder_runtime "${BROOK_ROOT}/src/kernel/src/flight_recorder.cpp")
target_compile_options(test_flight_recorder_runtime PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
if(Python3_Interpreter_FOUND)
    add_test(NAME test_flight_recorder_readback
        COMMAND "${Python3_EXECUTABLE}" -B "${BROOK_ROOT}/src/tests/test_flight_recorder_runtime/readback.py"
                "$<TARGET_FILE:test_flight_recorder_runtime>")
endif()
target_compile_options(test_guard_fat_profile PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_guard_repair_session "${BROOK_ROOT}/src/kernel/src/guard_repair_session.cpp")
target_compile_options(test_guard_repair_session PRIVATE -DBROOK_SSD_GUARD_TRANSACTION "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_update_slots "${BROOK_ROOT}/src/bootloader/src/update_slots.cpp" "${BROOK_ROOT}/src/bootloader/src/config.cpp" "${BROOK_ROOT}/src/bootloader/src/boot_payload.cpp")
target_include_directories(test_update_slots PRIVATE
    "${BROOK_ROOT}/vendor/uefi-headers/Include" "${BROOK_ROOT}/vendor/uefi-headers/Include/X64"
    "${BROOK_ROOT}/src/shared/inc_km" "${BROOK_ROOT}/src/bootloader/src")
add_executable(test_update_slots_legacy
    "${BROOK_ROOT}/src/tests/test_update_slots/main.cpp"
    "${BROOK_ROOT}/src/bootloader/src/update_slots.cpp"
    "${BROOK_ROOT}/src/bootloader/src/config.cpp"
    "${BROOK_ROOT}/src/bootloader/src/boot_payload.cpp")
target_compile_definitions(test_update_slots_legacy PRIVATE BROOK_UPDATE_KERNEL_MAX=BROOK_UPDATE_LEGACY_KERNEL_MAX)
target_compile_options(test_update_slots_legacy PRIVATE -Wall -Wextra -Werror -O2)
target_include_directories(test_update_slots_legacy PRIVATE
    "$<TARGET_PROPERTY:test_update_slots,INCLUDE_DIRECTORIES>")
add_test(NAME test_update_slots_legacy COMMAND test_update_slots_legacy)
add_host_test(test_recovery_firmware_discovery "${BROOK_ROOT}/src/bootloader/src/recovery_firmware_discovery.cpp")
target_include_directories(test_recovery_firmware_discovery PRIVATE
    "${BROOK_ROOT}/vendor/uefi-headers/Include" "${BROOK_ROOT}/vendor/uefi-headers/Include/X64"
    "${BROOK_ROOT}/src/bootloader/src")
add_host_test(test_boot_status_text)
target_compile_options(test_boot_status_text PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared")
add_host_test(test_live_store_record)
target_compile_options(test_live_store_record PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_gsp_runtime_features)
target_compile_options(test_nv_gsp_runtime_features PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    -Wno-misleading-indentation)
add_host_test(test_nv_aux_lock)
target_compile_options(test_nv_aux_lock PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
set_tests_properties(test_nv_aux_lock PROPERTIES LABELS stress TIMEOUT 30)
add_host_test(test_nv_aux_reply)
target_compile_options(test_nv_aux_reply PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_dp_link_watch)
target_compile_options(test_nv_dp_link_watch PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_display_standby)
target_compile_options(test_nv_display_standby PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_disp_plan)
target_compile_options(test_nv_disp_plan PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_disp_runner)
target_compile_options(test_nv_disp_runner PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_disp_head)
target_compile_options(test_nv_disp_head PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_disp_cold)
target_compile_options(test_nv_disp_cold PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_disp_underflow)
target_compile_options(test_nv_disp_underflow PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_disp_rm)
target_compile_options(test_nv_disp_rm PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_xhci_dma_reserve)
target_compile_options(test_xhci_dma_reserve PRIVATE "-iquote${BROOK_ROOT}/src/drivers/xhci")
add_host_test(test_nv_disp_driver)
target_compile_definitions(test_nv_disp_driver PRIVATE BROOK_RTX_PAIRING_RUNTIME=1 BROOK_RTX_PAIRING_INERT_TEST=1)
target_compile_options(test_nv_disp_driver PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
# NVIDIA GSP-RM M0 (src/kernel/src/nv_gsp). The real 570.144 blobs and the
# VBIOS dump are NVIDIA-licensed and stay outside the repo: point these at
# them to enable the real-file checks (they skip otherwise), e.g.
#   -DBROOK_NV_GSP_FW_DIR=<linux-firmware>/lib/firmware/nvidia/tu104/gsp
set(BROOK_NV_GSP_FW_DIR "" CACHE PATH "Directory with the 570.144 GSP/booter/bootloader blobs")
set(BROOK_NV_GSP_ACR_BL "" CACHE FILEPATH "nvidia/tu104/acr/bl.bin (FWSEC v2 bootloader)")
set(BROOK_NV_GSP_VBIOS "" CACHE FILEPATH "Full TU104 VBIOS ROM dump (333824 B)")
set(BROOK_NV_GSP_PCIROM "" CACHE FILEPATH "Partial PCI ROM BAR dump (55808 B), optional")
set(_nv_gsp_env "BROOK_NV_GSP_FW_DIR=${BROOK_NV_GSP_FW_DIR}" "BROOK_NV_GSP_ACR_BL=${BROOK_NV_GSP_ACR_BL}"
    "BROOK_NV_GSP_VBIOS=${BROOK_NV_GSP_VBIOS}" "BROOK_NV_GSP_PCIROM=${BROOK_NV_GSP_PCIROM}")
foreach(_t test_nv_gsp_fw test_nv_gsp_core test_nv_gsp_queue test_nv_gsp_boot test_nv_gsp_p3 test_nv_gsp_p4 test_nv_gsp_gmmu test_nv_gpu_reset)
    add_host_test(${_t})
    target_compile_options(${_t} PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    set_tests_properties(${_t} PROPERTIES ENVIRONMENT "${_nv_gsp_env}")
endforeach()
target_compile_definitions(test_nv_gsp_p4 PRIVATE BROOK_RTX_PAIRING_RUNTIME=1)
add_host_test(test_direct_map_limit)
add_host_test(test_source_write_gate)
target_compile_options(test_direct_map_limit PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_drm_slots)
target_compile_options(test_nv_drm_slots PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_gpu_stats)
target_compile_options(test_nv_gpu_stats PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_glass_sched)
target_compile_options(test_nv_glass_sched PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_gpu_telemetry)
target_compile_options(test_nv_gpu_telemetry PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_gsp_clk)
target_compile_options(test_nv_gsp_clk PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_gsp_boost)
target_compile_options(test_nv_gsp_boost PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_vram_dump)
target_compile_options(test_nv_vram_dump PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_perf_hold)
target_compile_options(test_nv_perf_hold PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_vram_heap)
target_compile_options(test_nv_vram_heap PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_exec_dump)
target_compile_options(test_nv_exec_dump PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_test(NAME test_nv_exec_decode COMMAND python3 "${BROOK_ROOT}/scripts/test_nv_exec_decode.py")
add_host_test(test_nv_drm_core "${BROOK_ROOT}/src/kernel/src/gpu_sync.cpp")
target_compile_definitions(test_nv_drm_core PRIVATE BROOK_HOST_TEST)
target_compile_options(test_nv_drm_core PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_page_census "${BROOK_ROOT}/src/kernel/src/gpu_sync.cpp")
target_compile_definitions(test_nv_page_census PRIVATE BROOK_HOST_TEST)
target_compile_options(test_nv_page_census PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_memory_accounting "${BROOK_ROOT}/src/kernel/src/gpu_sync.cpp")
target_compile_definitions(test_nv_memory_accounting PRIVATE BROOK_HOST_TEST)
target_compile_options(test_nv_memory_accounting PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_usb_uac2)
target_compile_options(test_usb_uac2 PRIVATE "-iquote${BROOK_ROOT}/src/drivers/xhci")
add_host_test(test_usb_ecm_descriptors)
add_host_test(test_usb_ecm_rx_credits)
target_compile_options(test_usb_ecm_rx_credits PRIVATE "-iquote${BROOK_ROOT}/src/drivers/xhci")
add_host_test(test_usb_ecm_trb_ring)
target_compile_options(test_usb_ecm_trb_ring PRIVATE "-iquote${BROOK_ROOT}/src/drivers/xhci")
add_host_test(test_tcp_send_queue)
target_compile_options(test_tcp_send_queue PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_xhci_completion_queue)
add_host_test(test_usb_hub_logic)
target_compile_options(test_usb_hub_logic PRIVATE "-iquote${BROOK_ROOT}/src/drivers/xhci")
add_host_test(test_cursor_timing)
target_compile_options(test_cursor_timing PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_ps2_aux_reset)
target_compile_options(test_ps2_aux_reset PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_reset_cause)
target_compile_options(test_reset_cause PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_fido_hidraw "${BROOK_ROOT}/src/kernel/src/fido_hidraw.cpp")
target_compile_options(test_fido_hidraw PRIVATE -DBROOK_HOST_TEST -Wno-attributes
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_usb_fido)
target_compile_options(test_usb_fido PRIVATE "-iquote${BROOK_ROOT}/src/drivers/xhci")
add_host_test(test_usb_boot_keyboard)
target_compile_options(test_usb_boot_keyboard PRIVATE "-iquote${BROOK_ROOT}/src/drivers/xhci")
add_host_test(test_partition_bounds)
add_host_test(test_strict_gpt_inventory)
add_host_test(test_ahci_observe)
add_host_test(test_hw_inventory_format)
add_host_test(test_hw_inventory_ecam_read)
target_compile_options(test_hw_inventory_ecam_read PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_golden_test(NAME golden_hw_inventory_format MODULE hw_inventory_format)
add_host_test(test_ahci_firmware_handoff)
add_host_test(test_ahci_read_plan)
add_host_test(test_ahci_write_plan)
add_host_test(test_ahci_byte_write)
add_host_test(test_ahci_completion)
add_host_test(test_ahci_test_admission)
add_host_test(test_ahci_write_target)
add_host_test(test_ahci_vm_write_target)
target_compile_options(test_ahci_vm_write_target PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_ahci_boot_selector)
add_host_test(test_ahci_data_selector)
target_compile_options(test_ahci_data_selector PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_ssd_install_plan)
add_host_test(test_ssd_install_preflight)
add_host_test(test_ssd_install_engine)
add_host_test(test_ssd_install_gate)
add_host_test(test_ssd_install_segmented_source)
add_host_test(test_ssd_install_digest)
target_compile_options(test_ssd_install_digest PRIVATE "-iquote${BROOK_ROOT}/src/shared")
add_host_test(test_dell_audio_firmware)
add_executable(test_catpt_firmware_plan "${BROOK_ROOT}/src/tests/test_catpt_firmware_plan/main.cpp")
target_compile_options(test_catpt_firmware_plan PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_executable(test_catpt_mailbox "${BROOK_ROOT}/src/tests/test_catpt_mailbox/main.cpp")
target_compile_options(test_catpt_mailbox PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src" -UNDEBUG)
add_test(NAME catpt_mailbox COMMAND test_catpt_mailbox)
add_executable(test_usb_ecm_tx_slots "${BROOK_ROOT}/src/tests/test_usb_ecm_tx_slots/main.cpp")
target_compile_options(test_usb_ecm_tx_slots PRIVATE "-iquote${BROOK_ROOT}/src/drivers/xhci" -UNDEBUG)
add_test(NAME usb_ecm_tx_slots COMMAND test_usb_ecm_tx_slots)
add_executable(test_xhci_try_transmit "${BROOK_ROOT}/src/tests/test_xhci_try_transmit/main.cpp")
target_compile_options(test_xhci_try_transmit PRIVATE -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    -include initializer_list "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km" "-iquote${BROOK_ROOT}/src/drivers/xhci")
target_link_options(test_xhci_try_transmit PRIVATE -Wl,--gc-sections)
add_test(NAME xhci_try_transmit COMMAND test_xhci_try_transmit)
add_host_test(test_boot_resource_map)
add_host_test(test_usb_boot_health "${BROOK_ROOT}/src/kernel/src/usb_boot_health.cpp")
target_compile_options(test_usb_boot_health PRIVATE -UNDEBUG)
target_compile_options(test_boot_resource_map PRIVATE "-iquote${BROOK_ROOT}/src/shared")
add_host_test(test_kernel_alias_probe)
add_host_test(test_mtrr_page_probe)
add_host_test(test_cpu_cache_snapshot)
add_host_test(test_hda_cache_mapping)
add_host_test(test_hda_tsc_delay)
add_host_test(test_cache_snapshot_collect)
add_host_test(test_dell_i2c_id_policy)
target_link_libraries(test_dell_i2c_id_policy PRIVATE Threads::Threads)
add_host_test(test_dell_i2c_probe "${BROOK_ROOT}/src/kernel/src/dell_i2c_probe.cpp")
target_compile_options(test_dell_i2c_probe PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_dell_codec_id_transfer)
add_host_test(test_dell_codec_i2c_poll)
add_executable(test_ahci_system_volume "${BROOK_ROOT}/src/tests/test_ahci_system_volume/main.cpp"
    "${BROOK_ROOT}/src/kernel/src/ahci_system_volume.cpp")
target_include_directories(test_ahci_system_volume PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/fatfs-object-adapter")
target_compile_options(test_ahci_system_volume PRIVATE -Wall -Wextra -Werror -O2 -UNDEBUG -DBROOK_HOST_TEST
    -ffunction-sections -fdata-sections "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_ahci_system_volume PRIVATE -Wl,--gc-sections)
foreach(scenario absent stat-error link open selector-short bad-record missing-dir system-link occupied no-disk short-read alloc bad-gpt wrong-guid duplicate register bind mount ready probe-absent probe-link probe-open probe-malformed probe-alloc1 probe-alloc2 probe-alloc3 probe-readfail probe-dirty probe-clean direct-ready direct-lease-fail direct-malformed direct-bad-gpt direct-wrong-guid guard-ready guard-read-error guard-flush-error guard-lease-fail guard-register guard-duplicate guard-no-disk guard-malformed guard-bad-gpt guard-wrong-guid guard-after-normal guard-absent guard-stat-error guard-link guard-open guard-selector-short guard-super-readfail guard-super-short guard-super-uuid guard-super-magic guard-super-dirty guard-super-geometry)
    add_test(NAME test_ahci_system_volume_${scenario} COMMAND test_ahci_system_volume ${scenario})
endforeach()
add_host_test(test_ata_identify)
add_host_test(test_ahci_readonly_sequence)
add_host_test(test_xhci_ownership)
add_host_test(test_usb_uas_recovery)
add_test(NAME test_usb_uas_recovery_stress COMMAND test_usb_uas_recovery stress)
set_tests_properties(test_usb_uas_recovery_stress PROPERTIES LABELS stress TIMEOUT 600)
add_host_test(test_usb_system)
target_sources(test_usb_system PRIVATE "${BROOK_ROOT}/src/kernel/src/gpt.cpp")
add_host_test(test_debug_pairing_desktop
    "${BROOK_ROOT}/src/kernel/src/debug_pairing_desktop.cpp"
    "${BROOK_ROOT}/src/kernel/src/debug_pairing_sheet.cpp"
    "${BROOK_ROOT}/src/kernel/src/chrome_raster.cpp"
    "${BROOK_ROOT}/src/kernel/src/chrome_shell.cpp"
    "${BROOK_ROOT}/src/kernel/src/chrome_launcher.cpp"
    "${BROOK_ROOT}/src/kernel/src/launcher_model.cpp"
    "${BROOK_ROOT}/src/third_party/qrcodegen/qrcodegen.c")
target_compile_definitions(test_debug_pairing_desktop PRIVATE BROOK_HOST_PAIRING_DESKTOP_TEST)
target_compile_options(test_debug_pairing_desktop PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km"
    "-I${BROOK_ROOT}/src/third_party/qrcodegen")
add_host_test(test_debug_pairing_store "${BROOK_ROOT}/tools/debug_pairing_store.cpp")
target_compile_options(test_debug_pairing_store PRIVATE "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/tools")
add_host_test(test_debug_pairing_wire)
target_compile_options(test_debug_pairing_wire PRIVATE "-iquote${BROOK_ROOT}/src/shared")
# The RTX recovery record derives fingerprints with the pinned BoringSSL
# provider (Ed25519/SHA-256), the same one the static worker links. The host
# archive lives outside the repository; point BROOK_DEBUG_PAIRING_PROVIDER at
# the provider directory (host-build/libcrypto.a + source/boringssl-<rev>).
set(BROOK_DEBUG_PAIRING_PROVIDER "" CACHE PATH "Pinned BoringSSL provider directory for pairing host tests")
set(brookPairingProvider "${BROOK_DEBUG_PAIRING_PROVIDER}")
if(brookPairingProvider STREQUAL "" AND DEFINED ENV{BROOK_DEBUG_PAIRING_PROVIDER})
    set(brookPairingProvider "$ENV{BROOK_DEBUG_PAIRING_PROVIDER}")
endif()
if(brookPairingProvider STREQUAL "" AND EXISTS "${BROOK_ROOT}/../dell-debug-pairing/build/proof/provider/host-build/libcrypto.a")
    get_filename_component(brookPairingProvider "${BROOK_ROOT}/../dell-debug-pairing/build/proof/provider" ABSOLUTE)
endif()
set(brookPairingProviderInclude
    "${brookPairingProvider}/source/boringssl-33cc43e307e3c60cc2fe31a4623596ba34cab2d1/include")
if(NOT brookPairingProvider STREQUAL "" AND EXISTS "${brookPairingProvider}/host-build/libcrypto.a"
        AND EXISTS "${brookPairingProviderInclude}/openssl/curve25519.h")
    add_host_test(test_rtx_pairing_recovery "${BROOK_ROOT}/tools/rtx_pairing_recovery.cpp"
        "${BROOK_ROOT}/tools/debug_pairing_store.cpp")
    target_include_directories(test_rtx_pairing_recovery SYSTEM PRIVATE "${brookPairingProviderInclude}")
    target_compile_options(test_rtx_pairing_recovery PRIVATE "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/tools")
    target_link_libraries(test_rtx_pairing_recovery PRIVATE "${brookPairingProvider}/host-build/libcrypto.a")
else()
    # Keep the test visible in ctest output instead of silently dropping it.
    add_test(NAME test_rtx_pairing_recovery COMMAND sh -c
        "echo 'test_rtx_pairing_recovery: set BROOK_DEBUG_PAIRING_PROVIDER to the pinned BoringSSL provider'; exit 77")
    set_tests_properties(test_rtx_pairing_recovery PROPERTIES SKIP_RETURN_CODE 77)
endif()
add_host_test(test_debug_paired_helper)
add_host_test(test_rtx_loader_promotion)
add_host_test(test_reseal_prediction)
target_compile_options(test_reseal_prediction PRIVATE -UNDEBUG)
target_compile_options(test_rtx_loader_promotion PRIVATE -UNDEBUG)
target_compile_options(test_debug_paired_helper PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_debug_pairing_lifecycle)
target_compile_options(test_debug_pairing_lifecycle PRIVATE "-iquote${BROOK_ROOT}/src/shared")
set(BROOK_RTX_PAIRING_WORKER_SHA256 8f451674005f67ee8e3100cb43016d80f2775d5145ebcf9cbae1a392ae876791)
configure_file("${BROOK_ROOT}/src/kernel/src/rtx_pairing_worker_digest.h.in"
               "rtx-pairing-test/rtx_pairing_worker_digest.h" @ONLY)
unset(BROOK_RTX_PAIRING_WORKER_SHA256)
add_host_test(test_rtx_pairing_panic_packet "${BROOK_ROOT}/src/kernel/src/panic_qr.cpp"
    "${BROOK_ROOT}/src/kernel/src/debug_bridge_v3_absent.cpp")
target_compile_definitions(test_rtx_pairing_panic_packet PRIVATE BROOK_HOST_TEST BROOK_RTX_PAIRING_RUNTIME=1)
target_compile_options(test_rtx_pairing_panic_packet PRIVATE -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_include_directories(test_rtx_pairing_panic_packet PRIVATE
    "${BROOK_ROOT}/src/third_party/qrcodegen" "${BROOK_ROOT}/src/third_party/lz4")
target_link_options(test_rtx_pairing_panic_packet PRIVATE -Wl,--gc-sections)
add_host_test(test_rtx_pairing_capture_fence)
target_compile_definitions(test_rtx_pairing_capture_fence PRIVATE BROOK_RTX_PAIRING_RUNTIME=1)
target_compile_options(test_rtx_pairing_capture_fence PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_rtx_pairing_fixture)
target_compile_options(test_rtx_pairing_fixture PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_rtx_pairing_controller "${BROOK_ROOT}/src/kernel/src/rtx_pairing_controller.cpp"
    "${BROOK_ROOT}/src/kernel/src/rtx_pairing_native.cpp")
target_compile_definitions(test_rtx_pairing_controller PRIVATE BROOK_RTX_PAIRING_RUNTIME=1 BROOK_RTX_PAIRING_INERT_TEST)
target_compile_options(test_rtx_pairing_controller PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared")
add_host_test(test_rtx_pairing_raster "${BROOK_ROOT}/src/kernel/src/rtx_pairing_raster.cpp"
    "${BROOK_ROOT}/src/kernel/src/rtx_pairing_desktop.cpp" "${BROOK_ROOT}/src/kernel/src/rtx_pairing_controller.cpp"
    "${BROOK_ROOT}/src/kernel/src/rtx_pairing_native.cpp")
target_compile_definitions(test_rtx_pairing_raster PRIVATE BROOK_HOST_TEST BROOK_RTX_PAIRING_RUNTIME=1)
target_compile_options(test_rtx_pairing_raster PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km" "-iquote${BROOK_ROOT}/src/third_party/monocypher")
add_host_test(test_rtx_pairing_runtime "${BROOK_ROOT}/src/kernel/src/rtx_pairing_runtime.cpp"
    "${BROOK_ROOT}/src/kernel/src/rtx_pairing_raster.cpp" "${BROOK_ROOT}/src/kernel/src/rtx_pairing_desktop.cpp"
    "${BROOK_ROOT}/src/kernel/src/rtx_pairing_controller.cpp" "${BROOK_ROOT}/src/kernel/src/rtx_pairing_native.cpp"
    "${BROOK_ROOT}/src/kernel/src/rtx_pairing_painter.cpp" "${BROOK_ROOT}/src/kernel/src/debug_pairing_sheet.cpp"
    "${BROOK_ROOT}/src/kernel/src/chrome_raster.cpp" "${BROOK_ROOT}/src/third_party/qrcodegen/qrcodegen.c")
target_compile_definitions(test_rtx_pairing_runtime PRIVATE BROOK_HOST_TEST BROOK_RTX_PAIRING_RUNTIME=1)
target_compile_options(test_rtx_pairing_runtime PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km"
    "-iquote${BROOK_ROOT}/src/third_party/monocypher" "-I${BROOK_ROOT}/src/third_party/qrcodegen")
add_host_test(test_rtx_pairing_process "${BROOK_ROOT}/src/kernel/src/rtx_pairing_process.cpp"
    "${BROOK_ROOT}/src/kernel/src/rtx_pairing_start.cpp" "${BROOK_ROOT}/src/kernel/src/rtx_pairing_worker_ipc.cpp"
    "${BROOK_ROOT}/src/kernel/src/rtx_pairing_worker_syscall.cpp"
    "${BROOK_ROOT}/src/kernel/src/rtx_pairing_raster.cpp"
    "${BROOK_ROOT}/src/kernel/src/rtx_pairing_painter.cpp"
    "${BROOK_ROOT}/src/kernel/src/debug_pairing_sheet.cpp"
    "${BROOK_ROOT}/src/kernel/src/chrome_raster.cpp"
    "${BROOK_ROOT}/src/third_party/qrcodegen/qrcodegen.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher-ed25519.c")
target_compile_definitions(test_rtx_pairing_process PRIVATE BROOK_HOST_TEST BROOK_RTX_PAIRING_RUNTIME=1)
target_compile_options(test_rtx_pairing_process PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km"
    "-iquote${BROOK_ROOT}/src/third_party/monocypher" "-I${BROOK_ROOT}/src/third_party/qrcodegen")
add_host_test(test_rtx_pairing_worker_image "${BROOK_ROOT}/src/kernel/src/rtx_pairing_worker_image.cpp")
target_compile_definitions(test_rtx_pairing_worker_image PRIVATE BROOK_RTX_PAIRING_RUNTIME=1)
target_compile_options(test_rtx_pairing_worker_image PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared/inc_km" "-iquote${CMAKE_CURRENT_BINARY_DIR}/rtx-pairing-test")
target_compile_options(test_usb_system PRIVATE "-iquote${BROOK_ROOT}/src/drivers/xhci"
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_panic_qr_layout)
add_host_test(test_early_framebuffer_mapping)
add_host_test(test_framebuffer_memory_type)
add_host_test(test_boot_mode_selection)
add_host_test(test_ps2_keyboard_config)
add_host_test(test_virtio_read_plan)
add_host_test(test_virtio_write_plan)
add_host_test(test_write_behind_queue)
target_compile_options(test_write_behind_queue PRIVATE -UNDEBUG)
add_host_test(test_exec_stack_budget)
add_host_test(test_page_store "${BROOK_ROOT}/src/kernel/src/memory/page_store.cpp" "${BROOK_ROOT}/src/kernel/src/memory/compressed_page_pool.cpp")
add_host_test(test_compressed_page_pool "${BROOK_ROOT}/src/kernel/src/memory/compressed_page_pool.cpp")
add_library(paging_lz4_host STATIC "${BROOK_ROOT}/src/third_party/lz4/lz4.c")
target_compile_definitions(paging_lz4_host PRIVATE LZ4_FREESTANDING=1 LZ4_memcpy=__builtin_memcpy LZ4_memset=memset LZ4_memmove=memmove)
target_compile_options(paging_lz4_host PRIVATE -mgeneral-regs-only -mno-sse -mno-sse2
    -include "${BROOK_ROOT}/src/third_party/lz4/lz4_freestanding.h")
add_host_test(test_page_store_compressed "${BROOK_ROOT}/src/kernel/src/memory/page_store.cpp" "${BROOK_ROOT}/src/kernel/src/memory/compressed_page_pool.cpp")
target_link_libraries(test_page_store_compressed PRIVATE paging_lz4_host)
add_host_test(test_compressed_image "${BROOK_ROOT}/src/kernel/src/fs/compressed_image.cpp")
target_compile_options(test_compressed_image PRIVATE "-iquote${BROOK_ROOT}/src/shared")
target_link_libraries(test_compressed_image PRIVATE paging_lz4_host)
add_library(brook_image_checksum SHARED
    "${BROOK_ROOT}/src/tests/test_compressed_image/checksum.cpp"
    "${BROOK_ROOT}/src/kernel/src/fs/compressed_image.cpp")
target_compile_options(brook_image_checksum PRIVATE -O2 "-iquote${BROOK_ROOT}/src/shared")
add_host_test(test_compressed_vfs
    "${BROOK_ROOT}/src/kernel/src/fs/compressed_vfs.cpp"
    "${BROOK_ROOT}/src/kernel/src/fs/compressed_image.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/file_page_cache.cpp")
target_compile_options(test_compressed_vfs PRIVATE -DBROOK_HOST_TEST -ffunction-sections -fdata-sections -Wno-unused-parameter -Wno-attributes
    "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km" "-iquote${BROOK_ROOT}/src/third_party/lz4")
target_link_options(test_compressed_vfs PRIVATE -Wl,--gc-sections)
target_link_libraries(test_compressed_vfs PRIVATE paging_lz4_host)
add_host_test(test_paging_admission)
add_host_test(test_pageable_application_policy)
add_host_test(test_user_access_ranges)
add_host_test(test_fault_frame_reserve)
add_host_test(test_mapping_record_reserve "${BROOK_ROOT}/src/kernel/src/memory/mapping_transaction.cpp")
target_compile_options(test_mapping_record_reserve PRIVATE -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    -Wno-unused-parameter -Wno-attributes -Wno-misleading-indentation
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_mapping_record_reserve PRIVATE -Wl,--gc-sections)
add_host_test(test_unix_stream_vector)
add_host_test(test_unix_stream_queue)
target_compile_options(test_unix_stream_queue PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
set_tests_properties(test_unix_stream_queue PROPERTIES TIMEOUT 60)
add_host_test(test_netlink_route)
add_host_test(test_netlink_endpoint)
add_host_test(test_inotify_core)
add_host_test(test_signal_fp_state)
target_compile_options(test_signal_fp_state PRIVATE -UNDEBUG)
add_host_test(test_process_socket_metadata)
target_compile_options(test_process_socket_metadata PRIVATE -UNDEBUG)
set_tests_properties(test_process_socket_metadata PROPERTIES TIMEOUT 10)
add_host_test(test_process_anonymous_metadata)
target_compile_options(test_process_anonymous_metadata PRIVATE -UNDEBUG)
set_tests_properties(test_process_anonymous_metadata PROPERTIES TIMEOUT 10)
add_host_test(test_socket_identity)
target_compile_options(test_socket_identity PRIVATE -UNDEBUG)
add_host_test(test_scheduler_fd_snapshot)
target_compile_options(test_scheduler_fd_snapshot PRIVATE -UNDEBUG)
set_tests_properties(test_scheduler_fd_snapshot PROPERTIES TIMEOUT 10)
add_host_test(test_proc_inode)
target_compile_options(test_proc_inode PRIVATE -UNDEBUG)
add_host_test(test_proc_wait_info)
target_compile_options(test_proc_wait_info PRIVATE -UNDEBUG)
add_host_test(test_thread_diag)
target_compile_options(test_thread_diag PRIVATE -UNDEBUG)
add_host_test(test_memfd_seals)
target_compile_options(test_memfd_seals PRIVATE -UNDEBUG)
add_host_test(test_shared_irq_registry)
add_host_test(test_ioapic_route)
add_host_test(test_gpu_completion_wait)
add_host_test(test_gpu_completion_event)
add_host_test(test_gpu_control_submit)
add_host_test(test_gpu_compose_packet)
add_host_test(test_gpu_window_quad)
target_compile_options(test_gpu_window_quad PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_gpu_window_peer_retirement)
target_compile_options(test_gpu_window_peer_retirement PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared")
target_compile_options(test_gpu_completion_wait PRIVATE -UNDEBUG)
add_host_test(test_eevdf)
add_host_test(test_mapping_access_timing "${BROOK_ROOT}/src/kernel/src/memory/mapping_access_timing.cpp")
add_host_test(test_audio_service_timing)
add_host_test(test_audio_delivery_timing)
add_host_test(test_hda_speaker_route)
add_host_test(test_hda_probe)
add_host_test(test_hda_observe "${BROOK_ROOT}/src/kernel/src/hda_observe.cpp")
target_compile_options(test_hda_observe PRIVATE -DBROOK_HOST_TEST "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_hda_dma_publish)
add_host_test(test_hda_dell_stream_publish)
add_host_test(test_hda_dell_stream_queue)
add_host_test(test_hda_dell_stream_bdl)
add_host_test(test_hda_dell_stream_memory)
add_host_test(test_hda_dell_stream_composed)
add_host_test(test_hda_dell_stream_owner)
add_host_test(test_hda_dell_audio_bridge)
target_compile_options(test_hda_dell_audio_bridge PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_hda_dell_audio_mixer "${BROOK_ROOT}/src/kernel/src/audio.cpp")
target_compile_options(test_hda_dell_audio_mixer PRIVATE -DBROOK_HOST_TEST -ffunction-sections -fdata-sections "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_hda_dell_audio_mixer PRIVATE -Wl,--gc-sections)
add_host_test(test_hda_dell_audio_pacing "${BROOK_ROOT}/src/kernel/src/audio.cpp")
target_compile_options(test_hda_dell_audio_pacing PRIVATE -DBROOK_HOST_TEST -ffunction-sections -fdata-sections "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_hda_dell_audio_pacing PRIVATE -Wl,--gc-sections)
add_host_test(test_hda_dell_volume "${BROOK_ROOT}/src/kernel/src/audio.cpp")
target_compile_options(test_hda_dell_volume PRIVATE -DBROOK_HOST_TEST -ffunction-sections -fdata-sections "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_hda_dell_volume PRIVATE -Wl,--gc-sections)
add_host_test(test_hda_dell_tone_plan)
add_host_test(test_volume_feedback)
add_host_test(test_audio_pop_mix "${BROOK_ROOT}/src/kernel/src/audio.cpp")
target_compile_options(test_audio_pop_mix PRIVATE -DBROOK_HOST_TEST -ffunction-sections -fdata-sections "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_audio_pop_mix PRIVATE -Wl,--gc-sections)
add_host_test(test_volume_pop_asset)
target_compile_definitions(test_volume_pop_asset PRIVATE BROOK_VOLUME_POP_PATH="${BROOK_ROOT}/src/kernel/assets/volume-pop.s16le")
target_compile_options(test_volume_feedback PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_hda_dell_tone_transaction)
add_host_test(test_hda_dell_tone_buffer)
add_host_test(test_hda_dell_tone_stream)
add_host_test(test_hda_dell_tone_codec)
add_host_test(test_hda_dell_tone_ici)
add_host_test(test_hda_dell_tone_integration)
add_host_test(test_hda_dell_tone_adapter)
add_host_test(test_audio_mix_contributions)
add_host_test(test_posix_mqueue_order)
add_host_test(test_sysv_sem_ops)
add_host_test(test_sysv_sem_service)
set_tests_properties(test_sysv_sem_service PROPERTIES TIMEOUT 20)
add_host_test(test_dsp_write_plan)
add_host_test(test_pipe_write)
add_host_test(test_pipe_poll)
set_tests_properties(test_pipe_poll PROPERTIES TIMEOUT 20)
add_host_test(test_sched_stall)
add_host_test(test_frame_timing)
add_host_test(test_compositor_frame_wait)
add_host_test(test_wm_request_close)
add_host_test(test_frame_timing_runtime)
add_host_test(test_timer_wakeup_timing)
add_host_test(test_wait_stats)
target_compile_options(test_wait_stats PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_wake_scan_handoff)
set_tests_properties(test_wake_scan_handoff PROPERTIES TIMEOUT 20)
add_host_test(test_stable_clock)
set_tests_properties(test_stable_clock PROPERTIES TIMEOUT 20)
add_host_test(test_fault_output)
add_host_test(test_fault_guard_model)
set_tests_properties(test_fault_guard_model PROPERTIES TIMEOUT 20)
set_tests_properties(test_fault_output PROPERTIES TIMEOUT 20)
target_compile_options(test_mapping_access_timing PRIVATE -DBROOK_HOST_TEST "-iquote${BROOK_ROOT}/src/kernel/src")
set_tests_properties(test_eevdf PROPERTIES TIMEOUT 20)
add_host_test(test_runtime_accounting)
add_host_test(test_runtime_debt)
add_host_test(test_sched_lock_trace)
add_host_test(test_compat_census)
add_host_test(test_sched_lock_owner)
add_host_test(test_signal_fd)
set_tests_properties(test_signal_fd PROPERTIES TIMEOUT 20)
add_host_test(test_signal_wait)
add_host_test(test_hard_lockup_model)
add_host_test(test_sched_watchdog_model)
add_host_test(test_stall_record_model)
add_host_test(test_last_gasp_model)
add_host_test(test_highres_deadline)
set_tests_properties(test_sched_lock_owner PROPERTIES TIMEOUT 20)
add_host_test(test_sched_lock_stats)
add_host_test(test_kernel_region)
set_tests_properties(test_kernel_region PROPERTIES TIMEOUT 60)
set_tests_properties(test_sched_lock_stats PROPERTIES TIMEOUT 30)
add_host_test(test_vmalloc_arena)
set_tests_properties(test_vmalloc_arena PROPERTIES TIMEOUT 20)
set_tests_properties(test_sched_lock_trace PROPERTIES TIMEOUT 20)
set_tests_properties(test_runtime_accounting PROPERTIES TIMEOUT 15)
add_host_test(test_smp_boot_policy)
add_host_test(test_gpu_retirement)
add_host_test(test_gpu_upload_backing)
add_host_test(test_gpu_capture)
add_host_test(test_gpu_resource_ids)
target_compile_options(test_gpu_resource_ids PRIVATE -UNDEBUG)
set_tests_properties(test_gpu_resource_ids PROPERTIES TIMEOUT 15)
add_host_test(test_drm_map_tokens)
set_tests_properties(test_drm_map_tokens PROPERTIES TIMEOUT 15)
add_host_test(test_window_surfaces)
target_compile_options(test_window_surfaces PRIVATE
    -Wno-unused-parameter -Wno-attributes -Wno-misleading-indentation -Wno-error=extra
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_window_surfaces PRIVATE -Wl,--gc-sections)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(test_window_surfaces PRIVATE -Wno-error=class-memaccess)
endif()
add_host_test(test_pointer_capture)
target_compile_options(test_pointer_capture PRIVATE
    -Wno-unused-parameter -Wno-attributes -Wno-misleading-indentation -Wno-error=extra
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_pointer_capture PRIVATE -Wl,--gc-sections)
add_host_test(test_gpu_capture_queue)
target_compile_options(test_gpu_capture_queue PRIVATE
    -Wno-unused-parameter -Wno-attributes -Wno-misleading-indentation -Wno-error=extra
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_gpu_capture_queue PRIVATE -Wl,--gc-sections)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(test_gpu_capture_queue PRIVATE -Wno-error=class-memaccess)
endif()
set_tests_properties(test_gpu_capture_queue PROPERTIES TIMEOUT 20)
add_host_test(test_ready_latency)
add_host_test(test_nv_glass_refusal)
target_compile_options(test_nv_glass_refusal PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_glass_capture)
target_compile_options(test_nv_glass_capture PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_nv_dark_capture)
target_compile_options(test_nv_dark_capture PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_glass_snow)
target_compile_options(test_glass_snow PRIVATE "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/tools/vulkan-compositor-pkg")
add_host_test(test_nv_glass_vblank_control)
target_compile_options(test_nv_glass_vblank_control PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/tools/waylandd-pkg")
target_compile_options(test_ready_latency PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
set_tests_properties(test_ready_latency PROPERTIES TIMEOUT 15)
add_host_test(test_sched_run_probe)
target_compile_options(test_sched_run_probe PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_mapping_ranges "${BROOK_ROOT}/src/kernel/src/memory/mapping_ranges.cpp")
target_compile_options(test_mapping_ranges PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
set_tests_properties(test_mapping_ranges PROPERTIES TIMEOUT 15)
add_host_test(test_heap_index "${BROOK_ROOT}/src/kernel/src/memory/heap.cpp")
target_compile_options(test_heap_index PRIVATE
    -DBROOK_HOST_TEST -DBROOK_HEAP_HOST_REGION=0x300000000000ULL
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
set_tests_properties(test_heap_index PROPERTIES TIMEOUT 15)
add_host_test(test_object_cache)
set_tests_properties(test_object_cache PROPERTIES TIMEOUT 15)
add_host_test(test_module_sections)
target_compile_options(test_module_sections PRIVATE
    -Wno-unused-parameter -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_module_sections PRIVATE -Wl,--gc-sections)
set_tests_properties(test_module_sections PROPERTIES TIMEOUT 15)
add_host_test(test_desktop_task_manager)
target_compile_options(test_desktop_task_manager PRIVATE
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_desktop_task_manager PRIVATE -Wl,--gc-sections)
set_tests_properties(test_desktop_task_manager PROPERTIES TIMEOUT 15)
add_host_test(test_virtio_net_tx)
target_compile_options(test_virtio_net_tx PRIVATE
    -Wno-unused-parameter -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_virtio_net_tx PRIVATE -Wl,--gc-sections)
set_tests_properties(test_virtio_net_tx PROPERTIES TIMEOUT 15)
add_host_test(test_i219_recovery)
add_host_test(test_e1000)
target_compile_options(test_e1000 PRIVATE
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_e1000 PRIVATE -Wl,--gc-sections)
set_tests_properties(test_e1000 PROPERTIES TIMEOUT 15)
add_host_test(test_kvmclock_stable)
target_compile_options(test_kvmclock_stable PRIVATE
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_kvmclock_stable PRIVATE -Wl,--gc-sections)
set_tests_properties(test_kvmclock_stable PROPERTIES TIMEOUT 15)
add_host_test(test_posix_timer_clock)
target_compile_options(test_posix_timer_clock PRIVATE
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_posix_timer_clock PRIVATE -Wl,--gc-sections)
set_tests_properties(test_posix_timer_clock PROPERTIES TIMEOUT 15)
add_host_test(test_audio_delivery "${BROOK_ROOT}/src/kernel/src/audio.cpp"
    "${BROOK_ROOT}/src/tests/test_audio_delivery/hda_clock.cpp")
target_compile_options(test_audio_delivery PRIVATE
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_audio_delivery PRIVATE -Wl,--gc-sections)
# The virtual-time mixer matrix is CPU intensive, with real thread rendezvous
# in the delivery cases. Parallel CTest CPU contention can exhaust the existing
# 45-second watchdog without a mixer failure. Run the complete matrix alone.
set_tests_properties(test_audio_delivery PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
add_host_test(test_user_copy
    "${BROOK_ROOT}/src/kernel/src/user_copy_fault.cpp"
    "${BROOK_ROOT}/src/kernel/src/user_copy.S"
)
target_compile_options(test_user_copy PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
set_tests_properties(test_user_copy PROPERTIES TIMEOUT 15)
add_host_test(test_virgl_submit)
add_host_test(test_busybox_lookup)
add_host_test(test_launcher_command)

add_host_test(test_tcp_flight_control)
target_compile_options(test_tcp_flight_control PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_arp_reply)
target_compile_options(test_arp_reply PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")

add_host_test(test_tcp
    "${BROOK_ROOT}/src/kernel/src/tcp.cpp"
)
target_compile_options(test_tcp PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
    -DBROOK_HOST_TEST
)
add_host_test(test_tcp_receive_fuzz
    "${BROOK_ROOT}/src/kernel/src/tcp.cpp"
)
target_compile_options(test_tcp_receive_fuzz PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
    -DBROOK_HOST_TEST
)

# Real syscall handlers against a fake user address space. Handlers must reach
# user memory only through the checked copies; see harness.h.
add_host_test(test_syscall_user_memory
    "${BROOK_ROOT}/src/kernel/src/intel_bdw_wait_queue.cpp"
    "${BROOK_ROOT}/src/kernel/src/wait_stats.cpp"
    "${BROOK_ROOT}/src/kernel/src/process_namespaces.cpp"
    "${BROOK_ROOT}/src/kernel/src/pid_namespace.cpp"
    "${BROOK_ROOT}/src/kernel/src/shell_service.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/input_wm.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/dir_open.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/rw.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/socket.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/unix.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/process.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/memfd.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/wait.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/race.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/ioctl.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/grab.cpp"
    "${BROOK_ROOT}/src/tests/test_syscall_user_memory/fakes.cpp")
target_compile_options(test_syscall_user_memory PRIVATE -DBROOK_HOST_TEST -DBROOK_HOST_TEST_GPU_WAIT_REGISTRY
    -ffunction-sections -fdata-sections -Wno-unused-function -Wno-unused-variable -Wno-unused-parameter
    -Wno-attributes -Wno-missing-field-initializers
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km" "-iquote${BROOK_ROOT}/src/tests/test_syscall_user_memory")
target_link_options(test_syscall_user_memory PRIVATE -Wl,--gc-sections)
set_tests_properties(test_syscall_user_memory PROPERTIES TIMEOUT 20)

# Real syscall_epoll.cpp under pthreads: per-instance locking, nested
# readiness, ctl/wait races and close during wait.
add_host_test(test_epoll_instance_lock
    "${BROOK_ROOT}/src/kernel/src/intel_bdw_wait_queue.cpp"
    "${BROOK_ROOT}/src/kernel/src/wait_stats.cpp")
target_compile_options(test_epoll_instance_lock PRIVATE -DBROOK_HOST_TEST -DBROOK_HOST_TEST_GPU_WAIT_REGISTRY
    -ffunction-sections -fdata-sections -Wno-unused-function -Wno-unused-variable -Wno-unused-parameter
    -Wno-attributes -Wno-missing-field-initializers -Wno-misleading-indentation
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_compile_options(test_epoll_instance_lock PRIVATE $<$<CXX_COMPILER_ID:GNU>:-Wno-class-memaccess>)
target_link_options(test_epoll_instance_lock PRIVATE -Wl,--gc-sections)
set_tests_properties(test_epoll_instance_lock PROPERTIES TIMEOUT 60)

add_host_test(test_socket_lifetime "${BROOK_ROOT}/src/kernel/src/tcp.cpp"
    "${BROOK_ROOT}/src/kernel/src/sync/kmutex.cpp")
target_compile_options(test_socket_lifetime PRIVATE -DBROOK_HOST_TEST -DBROOK_SOCKET_LIFETIME_TEST
    -ffunction-sections -fdata-sections -Wno-unused-function -Wno-unused-variable -Wno-unused-parameter -Wno-attributes -Wno-misleading-indentation
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_compile_options(test_socket_lifetime PRIVATE $<$<CXX_COMPILER_ID:GNU>:-Wno-class-memaccess>)
target_link_options(test_socket_lifetime PRIVATE -Wl,--gc-sections)
set_tests_properties(test_socket_lifetime PROPERTIES TIMEOUT 20)

add_host_test(test_system_message_queue "${BROOK_ROOT}/src/kernel/src/system_message.cpp")
target_compile_options(test_system_message_queue PRIVATE -DBROOK_HOST_TEST)
add_host_test(test_scheduler_oom)
target_compile_options(test_scheduler_oom PRIVATE -DBROOK_HOST_TEST -Wno-attributes -Wno-unused-function -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_scheduler_oom PRIVATE -Wl,--gc-sections)
add_host_test(test_oom_worker)
target_compile_options(test_oom_worker PRIVATE -DBROOK_HOST_TEST -Wno-attributes -Wno-misleading-indentation
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_oom_policy)
add_host_test(test_system_message "${BROOK_ROOT}/tools/brook-message-pkg/message_format.c")
target_compile_options(test_system_message PRIVATE "-iquote${BROOK_ROOT}/src/shared")

add_host_test(test_kmutex)
add_host_test(test_krwlock)
add_host_test(test_ksemaphore)

# Real-code cooperative cancellation/lifetime harness for KMutex and KRwLock.
# Scheduler transitions are modeled; queueing, grants and references are actual
# kernel code. BROOK_HOST_TEST neutralises privileged guard instructions.
add_host_test(test_krwlock_cleanup
    "${BROOK_ROOT}/src/kernel/src/sync/kmutex.cpp"
    "${BROOK_ROOT}/src/kernel/src/sync/krwlock.cpp"
)
target_compile_options(test_krwlock_cleanup PRIVATE
    -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/tests/test_krwlock_cleanup/shim"
    "-iquote${BROOK_ROOT}/src/kernel/src"
)
# Lost-wakeup regression (task #90): the real scheduler block/unblock bodies and
# the real KMutex/KRwLock code, driven single-threaded through every order of an
# outer wake and a lock grant around a contended wait.
add_host_test(test_lock_wake_latch
    "${BROOK_ROOT}/src/kernel/src/sync/kmutex.cpp"
    "${BROOK_ROOT}/src/kernel/src/sync/krwlock.cpp"
    "${BROOK_ROOT}/src/kernel/src/sync/ksemaphore.cpp"
)
target_compile_options(test_lock_wake_latch PRIVATE
    -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/tests/test_lock_wake_latch/shim"
    "-iquote${BROOK_ROOT}/src/kernel/src"
)
add_host_test(test_futex_pool)
add_host_test(test_pi_wait_graph)
target_compile_options(test_pi_wait_graph PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_pi_dispatch)
target_compile_options(test_pi_dispatch PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
target_compile_options(test_futex_pool PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src"
)
add_host_test(test_futex_waitv)
target_compile_options(test_futex_waitv PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_fd_table)
# The full suite includes stress tests. For local iteration use ctest -LE stress,
# then run the stress tests separately with ctest -L stress -j1.
set_tests_properties(test_fd_table PROPERTIES LABELS stress TIMEOUT 600)
add_host_test(test_record_locks
    "${BROOK_ROOT}/src/kernel/src/record_locks.cpp"
    "${BROOK_ROOT}/src/kernel/src/file_locks.cpp"
)
target_compile_options(test_record_locks PRIVATE
    -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_compile_options(test_fd_table PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src"
)
add_host_test(test_loopback)
target_compile_options(test_loopback PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src"
)
add_host_test(test_user_sched)
target_compile_options(test_user_sched PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
# int30p: sched_yield fast path and SMT-aware idle placement (+ dispatch model).
add_host_test(test_sched_cpu_select)
target_compile_options(test_sched_cpu_select PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_sched_policy
    "${BROOK_ROOT}/src/kernel/src/sched_policy.cpp"
)
target_compile_options(test_sched_policy PRIVATE
    "-iquote${BROOK_ROOT}/src/kernel/src"
)

# ---------------------------------------------------------------------------
# Scheduler module shared libraries (.so) for dlopen-based testing
# ---------------------------------------------------------------------------

add_library(sched_rr SHARED "${BROOK_ROOT}/src/modules/sched_rr.cpp")
target_include_directories(sched_rr PRIVATE "${BROOK_ROOT}/src/kernel/src")
set_target_properties(sched_rr PROPERTIES PREFIX "lib" SUFFIX ".so")

add_library(sched_mlfq SHARED "${BROOK_ROOT}/src/modules/sched_mlfq.cpp")
target_include_directories(sched_mlfq PRIVATE "${BROOK_ROOT}/src/kernel/src")
set_target_properties(sched_mlfq PROPERTIES PREFIX "lib" SUFFIX ".so")

add_library(sched_eevdf SHARED "${BROOK_ROOT}/src/modules/sched_eevdf.cpp")
target_include_directories(sched_eevdf PRIVATE "${BROOK_ROOT}/src/kernel/src")
set_target_properties(sched_eevdf PROPERTIES PREFIX "lib" SUFFIX ".so")
target_compile_definitions(sched_eevdf PRIVATE BROOK_EEVDF_NORMAL_REQUEST_NS=${BROOK_EEVDF_NORMAL_REQUEST_NS})
target_compile_definitions(test_eevdf PRIVATE BROOK_EEVDF_NORMAL_REQUEST_NS=${BROOK_EEVDF_NORMAL_REQUEST_NS})
add_dependencies(test_eevdf sched_eevdf)
target_link_libraries(test_eevdf PRIVATE ${CMAKE_DL_LIBS})
add_test(NAME test_eevdf_module COMMAND test_eevdf "$<TARGET_FILE:sched_eevdf>")
set_tests_properties(test_eevdf_module PROPERTIES TIMEOUT 20)

# test_sched_modules — dlopen-based test that loads the .so modules
add_executable(test_sched_modules
    "${BROOK_ROOT}/src/tests/test_sched_modules/main.cpp"
)
target_compile_options(test_sched_modules PRIVATE
    -Wall -Wextra -Werror -O2
    "-iquote${BROOK_ROOT}/src/kernel/src"
)
target_link_libraries(test_sched_modules PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(test_sched_modules PROPERTIES ENABLE_EXPORTS ON)
add_dependencies(test_sched_modules sched_rr sched_mlfq)

# Pass .so paths to the test binary.
add_test(NAME test_sched_modules
    COMMAND test_sched_modules
        "$<TARGET_FILE:sched_rr>"
        "$<TARGET_FILE:sched_mlfq>"
)

# Ext2 filesystem structure tests (run against a real ext2 disk image)
add_executable(test_ext2
    "${BROOK_ROOT}/src/tests/test_ext2/main.cpp"
)
target_compile_options(test_ext2 PRIVATE -Wall -Wextra -Werror -O2)
add_test(NAME test_ext2
    COMMAND test_ext2 "${BROOK_ROOT}/brook_ext2_disk.img"
)

# Actual page-table walks and ownership transitions with aligned host frames.
# Platform/PMM, heap and filesystem/scheduler finalizers are instrumented.
# Address-space queues and page-table ownership transitions run actual code.
add_host_test(test_vmm_leaf
    "${BROOK_ROOT}/src/kernel/src/memory/pageable_memory.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/page_store.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/compressed_page_pool.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/virtual_memory.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/address_space.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/exec_page_cache.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/mapping_transaction.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/file_mapping_registry.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/file_object.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/mapping_ranges.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/user_mapping.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/mapping_access_timing.cpp"
)
target_compile_options(test_vmm_leaf PRIVATE
    "-iquote${BROOK_ROOT}/src/third_party/lz4"
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_vmm_leaf PRIVATE -Wl,--gc-sections)
set_tests_properties(test_vmm_leaf PROPERTIES LABELS stress)
add_test(NAME test_nv_bar1_fault COMMAND test_vmm_leaf --bar1-fault)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(test_vmm_leaf PRIVATE -Wno-error=class-memaccess -Wno-error=attributes -Wno-error=array-bounds)
endif()

# Actual canonical cache adoption under simultaneous independent-open misses.
add_host_test(test_file_page_cache
    "${BROOK_ROOT}/src/kernel/src/memory/file_page_cache.cpp"
)
target_compile_options(test_file_page_cache PRIVATE
    -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)

# Real PMM counters/bitmap, with a bounded descriptor fixture and no real TLBs.
add_host_test(test_pmm_refs
    "${BROOK_ROOT}/src/kernel/src/memory/physical_memory.cpp"
)
target_compile_options(test_pmm_refs PRIVATE
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
target_link_options(test_pmm_refs PRIVATE -Wl,--gc-sections)

add_host_test(test_file_object
    "${BROOK_ROOT}/src/kernel/src/memory/file_object.cpp"
)
set_tests_properties(test_file_object PROPERTIES TIMEOUT 30)
target_compile_options(test_file_object PRIVATE
    -DBROOK_HOST_TEST
    -DBROOK_HOST_USER_COPY_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)

# Dynamic VFS pin bindings and identity aggregation; actual registry core.
add_host_test(test_mapping_pins
    "${BROOK_ROOT}/src/kernel/src/memory/mapping_pin_registry.cpp"
)
target_compile_options(test_mapping_pins PRIVATE
    -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)

# Same bounded frame walker used by timer and context-switch profiling.
add_host_test(test_profiler_stack)
target_compile_options(test_profiler_stack PRIVATE
    -UNDEBUG
    "-iquote${BROOK_ROOT}/src/kernel/src"
)

# Saved-ID transitions and all-or-nothing unprivileged credential changes.
add_host_test(test_credential_ids)
add_host_test(test_user_namespace)
add_host_test(test_pid_namespace_ids)
add_host_test(test_pid_namespace_admission "${BROOK_ROOT}/src/kernel/src/pid_namespace.cpp")
target_compile_options(test_pid_namespace_admission PRIVATE -UNDEBUG -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_pidfd_policy "${BROOK_ROOT}/src/kernel/src/pid_namespace.cpp")
target_compile_options(test_pidfd_policy PRIVATE -UNDEBUG -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_seccomp "${BROOK_ROOT}/src/kernel/src/seccomp_bpf.cpp")
target_compile_options(test_seccomp PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_user_credentials)
target_compile_options(test_user_credentials PRIVATE -UNDEBUG -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_libraries(test_user_credentials PRIVATE Threads::Threads)

# Actual ELF loader/range metadata; host frames model the user page table.
add_host_test(test_elf_loader
    "${BROOK_ROOT}/src/kernel/src/elf_loader.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/exec_page_cache.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/mapping_ranges.cpp"
)
target_compile_options(test_elf_loader PRIVATE
    -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)

add_host_test(test_exec_page_cache
    "${BROOK_ROOT}/src/kernel/src/memory/exec_page_cache.cpp"
)
target_compile_options(test_exec_page_cache PRIVATE
    -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
)
# Eight adopters and a trimmer contend on the real ticket lock. Scheduling
# extra CTest jobs can deschedule a ticket holder while its waiters burn CPUs.
# Preserve all workers and iterations, but reserve the test run for them.
set_tests_properties(test_exec_page_cache PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)

add_host_test(test_pmm_drain_policy)
target_compile_options(test_pmm_drain_policy PRIVATE
    -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
)

add_host_test(test_shutdown_serial "${BROOK_ROOT}/src/kernel/src/klog.cpp")
target_compile_options(test_shutdown_serial PRIVATE -UNDEBUG -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_shutdown_serial PRIVATE -Wl,--gc-sections)

add_host_test(test_shutdown_service_escalation)
target_compile_options(test_shutdown_service_escalation PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_launch_feedback)
target_compile_options(test_launch_feedback PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_input_preferences)
add_host_test(test_input_origin "${BROOK_ROOT}/src/kernel/src/input.cpp")
target_compile_options(test_input_origin PRIVATE -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km")
find_program(CURSOR_PYTHON3 python3 REQUIRED NO_CACHE)
include("${BROOK_ROOT}/cmake/CursorArtwork.cmake")
brook_cursor_artwork("${CURSOR_PYTHON3}")
add_host_test(test_cursor_composition
    "${BROOK_ROOT}/src/kernel/src/cursor_artwork.cpp"
    "${CMAKE_CURRENT_BINARY_DIR}/cursor_artwork_data.inc")
target_include_directories(test_cursor_composition PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_options(test_cursor_composition PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_desktop_metrics)
add_host_test(test_display_output)
target_compile_options(test_display_output PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_desktop_overlay_regions)
add_host_test(test_desktop_overlay_surfaces)
add_host_test(test_global_shortcuts)
add_host_test(test_audio_settings)
add_host_test(test_media_keys)
target_compile_options(test_media_keys PRIVATE "-iquote${BROOK_ROOT}/src/drivers/xhci" "-iquote${BROOK_ROOT}/src/kernel/src")
target_compile_options(test_audio_settings PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
target_compile_options(test_global_shortcuts PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_snip_state)
target_compile_options(test_snip_state PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_png_encode)
target_compile_options(test_png_encode PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
set_tests_properties(test_png_encode PROPERTIES TIMEOUT 60)

add_host_test(test_synaptics_touchpad)
target_compile_options(test_synaptics_touchpad PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_synaptics_tap)
target_compile_options(test_synaptics_tap PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
target_compile_options(test_desktop_metrics PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_wayland_provider)
target_compile_options(test_wayland_provider PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_taskbar_volume)
add_host_test(test_chrome_alpha)
add_host_test(test_brook_theme)
add_host_test(test_system_notification)
target_compile_options(test_system_notification PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_chrome_layout)
target_compile_options(test_chrome_layout PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_chrome_surface)
target_compile_options(test_chrome_surface PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

# Chrome golden images: the freestanding display list builders and executor,
# with the chrome fonts and icon masks baked exactly as the kernel bakes them.
set(CHROME_FONT_TTF "")
if(DEFINED ENV{BROOK_DESKTOP_FONT_TTF} AND EXISTS "$ENV{BROOK_DESKTOP_FONT_TTF}")
    set(CHROME_FONT_TTF "$ENV{BROOK_DESKTOP_FONT_TTF}")
elseif(DEFINED ENV{HACK_FONT_TTF} AND EXISTS "$ENV{HACK_FONT_TTF}")
    set(CHROME_FONT_TTF "$ENV{HACK_FONT_TTF}")
endif()
find_program(CHROME_PYTHON3 python3 NO_CACHE)
if(CHROME_FONT_TTF AND CHROME_PYTHON3)
    set(CHROME_FONT_SOURCES "")
    set(CHROME_MONO_TTF "")
    if(DEFINED ENV{HACK_FONT_TTF} AND EXISTS "$ENV{HACK_FONT_TTF}")
        set(CHROME_MONO_TTF "$ENV{HACK_FONT_TTF}")
    endif()
    include("${BROOK_ROOT}/cmake/ChromeFonts.cmake")
    brook_chrome_fonts(CHROME_FONT_SOURCES "${CHROME_PYTHON3}" "${CHROME_FONT_TTF}" "${CHROME_MONO_TTF}"
                       "${CMAKE_CURRENT_BINARY_DIR}")
    add_host_test(test_chrome_goldens
        "${BROOK_ROOT}/src/kernel/src/chrome_raster.cpp"
        "${BROOK_ROOT}/src/kernel/src/chrome_frame.cpp"
        "${BROOK_ROOT}/src/kernel/src/chrome_shell.cpp"
        "${BROOK_ROOT}/src/kernel/src/chrome_launcher.cpp"
        "${BROOK_ROOT}/src/kernel/src/launcher_model.cpp"
        "${BROOK_ROOT}/src/kernel/src/chrome_snip.cpp"
        ${CHROME_FONT_SOURCES})
    target_compile_options(test_chrome_goldens PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    target_compile_definitions(test_chrome_goldens PRIVATE
        BROOK_CHROME_GOLDENS="${BROOK_ROOT}/src/tests/goldens/chrome")
    set_tests_properties(test_chrome_goldens PROPERTIES TIMEOUT 120)
    add_host_test(test_snip_render
        "${BROOK_ROOT}/src/kernel/src/chrome_raster.cpp"
        "${BROOK_ROOT}/src/kernel/src/chrome_snip.cpp"
        ${CHROME_FONT_SOURCES})
    target_compile_options(test_snip_render PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    set_tests_properties(test_snip_render PROPERTIES TIMEOUT 60)
else()
    message(WARNING "Desktop font or python3 not found: test_chrome_goldens is not built (run from nix-shell)")
endif()
target_compile_options(test_taskbar_volume PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_launcher_power)
add_host_test(test_launcher_model "${BROOK_ROOT}/src/kernel/src/launcher_model.cpp")
target_compile_options(test_launcher_model PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
target_compile_options(test_launcher_power PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_clearwater_registration)
target_compile_options(test_clearwater_registration PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")


add_host_test(test_debug_log_ring "${BROOK_ROOT}/src/kernel/src/debug_overlay.cpp")
target_compile_options(test_debug_log_ring PRIVATE -UNDEBUG -DBROOK_HOST_TEST -DBROOK_DEBUG_RING_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")

add_host_test(test_debug_hardware "${BROOK_ROOT}/src/kernel/src/debug_hardware.cpp" "${BROOK_ROOT}/src/kernel/src/usb_boot_health.cpp")
add_host_test(test_debug_hardware_recovery "${BROOK_ROOT}/src/kernel/src/debug_hardware.cpp" "${BROOK_ROOT}/src/kernel/src/usb_boot_health.cpp")
add_host_test(test_panic_snapshot)
target_compile_options(test_panic_snapshot PRIVATE -UNDEBUG -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_compile_definitions(test_debug_hardware_recovery PRIVATE BROOK_SSD_AUTO_RECOVERY=1)
add_host_test(test_recovery_debug_policy)
add_host_test(test_debug_bridge_v3_policy)
target_compile_options(test_debug_bridge_v3_policy PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_session_lock "${BROOK_ROOT}/src/kernel/src/session_lock_crypto.cpp"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher.c")
target_compile_options(test_session_lock PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/third_party/monocypher")
add_host_test(test_display_power)
target_compile_options(test_display_power PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_inventory)
target_compile_options(test_intel_bdw_inventory PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_pch_watchdog_inventory)
target_compile_options(test_intel_pch_watchdog_inventory PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_pci_config_access)
add_host_test(test_loader_breadcrumb)
target_compile_options(test_loader_breadcrumb PRIVATE "-iquote${BROOK_ROOT}/src/bootloader/src")
add_test(NAME test_loader_closure COMMAND python3 "${BROOK_ROOT}/scripts/test_loader_closure.py")
add_host_test(test_intel_bdw_blitter)
target_compile_options(test_intel_bdw_blitter PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_forcewake)
target_compile_options(test_intel_bdw_forcewake PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_forcewake_ack)
target_compile_options(test_intel_bdw_forcewake_ack PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_core_autodump_policy)
target_compile_options(test_core_autodump_policy PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_core_autodump_destination)
target_compile_options(test_core_autodump_destination PRIVATE
    -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_core_autodump_destination PRIVATE -Wl,--gc-sections)
add_host_test(test_core_dump)
target_compile_options(test_core_dump PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_core_live_dump)
target_compile_options(test_core_live_dump PRIVATE
    -UNDEBUG -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_core_live_dump PRIVATE -Wl,--gc-sections)
add_host_test(test_intel_bdw_ggtt_bind)
target_compile_options(test_intel_bdw_ggtt_bind PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_ggtt_space)
target_compile_options(test_intel_bdw_ggtt_space PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_scanout)
target_compile_options(test_intel_bdw_scanout PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_gtt_probe)
target_compile_options(test_intel_bdw_gtt_probe PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_scanout_observe "${BROOK_ROOT}/src/kernel/src/intel_bdw_scanout.cpp")
target_compile_definitions(test_intel_bdw_scanout_observe PRIVATE BROOK_SSD_AUTO_RECOVERY)
target_compile_options(test_intel_bdw_scanout_observe PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_intel_dmar_gpu)
target_compile_options(test_intel_dmar_gpu PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_vtd_probe)
target_compile_options(test_intel_vtd_probe PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_vtd_observe "${BROOK_ROOT}/src/kernel/src/intel_vtd_observe.cpp")
target_compile_definitions(test_intel_vtd_observe PRIVATE BROOK_SSD_AUTO_RECOVERY)
target_compile_options(test_intel_vtd_observe PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_compile_options(test_debug_hardware PRIVATE -UNDEBUG -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_compile_options(test_debug_hardware_recovery PRIVATE -UNDEBUG -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")

add_host_test(test_bridge_presence)
add_host_test(test_debug_epoch "${BROOK_ROOT}/src/kernel/src/debug_epoch.cpp")
target_compile_options(test_debug_epoch PRIVATE -UNDEBUG -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")

add_host_test(test_launch_history)
target_compile_options(test_launch_history PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

# Shared component walker: symlink/dotdot ordering, search and typed failures.
# Production FatFs object adapter on a disposable FAT16 image.
if(NOT DEFINED CMAKE_C_COMPILER AND DEFINED ENV{HOST_CC})
    set(CMAKE_C_COMPILER "$ENV{HOST_CC}" CACHE FILEPATH "Wrapped host C compiler")
endif()
enable_language(C)
include("${BROOK_ROOT}/cmake/PrepareFatFs.cmake")
set(FATFS_OBJECT_HOST_DIR "${CMAKE_CURRENT_BINARY_DIR}/fatfs-object-adapter")
brook_prepare_fatfs("${FATFS_OBJECT_HOST_DIR}")
add_executable(test_fat_object_adapter
    "${BROOK_ROOT}/src/tests/test_fat_object_adapter/main.cpp"
    "${FATFS_OBJECT_HOST_DIR}/ff.c" "${FATFS_OBJECT_HOST_DIR}/ffunicode.c")
target_include_directories(test_fat_object_adapter PRIVATE "${FATFS_OBJECT_HOST_DIR}")
target_compile_options(test_fat_object_adapter PRIVATE -UNDEBUG)
target_compile_options(test_fat_object_adapter PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Werror>")
target_compile_options(test_fat_object_adapter PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_test(NAME test_fat_object_adapter COMMAND python3 "${BROOK_ROOT}/src/tests/test_fat_object_adapter/run.py" "$<TARGET_FILE:test_fat_object_adapter>")
set_tests_properties(test_fat_object_adapter PROPERTIES TIMEOUT 60)
add_host_test(test_fat_drive "${BROOK_ROOT}/src/kernel/src/fatfs_glue.cpp"
    "${BROOK_ROOT}/src/kernel/src/klog.cpp")
target_include_directories(test_fat_drive PRIVATE "${FATFS_OBJECT_HOST_DIR}")
target_compile_options(test_fat_drive PRIVATE -UNDEBUG -DBROOK_HOST_TEST -DBROOK_GENERIC_ESP_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_fat_drive PRIVATE -Wl,--gc-sections)
add_executable(test_generic_esp_publish
    "${BROOK_ROOT}/src/tests/test_generic_esp_publish/main.cpp"
    "${BROOK_ROOT}/src/kernel/src/generic_esp_publication.cpp"
    "${BROOK_ROOT}/src/third_party/lz4/lz4.c"
    "${FATFS_OBJECT_HOST_DIR}/ff.c" "${FATFS_OBJECT_HOST_DIR}/ffunicode.c")
target_include_directories(test_generic_esp_publish PRIVATE "${FATFS_OBJECT_HOST_DIR}"
    "${BROOK_ROOT}/src/third_party/monocypher" "${BROOK_ROOT}/src/third_party/lz4")
target_compile_definitions(test_generic_esp_publish PRIVATE BROOK_GENERIC_INSTALL=1
    BROOK_GENERIC_UPDATE_PUBLIC_KEY="2a00000000000000000000000000000000000000000000000000000000000000")
target_compile_options(test_generic_esp_publish PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared/inc_km"
    "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Werror>")
add_test(NAME test_generic_esp_publish COMMAND python3
    "${BROOK_ROOT}/src/tests/test_generic_esp_publish/run.py" "$<TARGET_FILE:test_generic_esp_publish>")
set_tests_properties(test_generic_esp_publish PROPERTIES TIMEOUT 130)
add_executable(test_fat_objects
    "${BROOK_ROOT}/src/tests/test_fat_objects/main.cpp"
    "${BROOK_ROOT}/src/kernel/src/fat_image_device.cpp"
    "${FATFS_OBJECT_HOST_DIR}/ff.c" "${FATFS_OBJECT_HOST_DIR}/ffunicode.c")
target_include_directories(test_fat_objects PRIVATE "${FATFS_OBJECT_HOST_DIR}")
target_compile_options(test_fat_objects PRIVATE -UNDEBUG -DBROOK_HOST_TEST -DBROOK_SSD_GUARD_CHECK
    -DBROOK_SSD_GUARD_TRANSACTION -DBROOK_SSD_GUARD_COMPLETION -DBROOK_SSD_AUTO_RECOVERY
    -DBROOK_SSD_GUARDED_DESKTOP -ffunction-sections -fdata-sections)
target_compile_options(test_fat_objects PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Werror;-Wno-unused-function;-Wno-unused-parameter;-Wno-attributes>")
target_compile_options(test_fat_objects PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_fat_objects PRIVATE -Wl,--gc-sections)
target_link_libraries(test_fat_objects PRIVATE Threads::Threads)
add_test(NAME test_fat_objects COMMAND python3 "${BROOK_ROOT}/src/tests/test_fat_objects/run.py" "$<TARGET_FILE:test_fat_objects>")
set_tests_properties(test_fat_objects PROPERTIES TIMEOUT 60)
add_executable(test_ext2_objects "${BROOK_ROOT}/src/tests/test_ext2_objects/main.cpp"
    "${BROOK_ROOT}/src/kernel/src/fs_context.cpp"
    "${BROOK_ROOT}/src/kernel/src/vfs.cpp" "${BROOK_ROOT}/src/kernel/src/memory/mapping_pin_registry.cpp")
target_link_libraries(test_ext2_objects PRIVATE Threads::Threads)
add_test(NAME test_ext2_objects COMMAND python3 "${BROOK_ROOT}/src/tests/test_ext2_objects/run.py" "$<TARGET_FILE:test_ext2_objects>")
target_compile_options(test_ext2_objects PRIVATE -Wall -Wextra -Werror -Wno-unused-function -UNDEBUG -DBROOK_HOST_TEST
    -DBROOK_GENERIC_INSTALL=1
    -ffunction-sections -fdata-sections -Wno-unused-parameter -Wno-attributes
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_ext2_objects PRIVATE -Wl,--gc-sections)
set_tests_properties(test_ext2_objects PROPERTIES TIMEOUT 60)
add_host_test(test_compat_paths)
target_compile_options(test_compat_paths PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_mount_namespace_state)
target_compile_options(test_mount_namespace_state PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
set_tests_properties(test_mount_namespace_state PROPERTIES TIMEOUT 20)
add_host_test(test_vfs_object_refs)
target_compile_options(test_vfs_object_refs PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_retained_path_walk)
target_compile_options(test_retained_path_walk PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_path_walk)
target_compile_options(test_path_walk PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_lifecycle_channel)
target_compile_options(test_lifecycle_channel PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
set_tests_properties(test_lifecycle_channel PROPERTIES TIMEOUT 15)

add_host_test(test_process_destroy)
add_host_test(test_process_ids)
target_compile_options(test_process_ids PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
set_tests_properties(test_process_ids PROPERTIES TIMEOUT 15)

add_host_test(test_write_admission "${BROOK_ROOT}/src/kernel/src/device.cpp"
    "${BROOK_ROOT}/src/kernel/src/gpt.cpp")
add_host_test(test_device_generic_storage "${BROOK_ROOT}/src/kernel/src/device.cpp"
    "${BROOK_ROOT}/src/kernel/src/gpt.cpp")
target_compile_options(test_device_generic_storage PRIVATE -UNDEBUG -DBROOK_HOST_TEST -DBROOK_GENERIC_ESP_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_test(NAME test_device_generic_esp_writer COMMAND test_device_generic_storage esp)
add_test(NAME test_device_generic_checked_mount COMMAND test_device_generic_storage pin)
add_test(NAME test_device_generic_removable COMMAND test_device_generic_storage removable)
set_tests_properties(test_device_generic_removable PROPERTIES TIMEOUT 15)
add_test(NAME test_device_generic_checked_reservation COMMAND test_device_generic_storage reserve)
add_test(NAME test_device_generic_checked_lease_conflict COMMAND test_device_generic_storage reserve-conflict)
add_test(NAME test_device_generic_checked_stale_epoch COMMAND test_device_generic_storage reserve-stale)
add_test(NAME test_device_generic_checked_ro_publication COMMAND test_device_generic_storage reserve-mounted)
foreach(mode marker marker-short marker-flush-fail marker-stale live live-dirty-flush live-clean-readback)
    add_test(NAME test_device_generic_checked_${mode} COMMAND test_device_generic_storage ${mode})
    set_tests_properties(test_device_generic_checked_${mode} PROPERTIES TIMEOUT 15)
endforeach()
set_tests_properties(test_device_generic_storage test_device_generic_checked_mount
    test_device_generic_checked_reservation test_device_generic_checked_lease_conflict
    test_device_generic_checked_stale_epoch test_device_generic_checked_ro_publication PROPERTIES TIMEOUT 15)
add_host_test(test_block_write_leases)
add_host_test(test_usb_disk_seal_map)
add_host_test(test_volume_probe)
target_compile_options(test_volume_probe PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_test(NAME test_volume_probe_blkid
    COMMAND python3 "${BROOK_ROOT}/src/tests/test_volume_probe/run.py"
            "$<TARGET_FILE:test_volume_probe>" "${BROOK_ROOT}/build/ntfs-fixtures")
target_compile_options(test_usb_disk_seal_map PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
target_compile_options(test_block_write_leases PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_seek_position)
target_compile_options(test_seek_position PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_writable_desktop_plan)
target_compile_options(test_writable_desktop_plan PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_executable(test_writable_desktop "${BROOK_ROOT}/src/tests/test_writable_desktop/main.cpp"
    "${BROOK_ROOT}/src/kernel/src/writable_desktop.cpp")
target_compile_options(test_writable_desktop PRIVATE -Wall -Wextra -Werror -O2 -DBROOK_HOST_TEST
    -DBROOK_GENERIC_INSTALL=1
    "-iquote${BROOK_ROOT}/src/kernel/src")
add_test(NAME test_writable_desktop COMMAND python3 "${BROOK_ROOT}/src/tests/test_writable_desktop/run.py" "$<TARGET_FILE:test_writable_desktop>")
set_tests_properties(test_writable_desktop PROPERTIES TIMEOUT 90)
target_compile_options(test_write_admission PRIVATE -UNDEBUG -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_write_admission PRIVATE -Wl,--gc-sections)
set_tests_properties(test_write_admission PROPERTIES TIMEOUT 15)
add_host_test(test_shutdown)
target_compile_options(test_shutdown PRIVATE -UNDEBUG -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_shutdown PRIVATE -Wl,--gc-sections)
set_tests_properties(test_shutdown PROPERTIES TIMEOUT 15)
add_executable(test_shutdown_large_data "${BROOK_ROOT}/src/tests/test_shutdown/main.cpp")
target_compile_options(test_shutdown_large_data PRIVATE -UNDEBUG -DBROOK_HOST_TEST -DBROOK_AHCI_WRITE_TEST_HOOKS
    -ffunction-sections -fdata-sections "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_shutdown_large_data PRIVATE -Wl,--gc-sections)
add_test(NAME test_shutdown_large_data COMMAND test_shutdown_large_data)
set_tests_properties(test_shutdown_large_data PROPERTIES TIMEOUT 15)
# test_shutdown_generic was merged into test_shutdown (quirks-12dec step 5):
# the restart and trial rule is the same on every machine.

add_host_test(test_gpu_scene)
target_sources(test_gpu_scene PRIVATE ../test_gpu_scene/versions.cpp)
target_sources(test_gpu_scene PRIVATE ../test_gpu_scene/service.cpp)
target_compile_options(test_gpu_scene PRIVATE -DBROOK_HOST_TEST -Wno-unused-parameter -Wno-attributes
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")

add_host_test(test_gpu_context)
add_host_test(test_desktop_gpu_environment)
target_compile_options(test_desktop_gpu_environment PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_compositor_handoff)
target_compile_options(test_compositor_handoff PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_cpu_memory_type)
add_host_test(test_cpu_memory_type_batch)
add_host_test(test_cpu_execute_disable)
target_compile_options(test_cpu_execute_disable PRIVATE -UNDEBUG)
add_host_test(test_vmware_clock)
add_host_test(test_tty_framebuffer_gate)
add_host_test(test_recovery_gop_log)
target_compile_options(test_tty_framebuffer_gate PRIVATE -UNDEBUG)
set_tests_properties(test_tty_framebuffer_gate PROPERTIES TIMEOUT 10)
add_host_test(test_vmware_svga)
target_compile_options(test_vmware_svga PRIVATE -UNDEBUG)
add_host_test(test_vmware_rpc)
target_compile_options(test_vmware_rpc PRIVATE -UNDEBUG)
add_host_test(test_vmmouse)
target_compile_options(test_vmmouse PRIVATE -UNDEBUG)
add_host_test(test_native_tsc_policy)
add_host_test(test_native_tsc_pit)
add_host_test(test_native_tsc_observe "${BROOK_ROOT}/src/kernel/src/native_tsc_observe.cpp")
add_host_test(test_native_tsc_rendezvous)
add_host_test(test_native_tsc_audio_clock)
add_host_test(test_tsc_clock)
target_compile_options(test_tsc_clock PRIVATE -UNDEBUG)
target_compile_options(test_native_tsc_observe PRIVATE -DBROOK_HOST_TEST "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_compile_options(test_vmware_clock PRIVATE -UNDEBUG)

add_host_test(test_gpu_aperture)

add_host_test(test_dmabuf_layout)
target_compile_options(test_dmabuf_layout PRIVATE -UNDEBUG)

add_host_test(test_gpu_reservation)
target_compile_options(test_gpu_reservation PRIVATE -UNDEBUG)

# Production VFS mount topology, walk and object-to-vnode ownership transfer.
add_host_test(test_vfs_paths "${BROOK_ROOT}/src/kernel/src/memory/mapping_pin_registry.cpp"
    "${BROOK_ROOT}/src/kernel/src/fs_context.cpp" "${BROOK_ROOT}/src/kernel/src/process_fs.cpp"
    "${BROOK_ROOT}/src/kernel/src/syscall_xattr.cpp")
target_compile_options(test_vfs_paths PRIVATE -UNDEBUG -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    -Wno-unused-function -Wno-unused-parameter -Wno-attributes
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_vfs_paths PRIVATE -Wl,--gc-sections)
set_tests_properties(test_vfs_paths PROPERTIES TIMEOUT 20)

add_executable(test_tmpfs "${BROOK_ROOT}/src/tests/test_tmpfs/main.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/file_object.cpp"
    "${BROOK_ROOT}/src/kernel/src/devtmpfs.cpp")
target_link_libraries(test_tmpfs PRIVATE Threads::Threads)
target_compile_options(test_tmpfs PRIVATE -Wall -Wextra -Werror -Wno-unused-function -UNDEBUG -DBROOK_HOST_TEST
    -ffunction-sections -fdata-sections -Wno-unused-parameter -Wno-attributes
    $<$<CXX_COMPILER_ID:GNU>:-Wno-subobject-linkage>
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_tmpfs PRIVATE -Wl,--gc-sections)
add_test(NAME test_tmpfs COMMAND test_tmpfs)
set_tests_properties(test_tmpfs PROPERTIES TIMEOUT 60)

add_host_test(test_gpu_shared_contexts)
add_host_test(test_drm_resource_layout)
target_compile_options(test_drm_resource_layout PRIVATE -UNDEBUG)

add_host_test(test_desktop_telemetry)

add_host_test(test_acpi_tables "${BROOK_ROOT}/src/kernel/src/acpi.cpp")
target_compile_options(test_acpi_tables PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared/boot_protocol" "-iquote${BROOK_ROOT}/src/shared"
    "-iquote${BROOK_ROOT}/src/shared/inc_km")

add_host_test(test_boot_volume_key)
target_compile_options(test_boot_volume_key PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_boot_volume_descriptor)
target_compile_options(test_boot_volume_descriptor PRIVATE "-iquote${BROOK_ROOT}/src/shared")

add_host_test(test_tpm_wire)
target_compile_options(test_tpm_wire PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")

# BRKVOL1 encrypted volumes and the TPM 2.0 seal library (claude/tpm-encryption-11dec).
set(BROOK_CRYPT_SOURCES
    "${BROOK_ROOT}/src/shared/crypt/crypt_prims.c"
    "${BROOK_ROOT}/src/shared/crypt/brkvol.c"
    "${BROOK_ROOT}/src/third_party/bearssl/aes_ct64.c"
    "${BROOK_ROOT}/src/third_party/bearssl/aes_ct64_enc.c"
    "${BROOK_ROOT}/src/third_party/bearssl/aes_ct64_dec.c"
    "${BROOK_ROOT}/src/third_party/bearssl/ghash_ctmul64.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher-ed25519.c")
add_library(brook_crypt_host STATIC ${BROOK_CRYPT_SOURCES})
target_compile_options(brook_crypt_host PRIVATE -Wall -Wextra -Werror -O2)
add_host_test(test_boot_encryption_authority "${BROOK_ROOT}/src/shared/update/boot_encryption_authority.cpp")
target_link_libraries(test_boot_encryption_authority PRIVATE brook_crypt_host)
add_host_test(test_boot_encryption_measurement "${BROOK_ROOT}/src/shared/update/boot_encryption_authority.cpp"
    "${BROOK_ROOT}/src/bootloader/src/boot_encryption_measurement.cpp"
    "${BROOK_ROOT}/src/bootloader/src/boot_tcg2.c"
    "${BROOK_ROOT}/src/tests/test_boot_encryption_measurement/fixture.c")
target_include_directories(test_boot_encryption_measurement PRIVATE
    "${BROOK_ROOT}/vendor/uefi-headers/Include" "${BROOK_ROOT}/vendor/uefi-headers/Include/X64"
    "${BROOK_ROOT}/src/bootloader/src")
target_compile_options(test_boot_encryption_measurement PRIVATE "-iquote${BROOK_ROOT}/src/shared")
target_link_libraries(test_boot_encryption_measurement PRIVATE brook_crypt_host)
add_host_test(test_boot_volume_unlock
    "${BROOK_ROOT}/src/shared/update/boot_encryption_authority.cpp"
    "${BROOK_ROOT}/src/bootloader/src/boot_encryption_measurement.cpp"
    "${BROOK_ROOT}/src/bootloader/src/boot_tcg2.c"
    "${BROOK_ROOT}/src/bootloader/src/boot_volume_console.cpp"
    "${BROOK_ROOT}/src/bootloader/src/boot_volume_unlock.cpp"
    "${BROOK_ROOT}/src/kernel/src/tpm2/tpm2_client.cpp"
    "${BROOK_ROOT}/src/kernel/src/tpm2/tpm2_brkvol.cpp"
    "${BROOK_ROOT}/src/tests/test_boot_encryption_measurement/fixture.c")
target_include_directories(test_boot_volume_unlock PRIVATE
    "${BROOK_ROOT}/vendor/uefi-headers/Include" "${BROOK_ROOT}/vendor/uefi-headers/Include/X64"
    "${BROOK_ROOT}/src/bootloader/src")
target_compile_options(test_boot_volume_unlock PRIVATE "-iquote${BROOK_ROOT}/src/shared")
# The TCG2 fixture answers PCR reads only: keep the pre-12 Dec "no TPM-only
# slot means no TPM writes" path here; test_tpm2_seal covers enrollment.
target_compile_definitions(test_boot_volume_unlock PRIVATE BROOK_BOOT_ENCRYPTION_NO_ENROLL=1
    BROOK_BOOT_CONSOLE_NO_PORT_IO=1
    BROOK_BOOT_ENCRYPTION_VOLUME_V1="1100000000000000000000000000000022000000000000000000000000000000330000000000000000000000000000000200000000100000000000000010000000000000")
target_link_libraries(test_boot_volume_unlock PRIVATE brook_crypt_host)
# T2f: the same producer with first enrollment on (the RTX default); the
# fixture refuses every TPM command but PCR_Read, so the reseal fails before
# any header write and the human unlock must still hand off the key.
add_executable(test_boot_volume_unlock_enroll
    "${BROOK_ROOT}/src/tests/test_boot_volume_unlock/main.cpp"
    "${BROOK_ROOT}/src/shared/update/boot_encryption_authority.cpp"
    "${BROOK_ROOT}/src/bootloader/src/boot_encryption_measurement.cpp"
    "${BROOK_ROOT}/src/bootloader/src/boot_tcg2.c"
    "${BROOK_ROOT}/src/bootloader/src/boot_volume_console.cpp"
    "${BROOK_ROOT}/src/bootloader/src/boot_volume_unlock.cpp"
    "${BROOK_ROOT}/src/kernel/src/tpm2/tpm2_client.cpp"
    "${BROOK_ROOT}/src/kernel/src/tpm2/tpm2_brkvol.cpp"
    "${BROOK_ROOT}/src/tests/test_boot_encryption_measurement/fixture.c")
target_include_directories(test_boot_volume_unlock_enroll PRIVATE
    "${BROOK_ROOT}/vendor/uefi-headers/Include" "${BROOK_ROOT}/vendor/uefi-headers/Include/X64"
    "${BROOK_ROOT}/src/bootloader/src")
target_compile_options(test_boot_volume_unlock_enroll PRIVATE -Wall -Wextra -Werror -O2 "-iquote${BROOK_ROOT}/src/shared")
target_compile_definitions(test_boot_volume_unlock_enroll PRIVATE BROOK_BOOT_CONSOLE_NO_PORT_IO=1
    BROOK_BOOT_ENCRYPTION_VOLUME_V1="1100000000000000000000000000000022000000000000000000000000000000330000000000000000000000000000000200000000100000000000000010000000000000")
target_link_libraries(test_boot_volume_unlock_enroll PRIVATE brook_crypt_host Threads::Threads)
add_test(NAME test_boot_volume_unlock_enroll COMMAND test_boot_volume_unlock_enroll)
add_host_test(test_boot_volume_diagnostic "${BROOK_ROOT}/src/kernel/src/tpm2/tpm2_client.cpp")
target_compile_options(test_boot_volume_diagnostic PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/bootloader/src")
target_link_libraries(test_boot_volume_diagnostic PRIVATE brook_crypt_host)
add_host_test(test_recovery_key_input)
target_compile_options(test_recovery_key_input PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/shared")
target_link_libraries(test_recovery_key_input PRIVATE brook_crypt_host)
add_host_test(test_brkvol)
target_link_libraries(test_brkvol PRIVATE brook_crypt_host)
target_compile_definitions(test_brkvol PRIVATE "BROOK_ROOT_DIR=\"${BROOK_ROOT}\"")
add_host_test(test_xts_aesni "${BROOK_ROOT}/src/shared/crypt/xts_aesni.c")
set_source_files_properties("${BROOK_ROOT}/src/shared/crypt/xts_aesni.c" PROPERTIES COMPILE_OPTIONS "-maes")
target_link_libraries(test_xts_aesni PRIVATE brook_crypt_host)
target_compile_options(test_xts_aesni PRIVATE -UNDEBUG)
add_host_test(test_cryptvol_io)
target_link_libraries(test_cryptvol_io PRIVATE brook_crypt_host)
target_compile_options(test_cryptvol_io PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_usb_encrypted_backing)
target_link_libraries(test_usb_encrypted_backing PRIVATE brook_crypt_host)
target_compile_options(test_usb_encrypted_backing PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_executable(brkvolctl "${BROOK_ROOT}/tools/brookvol/brkvolctl.cpp")
target_link_libraries(brkvolctl PRIVATE brook_crypt_host)
target_compile_options(brkvolctl PRIVATE -Wall -Wextra -Werror -O2)
add_test(NAME test_brkvolctl COMMAND bash "${BROOK_ROOT}/tools/brookvol/test_brkvolctl.sh" $<TARGET_FILE:brkvolctl>)
add_host_test(test_tpm2_seal
    "${BROOK_ROOT}/src/kernel/src/tpm2/tpm2_client.cpp"
    "${BROOK_ROOT}/src/kernel/src/tpm2/tpm2_brkvol.cpp")
target_link_libraries(test_tpm2_seal PRIVATE brook_crypt_host)
target_compile_options(test_tpm2_seal PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
target_compile_definitions(test_tpm2_seal PRIVATE
    "BROOK_TPM2_TRANSCRIPT=\"${BROOK_ROOT}/src/tests/test_tpm2_seal/transcript.txt\"")

add_host_test(test_acpi_s5_aml)
target_compile_options(test_acpi_s5_aml PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_golden_test(NAME golden_acpi_s5_aml MODULE acpi_s5_aml)
add_golden_test(NAME golden_acpi_tables MODULE acpi_tables)

# Platform identity (PLAN quirks-12dec step 1): SMBIOS/DMI parsing, named
# platform predicates and the boot-protocol SMBIOS handoff.
add_host_test(test_smbios_dmi)
target_compile_options(test_smbios_dmi PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_platform_identity)
target_compile_options(test_platform_identity PRIVATE -UNDEBUG -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared")
# Platform quirk table, overrides and the idle-state quirk (step 2).
add_host_test(test_platform_quirks)
target_compile_options(test_platform_quirks PRIVATE -UNDEBUG -DBROOK_HOST_TEST
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared")
add_host_test(test_display_idle "${BROOK_ROOT}/src/kernel/src/display_idle.cpp")
target_compile_options(test_display_idle PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared/inc_km" "-iquote${BROOK_ROOT}/src/shared")
add_host_test(test_cpu_idle_policy)
target_compile_options(test_cpu_idle_policy PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_platform_power "${BROOK_ROOT}/src/kernel/src/platform_power.cpp")
target_compile_options(test_platform_power PRIVATE -UNDEBUG -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_platform_power PRIVATE -Wl,--gc-sections)

add_host_test(test_mouse_motion)
target_compile_options(test_mouse_motion PRIVATE -UNDEBUG -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_mouse_motion PRIVATE -Wl,--gc-sections)

add_executable(test_fat_image_ext2 "${BROOK_ROOT}/src/tests/test_fat_image_ext2/main.cpp"
    "${BROOK_ROOT}/src/kernel/src/fatfs_vfs.cpp" "${BROOK_ROOT}/src/kernel/src/fat_image_device.cpp"
    "${BROOK_ROOT}/src/kernel/src/fs_context.cpp" "${BROOK_ROOT}/src/kernel/src/vfs.cpp"
    "${BROOK_ROOT}/src/kernel/src/memory/mapping_pin_registry.cpp"
    "${FATFS_OBJECT_HOST_DIR}/ff.c" "${FATFS_OBJECT_HOST_DIR}/ffunicode.c")
target_include_directories(test_fat_image_ext2 PRIVATE "${FATFS_OBJECT_HOST_DIR}")
target_compile_options(test_fat_image_ext2 PRIVATE -UNDEBUG -DBROOK_HOST_TEST -ffunction-sections -fdata-sections
    "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Werror;-Wno-unused-function;-Wno-unused-parameter;-Wno-attributes>"
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_fat_image_ext2 PRIVATE -Wl,--gc-sections)
target_link_libraries(test_fat_image_ext2 PRIVATE Threads::Threads)
add_test(NAME test_fat_image_ext2 COMMAND python3 "${BROOK_ROOT}/src/tests/test_fat_image_ext2/run.py" "$<TARGET_FILE:test_fat_image_ext2>")
set_tests_properties(test_fat_image_ext2 PROPERTIES TIMEOUT 90)

add_host_test(test_intel_bdw_forcewake_adapter)
add_host_test(test_real_interval_timer)
add_host_test(test_synthetic_system_files)
target_compile_options(test_synthetic_system_files PRIVATE -UNDEBUG)
add_host_test(test_proc_auxv)
target_compile_options(test_proc_auxv PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_mmap_fixed_placement)
target_compile_options(test_mmap_fixed_placement PRIVATE -DBROOK_HOST_TEST -UNDEBUG
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
set_tests_properties(test_mmap_fixed_placement PROPERTIES TIMEOUT 15)

add_host_test(test_kcmp)
target_compile_options(test_kcmp PRIVATE -DBROOK_HOST_TEST -UNDEBUG
    -ffunction-sections -fdata-sections -Wno-unused-function -Wno-missing-field-initializers
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_kcmp PRIVATE -Wl,--gc-sections)
add_host_test(test_ptrace)
target_compile_options(test_ptrace PRIVATE -DBROOK_HOST_TEST -UNDEBUG
    -ffunction-sections -fdata-sections -Wno-unused-function -Wno-missing-field-initializers
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_link_options(test_ptrace PRIVATE -Wl,--gc-sections)
add_host_test(test_signal_context)
target_compile_options(test_signal_context PRIVATE -DBROOK_HOST_TEST -UNDEBUG
    "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_compile_options(test_intel_bdw_forcewake_adapter PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_context)
target_compile_options(test_intel_bdw_context PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_rcs_context)
target_compile_options(test_intel_bdw_rcs_context PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_render_plan)
target_compile_options(test_intel_bdw_render_plan PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_ppgtt)
target_compile_options(test_intel_bdw_ppgtt PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_buffer "${BROOK_ROOT}/src/kernel/src/intel_bdw_buffer.cpp" "${BROOK_ROOT}/src/kernel/src/intel_bdw_file.cpp" "${BROOK_ROOT}/src/kernel/src/gpu_sync.cpp" "${BROOK_ROOT}/src/kernel/src/intel_bdw_exec_snapshot.cpp" "${BROOK_ROOT}/src/kernel/src/intel_bdw_ioctl.cpp")
target_compile_definitions(test_intel_bdw_buffer PRIVATE BROOK_HOST_TEST BROOK_SSD_AUTO_RECOVERY)
target_compile_options(test_intel_bdw_buffer PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_intel_bdw_render_gt_init)
target_compile_options(test_intel_bdw_render_gt_init PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_submission)
add_host_test(test_intel_bdw_worker_stats)
add_host_test(test_intel_bdw_worker_cpu)
add_host_test(test_intel_bdw_render_refusal)
add_host_test(test_intel_bdw_display_flip)
add_host_test(test_intel_bdw_cursor)
add_host_test(test_intel_bdw_client_scanout)
target_compile_options(test_intel_bdw_client_scanout PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_scanout_capture)
target_compile_options(test_intel_bdw_scanout_capture PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_compositor_row_filter)
add_host_test(test_glass_cpu_policy)
target_compile_options(test_glass_cpu_policy PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_wm_chrome_key)
target_compile_options(test_wm_chrome_key PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/tools/vulkan-compositor-pkg")
target_compile_options(test_compositor_row_filter PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_zero_copy)
target_compile_options(test_intel_bdw_zero_copy PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
target_compile_options(test_intel_bdw_display_flip PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_thermal_sampler)
target_compile_options(test_thermal_sampler PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_render_clock)
target_compile_options(test_intel_bdw_render_clock PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_video)
target_compile_options(test_intel_bdw_video PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_wakeups)
target_compile_definitions(test_intel_bdw_wakeups PRIVATE BROOK_HOST_TEST)
target_compile_options(test_intel_bdw_wakeups PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
target_compile_options(test_intel_bdw_submission PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_oneshot)
target_compile_options(test_intel_bdw_oneshot PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_render_oneshot)
target_compile_options(test_intel_bdw_render_oneshot PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_prepare "${BROOK_ROOT}/src/kernel/src/intel_bdw_prepare.cpp")
target_compile_definitions(test_intel_bdw_prepare PRIVATE BROOK_HOST_TEST BROOK_SSD_AUTO_RECOVERY)
target_compile_options(test_intel_bdw_prepare PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared" "-iquote${BROOK_ROOT}/src/shared/inc_km")
add_host_test(test_intel_bdw_publish)
target_compile_options(test_intel_bdw_publish PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_csb)
target_compile_options(test_intel_bdw_csb PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_intel_bdw_hang_diag)
target_compile_options(test_intel_bdw_hang_diag PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_pte_owner_sidecars)
target_compile_options(test_pte_owner_sidecars PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_boot_timing)
target_compile_options(test_boot_timing PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src"
    "-iquote${BROOK_ROOT}/src/shared")
add_host_test(test_intel_bdw_node_cache)
add_host_test(test_cpu_idle)
target_compile_options(test_cpu_idle PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
add_host_test(test_thermal_balance)
target_compile_options(test_thermal_balance PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_arp_neighbor)
target_compile_options(test_arp_neighbor PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

# Launcher staging bundle installer (tools/launcher-stage): check, install, Apps manifest edits, rollback.
add_test(NAME test_launcher_stage COMMAND python3 "${BROOK_ROOT}/tools/launcher-stage/test_install.py")

add_test(NAME test_brook_session_env COMMAND python3 "${BROOK_ROOT}/scripts/test_brook_session_env.py")

add_library(bridge_v3_interop SHARED
    "${BROOK_ROOT}/src/shared/update/bridge_v3.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher-ed25519.c")
target_include_directories(bridge_v3_interop PRIVATE "${BROOK_ROOT}/src/third_party/monocypher")
add_test(NAME test_bridge_v3_interop COMMAND python3
    "${BROOK_ROOT}/tools/test_bridge_v3.py" "$<TARGET_FILE:bridge_v3_interop>")
add_test(NAME test_rtx_pairing_suite2 COMMAND python3
    "${BROOK_ROOT}/scripts/test_debug_pairing_bridge_fixture.py"
    "$<TARGET_FILE:bridge_v3_interop>" "${BROOK_ROOT}/tools/testdata/debug-pairing-v3-suite2.json")

foreach(listener test_debug_bridge_v3_listener test_rtx_paired_command test_generic_debug_bridge_v3_listener)
    add_executable(${listener}
        "${BROOK_ROOT}/src/tests/test_debug_bridge_v3_listener/main.cpp"
        "${BROOK_ROOT}/src/kernel/src/debug_bridge_v3.cpp"
        "${BROOK_ROOT}/src/kernel/src/debug_bridge_v3_generic.cpp")
    target_compile_definitions(${listener} PRIVATE BROOK_HOST_TEST BROOK_BRIDGE_V3=1)
    target_compile_options(${listener} PRIVATE -Wall -Wextra -Werror -O2
        "-iquote${BROOK_ROOT}/src/kernel/src" "-iquote${BROOK_ROOT}/src/shared")
    target_include_directories(${listener} PRIVATE
        "${BROOK_ROOT}/src/tests/test_debug_bridge_v3_listener" "${BROOK_ROOT}/src/third_party/monocypher")
    target_link_libraries(${listener} PRIVATE Threads::Threads bridge_v3_interop)
    add_test(NAME ${listener} COMMAND ${listener})
endforeach()
target_compile_definitions(test_rtx_paired_command PRIVATE BROOK_RTX_PAIRING_RUNTIME=1)
# The pairing runtime pulls in syscall_internal.h, which includes the kernel serial.h.
target_compile_options(test_rtx_paired_command PRIVATE "-iquote${BROOK_ROOT}/src/shared/inc_km")
target_compile_definitions(test_generic_debug_bridge_v3_listener PRIVATE BROOK_GENERIC_INSTALL=1)

add_executable(test_pairing_local_prompt
    "${BROOK_ROOT}/src/tests/test_pairing_local_prompt/main.c")
target_compile_options(test_pairing_local_prompt PRIVATE -UNDEBUG
    "-iquote${BROOK_ROOT}/src/shared" -Wall -Wextra -Werror)
add_test(NAME test_pairing_local_prompt COMMAND test_pairing_local_prompt)

add_executable(test_pairing_receiver_transport
    "${BROOK_ROOT}/src/tests/test_pairing_receiver_transport/main.c")
target_compile_options(test_pairing_receiver_transport PRIVATE -UNDEBUG
    "-iquote${BROOK_ROOT}/src/shared" -Wall -Wextra -Werror)
target_link_libraries(test_pairing_receiver_transport PRIVATE bridge_v3_interop)
add_test(NAME test_pairing_receiver_transport COMMAND test_pairing_receiver_transport)
add_executable(test_dell_update_transport
    "${BROOK_ROOT}/src/tests/test_dell_update_transport/main.c")
target_compile_options(test_dell_update_transport PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_link_libraries(test_dell_update_transport PRIVATE bridge_v3_interop)
add_test(NAME test_dell_update_transport COMMAND test_dell_update_transport)
add_host_test(test_dell_receiver_scope)
# -iquote, not -I: src/shared/stdint.h would shadow libc++'s <stdint.h> for <cstdint>.
target_compile_options(test_dell_receiver_scope PRIVATE "-iquote${BROOK_ROOT}/src/shared")
target_compile_options(test_dell_receiver_scope PRIVATE -UNDEBUG)

# Boot-stick self-update core (tools/rtx_stick_update.h) and loader set choice.
add_host_test(test_boot_compression)
target_compile_options(test_boot_compression PRIVATE -UNDEBUG)

add_host_test(test_rtx_stick_update
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher-ed25519.c")
target_include_directories(test_rtx_stick_update PRIVATE "${BROOK_ROOT}/src/third_party/monocypher")
add_host_test(test_rtx_stick_browse)
target_compile_options(test_rtx_stick_browse PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

add_host_test(test_feature_flags
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher.c"
    "${BROOK_ROOT}/src/third_party/monocypher/monocypher-ed25519.c")
target_include_directories(test_feature_flags PRIVATE "${BROOK_ROOT}/src/third_party/monocypher")

# Debug-channel inject verbs: button / relative-motion argument parsing (net.cpp).
add_host_test(test_inject_parse)
target_compile_options(test_inject_parse PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

# Read-only NTFS parser: unit checks, ntfs-3g oracle comparison on fixture
# images (generated under build/ntfs-fixtures, skipped without ntfs3g), and a
# structural check that the NTFS sources contain no block write path.
add_host_test(test_ntfs_volume "${BROOK_ROOT}/src/kernel/src/fs/ntfs_volume.cpp")
add_test(NAME test_ntfs_images
    COMMAND python3 "${BROOK_ROOT}/src/tests/test_ntfs_volume/run.py"
            "$<TARGET_FILE:test_ntfs_volume>" "${BROOK_ROOT}/build/ntfs-fixtures")
set_tests_properties(test_ntfs_images PROPERTIES TIMEOUT 900 SKIP_RETURN_CODE 77)
add_test(NAME test_ntfs_no_write_paths
    COMMAND python3 "${BROOK_ROOT}/src/tests/test_ntfs_volume/check_no_write_paths.py")

# Rust kernel crate, built for the host with the host-ffi profile (panic=abort), so tests can link
# the real Rust exports. Skipped when cargo or cbindgen is absent (outside nix-shell).
find_program(BROOK_CARGO cargo)
find_program(BROOK_CBINDGEN cbindgen)
if(BROOK_CARGO AND BROOK_CBINDGEN)
    include("${BROOK_ROOT}/cmake/BrookRust.cmake")
    brook_rust_staticlib(brook_rust_host
        CRATE brook_kernel
        TRIPLE x86_64-unknown-linux-gnu
        PROFILE host-ffi)
    set_target_properties(brook_rust_host PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${BROOK_ROOT}/src/rust_interface/generated"
        INTERFACE_LINK_LIBRARIES "Threads::Threads;${CMAKE_DL_LIBS};m")

    # Fails the build when the checked-in header is stale (changed export, not regenerated).
    add_custom_target(rust_interface_header_check ALL
        COMMAND "${CMAKE_COMMAND}" -E env "BROOK_CARGO=${BROOK_CARGO}" "BROOK_CBINDGEN=${BROOK_CBINDGEN}"
            "${BROOK_ROOT}/scripts/check_rust_interface_header.sh"
        COMMENT "Checking src/rust_interface/generated/brook_rust.h"
        VERBATIM)

    # add_host_test for tests that call the Rust exports: links brook_rust_host (which also brings the
    # generated header's include directory) and labels the test "rust" so `ctest -L rust` selects it.
    function(add_host_test_rust TEST_NAME)
        add_host_test(${TEST_NAME} ${ARGN})
        target_link_libraries(${TEST_NAME} PRIVATE brook_rust_host)
        add_dependencies(${TEST_NAME} rust_interface_header_check)
        set_tests_properties(${TEST_NAME} PROPERTIES LABELS rust)
    endfunction()

    # Share the library's environment isolation, with a separate test target directory.
    add_test(NAME rust_cargo_test
        COMMAND "${CMAKE_COMMAND}" -DACTION=test
            "-DCARGO=${BROOK_CARGO}"
            "-DRUSTC=${BROOK_RUSTC}"
            "-DWORKSPACE=${BROOK_RUST_WORKSPACE}"
            "-DTARGET_DIRECTORY=${BROOK_RUST_TARGET_DIRECTORY}/cargo-test"
            -P "${BROOK_RUST_CARGO_DRIVER}")
    set_tests_properties(rust_cargo_test PROPERTIES LABELS rust TIMEOUT 600)

    # The shared Rust driver under a deliberately hostile environment (inherited RUSTFLAGS, runners,
    # cargo home, unbalanced brackets): kernel flags must survive and the pinned toolchain must run. It
    # builds fixture crates with the pinned cargo, so it is slow; it is passed the tools explicitly
    # so it can never silently skip itself for a missing BROOK_CARGO.
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME rust_cargo_environment
        COMMAND "${CMAKE_COMMAND}" -E env "BROOK_CARGO=${BROOK_CARGO}" "BROOK_CBINDGEN=${BROOK_CBINDGEN}"
            "${Python3_EXECUTABLE}" -B
            "${BROOK_ROOT}/src/tests/test_rust_build_environment/test_brook_rust_cargo.py"
        # A skipped unittest still exits 0; "OK" without "skipped" proves the cases really ran.
        )
    set_tests_properties(rust_cargo_environment PROPERTIES LABELS rust TIMEOUT 600
        FAIL_REGULAR_EXPRESSION "skipped")

    # C++17 calls a real Rust export through the generated header; the same header also compiles as C11.
    add_host_test_rust(test_rust_abi_roundtrip
        "${BROOK_ROOT}/src/tests/test_rust_abi_roundtrip/header_c11.c")
    set_source_files_properties("${BROOK_ROOT}/src/tests/test_rust_abi_roundtrip/header_c11.c"
        PROPERTIES COMPILE_OPTIONS "-std=c11;-Wall;-Wextra;-Werror")

    # Each runtime export through the generated header and the real Rust library, plus controls: the
    # same program with one expectation made wrong must fail with a readable message.
    add_host_test_rust(test_rust_runtime_selftest)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(BROOK_RUNTIME_CONTROLS
        "stale_header|BROOK_CONTROL_STALE_HEADER|differs from the generated header"
        "wrong_selftest_outcome|BROOK_CONTROL_WRONG_SELFTEST_OUTCOME|selftest outcome is not the expected one")
    foreach(control ${BROOK_RUNTIME_CONTROLS})
        string(REPLACE "|" ";" control_parts "${control}")
        list(GET control_parts 0 control_name)
        list(GET control_parts 1 control_definition)
        list(GET control_parts 2 control_message)
        add_executable(test_rust_runtime_control_${control_name}
            "${BROOK_ROOT}/src/tests/test_rust_runtime_selftest/main.cpp")
        target_compile_options(test_rust_runtime_control_${control_name} PRIVATE -Wall -Wextra -Werror -O2)
        target_compile_definitions(test_rust_runtime_control_${control_name} PRIVATE ${control_definition})
        target_link_libraries(test_rust_runtime_control_${control_name} PRIVATE brook_rust_host Threads::Threads)
        add_dependencies(test_rust_runtime_control_${control_name} rust_interface_header_check)
        add_test(NAME test_rust_runtime_control_${control_name}
            COMMAND "${Python3_EXECUTABLE}" -B "${BROOK_ROOT}/src/tests/rust_parity/common/expect_failure.py"
                --expect "${control_message}" -- $<TARGET_FILE:test_rust_runtime_control_${control_name}>)
        set_tests_properties(test_rust_runtime_control_${control_name} PROPERTIES LABELS rust)
    endforeach()

    # The unit types of brook_shared::units arrive in C++ as same-width integer typedefs.
    add_host_test_rust(test_rust_units_header)
    add_host_test_rust(test_memfd_seek_boundary)
    target_compile_options(test_memfd_seek_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_host_test_rust(test_sysv_sem_ops_boundary)
    target_compile_options(test_sysv_sem_ops_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_host_test_rust(test_mqueue_order_boundary)
    target_compile_options(test_mqueue_order_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")

    # Host tests of modules whose C++ bodies were replaced by a Rust facade (rust_facade/*.h).
    # ext2 extended timestamps (task #33); the test itself is unchanged from the C++ era.
    add_host_test_rust(test_ext2_extended_time)
    target_compile_options(test_ext2_extended_time PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    # ext2 option parsing (task #43), cut over in #60: the original test, through the facade.
    add_host_test_rust(test_ext2_options)
    target_compile_options(test_ext2_options PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_host_test_rust(test_usb_block_bytes)
    target_compile_options(test_usb_block_bytes PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    foreach(t test_ext2_objects test_fat_image_ext2)
        target_link_libraries(${t} PRIVATE brook_rust_host)
        add_dependencies(${t} rust_interface_header_check)
    endforeach()
    # TRIM plan (tasks #48, #60): facade entry points run through Rust; the helper tests of inner
    # functions run on the test-only reference copies (src/tests/rust_parity/reference).
    add_host_test_rust(test_ssd_trim_plan)
    # The SSD TRIM log (task #48, cut over in #60) includes the kernel header, which now reaches the facade.
    add_host_test_rust(test_ssd_trim_log)
    target_compile_options(test_ssd_trim_log PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    target_compile_options(test_ssd_trim_plan PRIVATE
        "-iquote${BROOK_ROOT}/src/kernel/src"
        "-iquote${BROOK_ROOT}/src/tests/rust_parity")
    # BRKVOL's cursor validation and bounded facade progress (task #152).
    add_host_test_rust(test_brkvol_ext2_boundary)
    target_compile_options(test_brkvol_ext2_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    # BRKVOL ext2 format (task #45, cut over in #60): entry points through the facade; the helper tests of
    # inner functions run on the test-only reference copy (src/tests/rust_parity/reference).
    add_host_test_rust(test_brkvol_ext2_format)
    target_compile_options(test_brkvol_ext2_format PRIVATE
        "-iquote${BROOK_ROOT}/src/kernel/src"
        "-iquote${BROOK_ROOT}/src/tests/rust_parity")
    # The last-log encode export's refusals and uninitialized output (task #53, the out-buffer
    # example #104), called directly; valid inputs are covered by parity_lastlog_format.
    add_host_test_rust(test_partition_bounds_boundary)
    target_compile_options(test_partition_bounds_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_host_test_rust(test_signal_fp_state_boundary)
    target_compile_options(test_signal_fp_state_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_host_test_rust(test_volume_probe_boundary)
    target_compile_options(test_volume_probe_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_host_test_rust(test_lastlog_format_boundary)
    target_compile_options(test_lastlog_format_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_host_test_rust(test_lastlog_format)
    target_compile_options(test_lastlog_format PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    # The debug job request decoder (task #113): its facade refusals and the golden replay's inputs.
    add_host_test_rust(test_debug_job_wire)
    target_compile_options(test_debug_job_wire PRIVATE -UNDEBUG "-iquote${BROOK_ROOT}/src/kernel/src")
    # The NETLINK_ROUTE reply exports' refusals (task #50), called directly and through the facade.
    add_host_test_rust(test_arp_neighbor_rust)
    target_compile_options(test_arp_neighbor_rust PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_host_test_rust(test_arp_neighbor_boundary)
    target_compile_options(test_arp_neighbor_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_host_test_rust(test_netlink_route_boundary)
    target_compile_options(test_netlink_route_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    # The TPM command writers' refusals and uninitialized output (task #109), called directly.
    add_host_test_rust(test_tpm_wire_boundary)
    target_compile_options(test_tpm_wire_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    # The hardware inventory exports' refusals and uninitialized output (task #52), called directly.
    add_host_test_rust(test_hw_inventory_boundary)
    target_compile_options(test_hw_inventory_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_host_test_rust(test_panic_journal_boundary)
    target_compile_options(test_panic_journal_boundary PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
endif()

# Differential parity tests (src/tests/rust_parity/, docs/brook/RustGoldens.md):
#
#   add_parity_test(NAME <name> SOURCES <file>... [RUST_LIBRARY <target>]
#                   [GOLDEN <module>] [DEFINITIONS <definition>...] [EXECUTABLE_ONLY] [GOLDEN_ONLY])
#
# Builds <name> from SOURCES with the harness headers, linked to RUST_LIBRARY
# (default brook_rust_host), and registers:
#   <name>          compare mode, BROOK_PARITY_CASES random cases (default 20000);
#   <name>_stress   the same with 1000000 cases (label stress);
#   <name>_golden   with GOLDEN: Rust replayed against src/tests/goldens/rust/<module>.bin,
#                   the golden-freeze check that outlives the C++ implementation.
# EXECUTABLE_ONLY builds the program without registering tests (for controls). GOLDEN_ONLY
# registers only <name>_golden, for modules whose C++ was deleted at cutover.
if(TARGET brook_rust_host)
    set(BROOK_PARITY_STRESS_CASES 1000000)
    # The recorded sha256 of goldens/rust/<module>.bin, read at configure time; a changed manifest
    # re-runs configure.
    set(BROOK_GOLDEN_DIGESTS "${BROOK_ROOT}/src/tests/goldens/rust/GoldenDigests.sha256")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${BROOK_GOLDEN_DIGESTS}")
    function(brook_golden_digest MODULE OUTPUT_VARIABLE)
        file(STRINGS "${BROOK_GOLDEN_DIGESTS}" lines REGEX "  ${MODULE}[.]bin$")
        list(LENGTH lines count)
        if(NOT count EQUAL 1)
            message(FATAL_ERROR "GoldenDigests.sha256 needs exactly one entry for ${MODULE}.bin (run scripts/rust_golden.py capture ${MODULE})")
        endif()
        string(SUBSTRING "${lines}" 0 64 digest)
        set(${OUTPUT_VARIABLE} "${digest}" PARENT_SCOPE)
    endfunction()

    function(add_parity_test)
        cmake_parse_arguments(PARITY "EXECUTABLE_ONLY;GOLDEN_ONLY" "NAME;RUST_LIBRARY;GOLDEN" "SOURCES;DEFINITIONS" ${ARGN})
        if(PARITY_GOLDEN_ONLY AND NOT PARITY_GOLDEN)
            message(FATAL_ERROR "add_parity_test(${PARITY_NAME}): GOLDEN_ONLY needs GOLDEN")
        endif()
        if(NOT PARITY_NAME OR NOT PARITY_SOURCES)
            message(FATAL_ERROR "add_parity_test needs NAME and SOURCES")
        endif()
        if(NOT PARITY_RUST_LIBRARY)
            set(PARITY_RUST_LIBRARY brook_rust_host)
        endif()
        add_executable(${PARITY_NAME} ${PARITY_SOURCES})
        target_compile_options(${PARITY_NAME} PRIVATE -Wall -Wextra -Werror -O2)
        # -iquote: kernel source directories hold freestanding headers that would shadow libc++.
        target_compile_options(${PARITY_NAME} PRIVATE
            "-iquote${BROOK_ROOT}/src/tests/rust_parity/common"
            "-iquote${BROOK_ROOT}/src/tests/goldens/common")
        target_compile_definitions(${PARITY_NAME} PRIVATE ${PARITY_DEFINITIONS})
        target_link_libraries(${PARITY_NAME} PRIVATE ${PARITY_RUST_LIBRARY} Threads::Threads ${CMAKE_DL_LIBS})
        if(PARITY_EXECUTABLE_ONLY)
            return()
        endif()
        # GOLDEN_ONLY: the C++ was deleted at cutover, so there is nothing to compare against.
        if(NOT PARITY_GOLDEN_ONLY)
            add_test(NAME ${PARITY_NAME} COMMAND ${PARITY_NAME})
            set_tests_properties(${PARITY_NAME} PROPERTIES LABELS "rust;parity;parity-scaling" TIMEOUT 300)
            add_test(NAME ${PARITY_NAME}_stress COMMAND ${PARITY_NAME})
            set_tests_properties(${PARITY_NAME}_stress PROPERTIES LABELS "rust;parity;parity-scaling;stress" TIMEOUT 1800
                ENVIRONMENT "BROOK_PARITY_CASES=${BROOK_PARITY_STRESS_CASES}")
        endif()
        if(PARITY_GOLDEN)
            brook_golden_digest(${PARITY_GOLDEN} PARITY_GOLDEN_DIGEST)
            add_test(NAME ${PARITY_NAME}_golden COMMAND ${PARITY_NAME}
                --golden "${BROOK_ROOT}/src/tests/goldens/rust/${PARITY_GOLDEN}.bin"
                --sha256 "${PARITY_GOLDEN_DIGEST}")
            set_tests_properties(${PARITY_NAME}_golden PROPERTIES LABELS "rust;parity;golden" TIMEOUT 300)
        endif()
    endfunction()

    # Live pairs are explicitly labelled; GOLDEN_ONLY and EXECUTABLE_ONLY above,
    # golden replay/capture, and the harness controls below retain their existing
    # roles. The ordinary gate samples each real pair at two cheap depths; the
    # separate stress run still exercises the full million-case budget.
    add_test(NAME parity_stress_depth COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/scripts/check_parity_stress_depth.py" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(parity_stress_depth PROPERTIES LABELS "rust;parity" TIMEOUT 600)
    add_test(NAME parity_stress_depth_controls COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/src/tests/test_check_scripts/test_parity_stress_depth.py")
    set_tests_properties(parity_stress_depth_controls PROPERTIES LABELS "rust;parity" TIMEOUT 60)

    # The harness's own twin pair (a test-only Rust crate with its own workspace) and its controls.
    set(BROOK_PARITY_SELFTEST "${BROOK_ROOT}/src/tests/rust_parity/selftest")
    brook_rust_staticlib(brook_parity_selftest_rust
        CRATE brook_parity_selftest
        TRIPLE x86_64-unknown-linux-gnu
        PROFILE release
        WORKSPACE "${BROOK_PARITY_SELFTEST}/rust")
    set_target_properties(brook_parity_selftest_rust PROPERTIES INTERFACE_LINK_LIBRARIES "Threads::Threads;${CMAKE_DL_LIBS};m")
    add_parity_test(NAME parity_selftest
        SOURCES "${BROOK_PARITY_SELFTEST}/main.cpp"
        RUST_LIBRARY brook_parity_selftest_rust
        GOLDEN parity_selftest)
    target_compile_options(parity_selftest PRIVATE "-iquote${BROOK_PARITY_SELFTEST}")
    add_golden_test(NAME golden_parity_selftest MODULE parity_selftest)
    # The twin crate's own unit tests, cleaned like rust_cargo_test.
    add_test(NAME parity_selftest_cargo_test
        COMMAND "${CMAKE_COMMAND}" -E env --unset=RUSTFLAGS --unset=CARGO_ENCODED_RUSTFLAGS
            "RUSTC=${BROOK_RUSTC}" "CARGO_TARGET_DIR=${BROOK_RUST_TARGET_DIRECTORY}/parity-selftest-test"
            "${BROOK_CARGO}" test --offline --locked
        WORKING_DIRECTORY "${BROOK_PARITY_SELFTEST}/rust")
    set_tests_properties(parity_selftest_cargo_test PROPERTIES LABELS "rust;parity" TIMEOUT 600)

    add_parity_test(NAME parity_selftest_wrong_twin EXECUTABLE_ONLY
        SOURCES "${BROOK_PARITY_SELFTEST}/main.cpp"
        RUST_LIBRARY brook_parity_selftest_rust
        DEFINITIONS BROOK_PARITY_SELFTEST_WRONG_TWIN)
    target_compile_options(parity_selftest_wrong_twin PRIVATE "-iquote${BROOK_PARITY_SELFTEST}")

    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(BROOK_PARITY_EXPECT_FAILURE "${BROOK_ROOT}/src/tests/rust_parity/common/expect_failure.py")
    set(BROOK_PARITY_SELFTEST_GOLDEN "${BROOK_ROOT}/src/tests/goldens/rust/parity_selftest.bin")
    brook_golden_digest(parity_selftest BROOK_PARITY_SELFTEST_DIGEST)
    # name | expected message | expect_failure.py options and command
    function(add_parity_control CONTROL_NAME EXPECT)
        add_test(NAME ${CONTROL_NAME}
            COMMAND "${Python3_EXECUTABLE}" -B "${BROOK_PARITY_EXPECT_FAILURE}" --expect "${EXPECT}" ${ARGN})
        set_tests_properties(${CONTROL_NAME} PROPERTIES LABELS "rust;parity" TIMEOUT 300)
    endfunction()
    # A wrong Rust twin: compare mode names the first differing case and shows both outputs.
    add_parity_control(parity_control_wrong_twin
        "first difference at case [0-9]+ [^\n]*output byte 12\n  inputs: 00 00 00 00 00 00 00 00 3f 00 00 00\n  cpp +[(]21 bytes[)]: [.][.][.] 00 00 00 00 3f 00 00 00 01 00 00 00 00 00 00 00 00\n  rust +[(]21 bytes[)]: [.][.][.] 00 00 00 00 3f 00 00 00 00 5a 5a 5a 5a 5a 5a 5a 5a"
        -- $<TARGET_FILE:parity_selftest_wrong_twin>)
    # The same wrong twin against the frozen golden.
    add_parity_control(parity_control_wrong_twin_golden
        "parity_selftest golden: first difference at record [0-9]+ [^\n]*output byte 12\n[^\n]*\n  golden [(]21 bytes[)]: [^\n]* 01 [0-9a-f ]+\n  rust +[(]21 bytes[)]: [^\n]* 00 5a 5a"
        -- $<TARGET_FILE:parity_selftest_wrong_twin> --golden "${BROOK_PARITY_SELFTEST_GOLDEN}"
        --sha256 "${BROOK_PARITY_SELFTEST_DIGEST}")
    # Damaged goldens fail with a framing message, never a short or silent replay.
    foreach(damage truncate badmagic trailing flipbyte)
        set(expected_flipbyte "sha256 mismatch")
        set(expected_truncate "truncated (length|body) of record")
        set(expected_badmagic "not a golden file")
        set(expected_trailing "bytes after the last record")
        add_parity_control(parity_control_golden_${damage} "${expected_${damage}}"
            --damage "${BROOK_PARITY_SELFTEST_GOLDEN}" "${CMAKE_CURRENT_BINARY_DIR}/parity_selftest_${damage}.bin" ${damage}
            -- $<TARGET_FILE:parity_selftest> --golden "${CMAKE_CURRENT_BINARY_DIR}/parity_selftest_${damage}.bin"
            --sha256 "${BROOK_PARITY_SELFTEST_DIGEST}")
    endforeach()
    # --golden without a digest is refused, not replayed unchecked.
    add_parity_control(parity_control_golden_without_digest "usage:"
        -- $<TARGET_FILE:parity_selftest> --golden "${BROOK_PARITY_SELFTEST_GOLDEN}")
    # A leading space or sign is not a decimal count.
    add_parity_control(parity_control_case_count_space "BROOK_PARITY_CASES must be a decimal count"
        --env "BROOK_PARITY_CASES= 5" -- $<TARGET_FILE:parity_selftest>)
    # BROOK_PARITY_CASES sets the random-case count: 720 edge cases plus 5 random ones.
    add_test(NAME parity_selftest_case_count COMMAND parity_selftest)
    set_tests_properties(parity_selftest_case_count PROPERTIES LABELS "rust;parity"
        ENVIRONMENT "BROOK_PARITY_CASES=5" PASS_REGULAR_EXPRESSION "parity parity_selftest: OK, 725 cases")
    # Sha256.h against the FIPS vectors.
    add_host_test(test_parity_sha256)
    target_compile_options(test_parity_sha256 PRIVATE "-iquote${BROOK_ROOT}/src/tests/rust_parity/common")
    set_tests_properties(test_parity_sha256 PROPERTIES LABELS "rust;parity")
    # A malformed case count is refused, not read as 0 or as a prefix.
    add_parity_control(parity_control_case_count "BROOK_PARITY_CASES must be a decimal count"
        --env BROOK_PARITY_CASES=20k -- $<TARGET_FILE:parity_selftest>)

    # Ported modules, one block each (rust/README.md, "Porting playbook").
    # ext2 extended timestamps (task #33): C++ deleted, so Rust (through the facade) against the
    # golden captured from the C++.
    # C++ against Rust for the AHCI command plans (port task #47); the golden replays the same cases.
    add_parity_test(NAME parity_ahci_command_plans
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/ahci_command_plans/main.cpp"
        GOLDEN ahci_command_plans)
    target_compile_options(parity_ahci_command_plans PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src"
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/ahci_command_plans")
    add_golden_test(NAME golden_ahci_command_plans MODULE ahci_command_plans)
    add_parity_test(NAME parity_signal_fp_state
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/signal_fp_state/main.cpp"
        GOLDEN signal_fp_state)
    target_compile_options(parity_signal_fp_state PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_ahci_completion_wait
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/ahci_completion_wait/main.cpp"
        GOLDEN ahci_completion_wait)
    target_compile_options(parity_ahci_completion_wait PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src"
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/ahci_completion_wait")
    add_parity_test(NAME parity_ext2_extended_time GOLDEN_ONLY
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/ext2_extended_time/main.cpp"
        GOLDEN ext2_extended_time)
    target_compile_options(parity_ext2_extended_time PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    # ext2 option parsing (task #43, the pointer-export reference #102): C++ against Rust through
    # the facade with real buffers, and the facade against the C++ golden.
    # The C++ was deleted at the cutover (task #60): Rust through the facade against the golden.
    add_parity_test(NAME parity_ext2_options GOLDEN_ONLY
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/ext2_options/main.cpp"
        GOLDEN ext2_options)
    target_compile_options(parity_ext2_options PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_large_ext2_geometry
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/large_ext2_geometry/main.cpp"
        GOLDEN large_ext2_geometry)
    target_compile_options(parity_large_ext2_geometry PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/large_ext2_geometry"
        "-iquote${BROOK_ROOT}/src/kernel/src")
    # inject argument parsing (task #49, the C-string example #103): C++ against Rust through the
    # facade, each string read from the end of a guarded page, and the facade against the golden.
    add_parity_test(NAME parity_ext2_trim_plan
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/ext2_trim_plan/main.cpp"
        GOLDEN ext2_trim_plan)
    target_compile_options(parity_ext2_trim_plan PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/ext2_trim_plan"
        "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_ext2_trim_plan_edges
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/ext2_trim_plan_edges/main.cpp"
        GOLDEN ext2_trim_plan_edges)
    target_compile_options(parity_ext2_trim_plan_edges PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_ext2_trim_plan_multigroup
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/ext2_trim_plan_multigroup/main.cpp"
        GOLDEN ext2_trim_plan_multigroup)
    target_compile_options(parity_ext2_trim_plan_multigroup PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/ext2_trim_plan_multigroup"
        "-iquote${BROOK_ROOT}/src/kernel/src")
    # BRKVOL ext2 format (task #45): the plan and the sans-IO write transcript against the C++ formatter.
    add_parity_test(NAME parity_brkvol_ext2_format
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/brkvol_ext2_format/main.cpp"
        GOLDEN brkvol_ext2_format)
    target_compile_options(parity_brkvol_ext2_format PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/brkvol_ext2_format"
        "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_inject_parse
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/inject_parse/main.cpp"
        GOLDEN inject_parse)
    target_compile_options(parity_inject_parse PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/inject_parse"
        "-iquote${BROOK_ROOT}/src/kernel/src")
    # The debug bridge's job request (task #113, the pointer-table example): Rust returns offsets
    # and the facade rebuilds pointers into the request; each request is read from the end of
    # readable memory followed by a guard page, and the facade is checked against the golden.
    add_parity_test(NAME parity_debug_job_wire GOLDEN_ONLY
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/debug_job_wire/main.cpp"
        GOLDEN debug_job_wire)
    target_compile_options(parity_debug_job_wire PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/debug_job_wire"
        "-iquote${BROOK_ROOT}/src/kernel/src")
    # DebugJobRebuildRequest's own checks, with forged Rust results (#113, Fable N911).
    add_host_test_rust(test_rust_facade_debug_job_wire)
    target_compile_options(test_rust_facade_debug_job_wire PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    target_include_directories(test_rust_facade_debug_job_wire PRIVATE "${BROOK_ROOT}/src/rust_interface/generated")
    # The bounded C-string measurement the facades share (#103); needs only the generated header.
    add_host_test(test_rust_facade_foreign_text)
    target_compile_options(test_rust_facade_foreign_text PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    target_include_directories(test_rust_facade_foreign_text PRIVATE "${BROOK_ROOT}/src/rust_interface/generated")

    # Strict GPT validation, the first twin (task #54): the C++ copy stays (the bootloader includes it)
    # so this parity test is permanent and keeps its compare mode.
    add_parity_test(NAME parity_partition_bounds
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/partition_bounds/main.cpp"
        GOLDEN partition_bounds)
    target_compile_options(parity_partition_bounds PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_volume_probe
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/volume_probe/main.cpp"
        GOLDEN volume_probe)
    target_compile_options(parity_volume_probe PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_strict_gpt_inventory
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/strict_gpt_inventory/main.cpp"
        GOLDEN strict_gpt_inventory)
    target_compile_options(parity_strict_gpt_inventory PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/strict_gpt_inventory"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    # tpm_wire.h readers (task #55) and writers (task #109): C++ against Rust through the facade, then the golden.
    add_parity_test(NAME parity_tpm_wire
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/tpm_wire/main.cpp"
        GOLDEN tpm_wire)
    target_compile_options(parity_tpm_wire PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/tpm_wire"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    # Static _S5 reader (task #46): C++ against Rust through the facade, fixtures and random mutations
    # of the golden corpus's tables, then the golden itself.
    add_parity_test(NAME parity_acpi_s5_aml
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/acpi_s5_aml/main.cpp"
        GOLDEN acpi_s5_aml)
    target_compile_options(parity_acpi_s5_aml PRIVATE -UNDEBUG
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/acpi_s5_aml"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    # Panic journal sector protocol (#124). Memory-backed Io only.
    add_parity_test(NAME parity_acpi_tables
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/acpi_tables/main.cpp"
        GOLDEN acpi_tables)
    target_compile_options(parity_acpi_tables PRIVATE -UNDEBUG
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/acpi_tables"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    add_parity_test(NAME parity_panic_journal_io
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/panic_journal_io/main.cpp"
        GOLDEN panic_journal_io)
    target_compile_options(parity_panic_journal_io PRIVATE -UNDEBUG
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/panic_journal_io"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    # Pure part of panic_journal.h (task #119): C++ against Rust through the facade, then the golden.
    add_parity_test(NAME parity_panic_journal_pure
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/panic_journal_pure/main.cpp"
        GOLDEN panic_journal_pure)
    target_compile_options(parity_panic_journal_pure PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/panic_journal_pure"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    # FLUSH CACHE EXT capability (task #106): C++ against Rust through the facade, random identify
    # buffers, then the golden itself.
    add_parity_test(NAME parity_ata_flush_ext
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/ata_flush_ext/main.cpp"
        GOLDEN ata_flush_ext)
    target_compile_options(parity_ata_flush_ext PRIVATE -UNDEBUG
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/ata_flush_ext"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    # Hardware inventory text writer, name lookups and MCFG/DMAR readers (task #52): C++ against Rust
    # through the facade, then the golden (HwFormatPciFunction waits for the callback ABI, task #121).
    add_parity_test(NAME parity_smbios_dmi
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/smbios_dmi/main.cpp"
        GOLDEN smbios_dmi)
    target_compile_options(parity_smbios_dmi PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/smbios_dmi"
        "-iquote${BROOK_ROOT}/src/kernel/src/platform"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    add_parity_test(NAME parity_hw_inventory_tables
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/hw_inventory_tables/main.cpp"
        GOLDEN hw_inventory_tables)
    target_compile_options(parity_hw_inventory_tables PRIVATE -UNDEBUG
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/hw_inventory_tables"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    # HwFormatPciFunction (task #121): C++ against the Rust replay through the facade, over every corpus
    # space and the worst case (exactly PciReadTranscriptCapacity reads), then the golden's read transcripts.
    add_parity_test(NAME parity_hw_inventory_pci
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/hw_inventory_pci/main.cpp"
        GOLDEN hw_inventory_pci)
    target_compile_options(parity_hw_inventory_pci PRIVATE -UNDEBUG
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/hw_inventory_pci"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    # HwFormatPciFunction on a non-empty or overflowed text (bulk review #137 F3): prefix, then calls on the same
    # HwText, the golden and the replay both recording every read of every call.
    add_parity_test(NAME parity_hw_inventory_pci_resume
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/hw_inventory_pci_resume/main.cpp"
        GOLDEN hw_inventory_pci_resume)
    target_compile_options(parity_hw_inventory_pci_resume PRIVATE -UNDEBUG
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/hw_inventory_pci_resume"
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/hw_inventory_pci"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    # NETLINK_ROUTE replies (task #50): RouteReply::build and the notification encoders, C++ against
    # Rust through the facade (sentinel-filled replies recorded whole), then each golden.
    add_parity_test(NAME parity_arp_neighbor
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/arp_neighbor/main.cpp"
        DEFINITIONS BROOK_ARP_PARITY_TEST
        GOLDEN arp_neighbor)
    target_compile_options(parity_arp_neighbor PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/arp_neighbor"
        "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_memfd_seals
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/memfd_seals/main.cpp"
        GOLDEN memfd_seals)
    target_compile_options(parity_memfd_seals PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_seek_position
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/seek_position/main.cpp"
        GOLDEN seek_position)
    target_compile_options(parity_seek_position PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_sysv_sem_ops
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/sysv_sem_ops/main.cpp"
        GOLDEN sysv_sem_ops)
    target_compile_options(parity_sysv_sem_ops PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_posix_mqueue_order
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/posix_mqueue_order/main.cpp"
        GOLDEN posix_mqueue_order)
    target_compile_options(parity_posix_mqueue_order PRIVATE "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_netlink_route
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/netlink_route/route_main.cpp"
        GOLDEN netlink_route)
    target_compile_options(parity_netlink_route PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/netlink_route"
        "-iquote${BROOK_ROOT}/src/kernel/src")
    add_parity_test(NAME parity_netlink_notify
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/netlink_route/notify_main.cpp"
        GOLDEN netlink_notify)
    target_compile_options(parity_netlink_notify PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/netlink_route"
        "-iquote${BROOK_ROOT}/src/kernel/src")

    # The last-log record format (task #53, the out-buffer example #104): C++ against Rust through
    # the facade with sentinel-filled outputs hashed whole, and the facade against the C++ golden.
    add_parity_test(NAME parity_lastlog_format GOLDEN_ONLY
        SOURCES "${BROOK_ROOT}/src/tests/rust_parity/lastlog_format/main.cpp"
        GOLDEN lastlog_format)
    target_compile_options(parity_lastlog_format PRIVATE
        "-iquote${BROOK_ROOT}/src/tests/rust_parity/lastlog_format"
        "-iquote${BROOK_ROOT}/src/kernel/src")
endif()

# Add the Rust policy to the host suite when the Rust host library is available.
# Live registry checks belong to the uncached gate only.
if(TARGET brook_rust_host)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME rust_policy COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/scripts/check_rust_policy.py" --root "${BROOK_ROOT}")
    set_tests_properties(rust_policy PROPERTIES LABELS rust)
    # The reference-isolation check must fire on a shipped include of a test-only reference copy.
    add_test(NAME rust_policy_reference_guard COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/scripts/test_check_rust_policy_reference.py")
    set_tests_properties(rust_policy_reference_guard PROPERTIES LABELS rust)
endif()

# Known-bad controls for the Rust objects audit (scripts/check_rust_objects.py).
# They build fixture crates with the pinned cargo, so they run in the dev shell.
if(DEFINED ENV{BROOK_CARGO})
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME rust_objects_audit COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/src/tests/test_rust_objects_audit/test_rust_objects_audit.py")
    set_tests_properties(rust_objects_audit PROPERTIES LABELS rust TIMEOUT 300)
endif()

# Known-bad controls for the policy, unsafe-registry and coverage checkers. Each edits a scratch
# copy the way a careless change would and expects the checker to fail, so a checker that can no
# longer fail is caught here. The pinned tools are passed explicitly, and a missing tool fails the
# suite (it never skips): cargo-llvm-cov for the coverage gate, the portdb tool for the registry.
if(DEFINED ENV{BROOK_CARGO})
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    find_program(BROOK_CARGO_LLVM_COV_TOOL cargo-llvm-cov REQUIRED)
    if(DEFINED ENV{PORTDB_TOOL})
        set(BROOK_PORTDB_TOOL "$ENV{PORTDB_TOOL}")
    else()
        set(BROOK_PORTDB_TOOL "/data/Programming/Brook/notes/rust-port/portdb.py")
    endif()
    add_test(NAME rust_policy_controls COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/src/tests/test_rust_policy/test_policy.py")
    add_test(NAME rust_registry_controls COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/src/tests/test_rust_policy/test_registry.py")
    set_tests_properties(rust_registry_controls PROPERTIES
        ENVIRONMENT "PORTDB_TOOL=${BROOK_PORTDB_TOOL}")
    add_test(NAME rust_coverage_controls COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/src/tests/test_rust_coverage/test_check_rust_coverage.py")
    set_tests_properties(rust_coverage_controls PROPERTIES
        ENVIRONMENT "BROOK_CARGO_LLVM_COV=$ENV{BROOK_CARGO};PATH=$ENV{PATH}" TIMEOUT 300)
    # The merge queue and mainline sync against a scratch repository and DB, with the gate stubbed
    # (task #32): serialization, refusals during the gate, mark-merged halts, identity, stray disk.
    add_test(NAME rust_merge_queue_controls COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/src/tests/test_check_scripts/test_rust_merge_queue.py")
    set_tests_properties(rust_merge_queue_controls PROPERTIES
        ENVIRONMENT "PORTDB_TOOL=${BROOK_PORTDB_TOOL}" TIMEOUT 300)
    # The gate's host-test rule: one rerun of failures, FLAKY versus REGRESSION, verbose logs kept.
    add_test(NAME rust_gate_ctest_controls COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/src/tests/test_check_scripts/test_rust_gate_ctest.py")
    add_test(NAME rust_loader_inventory_controls COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/src/tests/test_check_scripts/test_rust_loader_qemu_controls.py")
    # Net smoke fixture controls: real ext2 images and a local stand-in for QEMU.
    add_test(NAME rust_gate_net_smoke_controls COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/src/tests/test_check_scripts/test_rust_gate_net_smoke.py")
    # The gate's disappeared-test check: a silent loss fails, an explicit removal passes.
    add_test(NAME check_test_names_controls COMMAND "${Python3_EXECUTABLE}" -B
        "${BROOK_ROOT}/src/tests/test_check_scripts/test_check_test_names.py")
    set_tests_properties(rust_policy_controls rust_registry_controls rust_coverage_controls
        rust_merge_queue_controls rust_gate_ctest_controls rust_gate_net_smoke_controls
        check_test_names_controls PROPERTIES LABELS rust)
endif()

# Known-bad controls for the gate scripts: each makes its check fail on purpose and expects the
# exit status and message of that failure class (kernel segment check, stale interface header,
# golden verify, loader-hash comparison on synthetic manifests). They need the dev shell's
# clang, ld.lld, cbindgen and cargo, and fail rather than skip when a tool is missing.
if(DEFINED ENV{BROOK_CARGO})
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    foreach(CONTROL kernel_segments interface_header golden_verify loader_hash)
        add_test(NAME check_${CONTROL}_controls COMMAND "${Python3_EXECUTABLE}" -B
            "${BROOK_ROOT}/src/tests/test_check_scripts/test_${CONTROL}.py")
        set_tests_properties(check_${CONTROL}_controls PROPERTIES LABELS "rust;loader" TIMEOUT 300)
    endforeach()
endif()
