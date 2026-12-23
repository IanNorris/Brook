cmake_minimum_required(VERSION 3.25)
project(brook-kernel C CXX ASM)
option(BROOK_GENERIC_INSTALL "Use the generic signed-install handoff for boot, storage and bridge policy" OFF)
set(BROOK_GENERIC_UPDATE_PUBLIC_KEY "" CACHE STRING "Compiled Ed25519 public pin for the private generic ESP updater")
if(NOT BROOK_GENERIC_UPDATE_PUBLIC_KEY STREQUAL "")
    string(LENGTH "${BROOK_GENERIC_UPDATE_PUBLIC_KEY}" generic_update_key_length)
    if(NOT BROOK_GENERIC_INSTALL OR NOT generic_update_key_length EQUAL 64 OR
       NOT BROOK_GENERIC_UPDATE_PUBLIC_KEY MATCHES "^[0-9a-fA-F]+$" OR
       BROOK_GENERIC_UPDATE_PUBLIC_KEY MATCHES "^0+$")
        message(FATAL_ERROR "BROOK_GENERIC_UPDATE_PUBLIC_KEY needs a generic install and a nonzero 32-byte hex public key")
    endif()
endif()
option(BROOK_GENERIC_DELL_MEDIA "Enable the verified generic Dell Broadwell and HDA desktop paths" OFF)
if(BROOK_GENERIC_DELL_MEDIA AND NOT BROOK_GENERIC_INSTALL)
    message(FATAL_ERROR "The Dell media path requires generic install")
endif()
option(BROOK_GENERIC_DELL_GLASS "Enable the Vulkan offscreen desktop renderer (Glass) on the generic Dell, with CPU-copy present" OFF)
if(BROOK_GENERIC_DELL_GLASS AND NOT BROOK_GENERIC_DELL_MEDIA)
    message(FATAL_ERROR "Generic Dell Glass requires the generic Dell media path")
endif()
option(BROOK_GENERIC_PAIRING_RUNTIME "Enable the private generic debug-pairing worker runtime" OFF)
if(BROOK_GENERIC_PAIRING_RUNTIME AND NOT BROOK_GENERIC_INSTALL)
    message(FATAL_ERROR "The private pairing worker requires the generic checked writable data mount")
endif()
option(BROOK_GENERIC_FSCK_STALL_TEST "Enable the private QEMU generic checker stall fixture" OFF)
if(BROOK_GENERIC_FSCK_STALL_TEST AND NOT BROOK_GENERIC_INSTALL)
    message(FATAL_ERROR "The generic checker stall fixture requires BROOK_GENERIC_INSTALL")
endif()
option(BROOK_BRIDGE_V3 "Require operator-authenticated v3 for the command bridge" OFF)
option(BROOK_RTX_PAIRING_INERT_FIXTURE "Build the local inert dual-DP display fixture without pairing services" OFF)
option(BROOK_RTX_PAIRING_RUNTIME "Build the checked USB admission for local RTX pairing" OFF)
set(BROOK_RTX_PAIRING_WORKER_SHA256 "" CACHE STRING "Digest of the exact static RTX pairing worker")
set(BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE "" CACHE FILEPATH "Canonical v3 Ed25519 public-key allowlist")
option(BROOK_QEMU_LEGACY_OUTBOUND_DEBUG "Allow disposable QEMU kernels to connect to the legacy debug server" OFF)
if(BROOK_GENERIC_INSTALL)
    if(NOT BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE STREQUAL "")
        message(FATAL_ERROR "Generic installs obtain bridge operators from the validated boot ESP handoff")
    endif()
    set(BROOK_BRIDGE_V3 ON)
endif()
if(BROOK_BRIDGE_V3 AND BROOK_QEMU_LEGACY_OUTBOUND_DEBUG)
    message(FATAL_ERROR "Bridge v3 excludes the legacy outbound debug channel")
endif()
option(BROOK_MAPPING_TEST_HOOKS "Enable guest-controlled mapping fault barriers (test kernels only)" OFF)
option(BROOK_EPOLL_TARGET_DIAGNOSTICS "Record epoll target representations for opt-in investigation" OFF)
option(BROOK_IA32_ENTRY "Compile the mixed-mode IA-32 entry (runtime flag, ia32_policy.h; off until 32-bit userland starts)" ON)
option(BROOK_REGISTER_TEST_HOOKS "Enable controlled kernel register probes (test kernels only)" OFF)
option(BROOK_RUST_PANIC_TEST_HOOK "Call a Rust export that panics right after the Rust self test (QEMU test kernels only)" OFF)
option(BROOK_GPU_CAPTURE_FAULT_TEST "Enable exact-signature GPU capture panic test (test kernels only)" OFF)
# Generic Dell media builds take the coherent path by default: same Dell GT2,
# same RCS worker and WB LLC/eLLC PPGTT policy as the guarded gen-4xx images,
# where it has been on since gen 347. Without it every job clflushes every
# page of every user buffer twice (12 Dec: gpu-submit 20-56% of a CPU under
# Glass at 3200x1800). Pass -DBROOK_BDW_COHERENT_RENDER=OFF to keep flushes.
if(BROOK_GENERIC_DELL_MEDIA)
    set(BROOK_BDW_COHERENT_RENDER_DEFAULT ON)
else()
    set(BROOK_BDW_COHERENT_RENDER_DEFAULT OFF)
endif()
option(BROOK_BDW_COHERENT_RENDER "Qualify coherent Broadwell LLC render data" ${BROOK_BDW_COHERENT_RENDER_DEFAULT})
option(BROOK_BDW_RPS_TRIAL "Enable the bounded Broadwell 500 MHz render-clock trial" OFF)
option(BROOK_BDW_CACHE_PROBE "Enable a root-only disposable Broadwell cache-coherency probe" OFF)
option(BROOK_BDW_PERSISTENT_SCANOUT_MAP "Build the runtime-gated persistent GOP map for Broadwell BCS presents" OFF)
option(BROOK_BDW_SCANOUT_FLIP "Build the runtime-gated Broadwell primary-plane page flip (read-only probe first)" OFF)
option(BROOK_BDW_ZERO_COPY_SCANOUT "Build runtime-gated zero-copy scanout of renderer images (requires BROOK_BDW_SCANOUT_FLIP)" OFF)
option(BROOK_BDW_VIDEO_ENGINE "Build runtime-gated Broadwell VCS0 video engine bring-up (VA-API phase 1)" OFF)
option(BROOK_GPU_SUBMISSION_TIMING "Record bounded GPU submission timing (diagnostic kernels only)" OFF)
option(BROOK_HIGHRES_TRANSIENT "Offer same-boot highres timer control (refused where the lapic-timer-lost-deep-cstate quirk is active)" ON)
option(BROOK_GPU_BLOCKED_RECOVERY_TEST "Allow synthetic pending GPU fences (test kernels only)" OFF)
option(BROOK_EFI_SHUTDOWN_TEST "Enable disposable QEMU-only early UEFI shutdown experiment" OFF)
option(BROOK_DELL_ACPI_MONITOR "Include the opt-in Dell XPS 9343 AC monitor" OFF)
option(BROOK_AHCI_WRITE_TEST_HOOKS "Enable disposable QEMU SATA write test (never use on hardware)" OFF)
option(BROOK_USB_SEAL_TEST_HOOKS "Disposable QEMU USB-system seal write test (never use on hardware)" OFF)
option(BROOK_AHCI_PANIC_TEST "Enable disposable QEMU-only panic disk capture test" OFF)
option(BROOK_AHCI_PANIC_CONTENTION_TEST "Enable disposable guarded QEMU AHCI contention test" OFF)
option(BROOK_SSD_INSTALLER "Enable the boot-pinned, one-shot physical SSD installer" OFF)
option(BROOK_SSD_GUARD_CHECK "Enable isolated SSD guard reservation test boot" OFF)
option(BROOK_SSD_GUARD_PENDING_TEST "Enable disposable QEMU-only pending guard transaction" OFF)
option(BROOK_SSD_GUARD_EXT2_TEST "Enable disposable QEMU-only guarded ext2 repair" OFF)
option(BROOK_SSD_GUARD_COMPLETE_TEST "Enable disposable QEMU-only guard completion" OFF)
option(BROOK_SSD_AUTO_RECOVERY "Build isolated, identity-bound automatic SSD recovery" OFF)
option(BROOK_VM_PERSISTENT_AHCI "Admit a configured, identity-checked AHCI disk in VMware or QEMU" OFF)
option(BROOK_SSD_GUARDED_DESKTOP "Enable checked desktop handoff from the automatic guard kernel" OFF)
option(BROOK_SSD_GUARDED_DESKTOP_RESET "Arm panic reset after checked guarded desktop handoff" OFF)
option(BROOK_SSD_GUARDED_DESKTOP_RESET_TEST "Enable disposable QEMU guarded desktop panic reset test" OFF)
# BRKVOL1 encrypted data volumes + TPM sealing (docs/brkvol1-format.md). Off for
# every hardware set; even when compiled in, the `volume-encryption` and
# `tpm-seal` boot flags default off. The QEMU test option defaults both flags
# on and reads test secrets from initrd files: disposable QEMU kernels only.
option(BROOK_VOLUME_ENCRYPTION "Compile BRKVOL1 volume encryption and the TPM seal path" OFF)
option(BROOK_CRYPTVOL_QEMU_TEST "Disposable QEMU proof kernel: flags on, secrets from initrd files" OFF)
option(BROOK_BRKVOL_QEMU_SCRIPT "Disposable QEMU proof kernel: volume-encryption on, run /nix/var/brkvol-script" OFF)
set(BROOK_CRYPTVOL_ROLE "dev" CACHE STRING "Role string measured into PCR 12 with the update authority")
if(BROOK_CRYPTVOL_QEMU_TEST AND NOT BROOK_VOLUME_ENCRYPTION)
    message(FATAL_ERROR "The cryptvol QEMU test requires BROOK_VOLUME_ENCRYPTION")
endif()
if(BROOK_BRKVOL_QEMU_SCRIPT AND (NOT BROOK_VOLUME_ENCRYPTION OR BROOK_CRYPTVOL_QEMU_TEST))
    message(FATAL_ERROR "The BRKVOL QEMU script needs BROOK_VOLUME_ENCRYPTION without the legacy cryptvol test")
endif()
if(BROOK_BRKVOL_QEMU_SCRIPT AND (BROOK_SSD_INSTALLER OR BROOK_SSD_AUTO_RECOVERY OR BROOK_RTX_PAIRING_RUNTIME OR BROOK_BRIDGE_V3))
    message(FATAL_ERROR "The BRKVOL QEMU script kernel cannot be a hardware image")
endif()
if(BROOK_CRYPTVOL_QEMU_TEST AND (BROOK_SSD_INSTALLER OR BROOK_SSD_AUTO_RECOVERY OR BROOK_RTX_PAIRING_RUNTIME))
    message(FATAL_ERROR "The cryptvol QEMU test kernel cannot be a hardware image")
endif()
if(BROOK_VM_PERSISTENT_AHCI AND NOT BROOK_SSD_AUTO_RECOVERY)
    message(FATAL_ERROR "Persistent VM AHCI requires isolated automatic recovery")
endif()
if(BROOK_SSD_GUARDED_DESKTOP AND NOT BROOK_SSD_AUTO_RECOVERY)
    message(FATAL_ERROR "Guarded desktop requires automatic recovery")
endif()
if(BROOK_AHCI_PANIC_CONTENTION_TEST AND (NOT BROOK_SSD_GUARDED_DESKTOP OR BROOK_SSD_INSTALLER))
    message(FATAL_ERROR "AHCI panic contention fixture requires guarded desktop and excludes the installer")
endif()
if(BROOK_SSD_GUARDED_DESKTOP_RESET_TEST AND NOT BROOK_SSD_GUARDED_DESKTOP)
    message(FATAL_ERROR "Guarded desktop reset test requires guarded desktop")
endif()
if(BROOK_SSD_GUARDED_DESKTOP_RESET AND (NOT BROOK_SSD_GUARDED_DESKTOP OR BROOK_SSD_GUARDED_DESKTOP_RESET_TEST))
    message(FATAL_ERROR "Guarded desktop reset requires guarded desktop and excludes the QEMU reset test")
endif()
if(BROOK_SSD_INSTALLER AND BROOK_AHCI_WRITE_TEST_HOOKS)
    message(FATAL_ERROR "Physical installer and disposable write hooks cannot coexist")
endif()
if(BROOK_RTX_PAIRING_RUNTIME AND (NOT BROOK_BRIDGE_V3 OR BROOK_GENERIC_INSTALL OR BROOK_SSD_GUARD_CHECK OR BROOK_SSD_INSTALLER))
    message(FATAL_ERROR "RTX local pairing requires v3 and excludes generic and SSD guard/installer boot")
endif()
if(BROOK_RTX_PAIRING_INERT_FIXTURE AND (NOT BROOK_RTX_PAIRING_RUNTIME OR
        NOT BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE STREQUAL "" OR
        NOT BROOK_RTX_PAIRING_WORKER_SHA256 STREQUAL ""))
    message(FATAL_ERROR "The inert RTX fixture requires the display runtime with no worker pin or operator file")
endif()
if(BROOK_RTX_PAIRING_RUNTIME AND NOT BROOK_RTX_PAIRING_INERT_FIXTURE)
    string(LENGTH "${BROOK_RTX_PAIRING_WORKER_SHA256}" pairingDigestLength)
    if(NOT pairingDigestLength EQUAL 64 OR BROOK_RTX_PAIRING_WORKER_SHA256 MATCHES "[^0-9a-f]|^0+$")
        message(FATAL_ERROR "RTX local pairing requires the exact nonzero worker SHA-256")
    endif()
endif()
if(BROOK_AHCI_PANIC_TEST AND (BROOK_SSD_INSTALLER OR BROOK_AHCI_WRITE_TEST_HOOKS OR BROOK_SSD_GUARD_CHECK))
    message(FATAL_ERROR "Panic disk test cannot coexist with installer or other writable test modes")
endif()
if(BROOK_SSD_GUARD_CHECK AND (BROOK_SSD_INSTALLER OR BROOK_AHCI_WRITE_TEST_HOOKS))
    message(FATAL_ERROR "Guard test boot cannot coexist with installer or writable test hooks")
endif()
if(BROOK_SSD_GUARD_PENDING_TEST AND NOT BROOK_SSD_GUARD_CHECK)
    message(FATAL_ERROR "Pending guard test requires the isolated guard check boot")
endif()
if(BROOK_SSD_GUARD_EXT2_TEST AND NOT BROOK_SSD_GUARD_PENDING_TEST)
    message(FATAL_ERROR "Guarded ext2 test requires the disposable pending test")
endif()
if(BROOK_SSD_GUARD_COMPLETE_TEST AND NOT BROOK_SSD_GUARD_EXT2_TEST)
    message(FATAL_ERROR "Guard completion test requires the disposable ext2 repair test")
endif()
if(BROOK_SSD_AUTO_RECOVERY AND (NOT BROOK_SSD_GUARD_CHECK OR BROOK_SSD_GUARD_PENDING_TEST OR BROOK_SSD_GUARD_EXT2_TEST OR BROOK_SSD_GUARD_COMPLETE_TEST))
    message(FATAL_ERROR "Automatic recovery requires isolated guard boot and excludes disposable hooks")
endif()
option(BROOK_SCHED_START_TEST_HOOKS "Force delayed-AP first-dispatch regression cases (test kernels only)" OFF)
set(BROOK_SMP_BOOT_TEST_STAGE "0" CACHE STRING "Test-only AP3 delay: 0 disabled, 1 trampoline, 2 private stack")
if(NOT BROOK_SMP_BOOT_TEST_STAGE MATCHES "^[012]$")
    message(FATAL_ERROR "BROOK_SMP_BOOT_TEST_STAGE must be 0, 1 or 2")
endif()

if(NOT DEFINED BROOK_ROOT)
    set(BROOK_ROOT "${CMAKE_SOURCE_DIR}/../..")
endif()

include("${BROOK_ROOT}/cmake/EevdfExperiment.cmake")

set(SHARED_INCLUDE_DIRS
    "${BROOK_ROOT}/src/shared"
    "${BROOK_ROOT}/src/shared/inc_km"
    "${BROOK_ROOT}/src/rust_interface/generated"
)

# ---------------------------------------------------------------------------
# Font atlas baking — run at configure time so the generated source is always
# available before the build step starts.
# ---------------------------------------------------------------------------

# Allow override via environment variable (set by shell.nix).
if(DEFINED ENV{HACK_FONT_TTF} AND EXISTS "$ENV{HACK_FONT_TTF}")
    set(BROOK_FONT_TTF "$ENV{HACK_FONT_TTF}")
else()
    # Fallback: search common nix store paths.
    file(GLOB FONT_CANDIDATES
        "/nix/store/*/hack-font-*/share/fonts/truetype/Hack-Regular.ttf"
    )
    if(FONT_CANDIDATES)
        list(GET FONT_CANDIDATES 0 BROOK_FONT_TTF)
    else()
        message(FATAL_ERROR
            "Hack font not found. Run from the Brook nix-shell:\n"
            "  nix-shell  (sets HACK_FONT_TTF automatically)")
    endif()
endif()

set(BROOK_FONT_SIZE 16)
set(FONT_ATLAS_CPP "${CMAKE_CURRENT_BINARY_DIR}/font_atlas.cpp")
set(FAT_IMAGE_CPP  "${CMAKE_CURRENT_BINARY_DIR}/fat_test_image.cpp")

# Resolve against this build environment on every configure. An older cached
# Python environment can lack Pillow after branding becomes a build input.
find_program(BROOK_PYTHON3 python3 REQUIRED NO_CACHE)
include("${BROOK_ROOT}/cmake/CursorArtwork.cmake")
brook_cursor_artwork("${BROOK_PYTHON3}")

# Compile the Linux userspace ABI separately from the kernel target flags.
find_program(BROOK_VDSO_CLANG clang REQUIRED NO_CACHE)
set(VDSO_ELF "${CMAKE_CURRENT_BINARY_DIR}/brook-vdso.so")
set(VDSO_CPP "${CMAKE_CURRENT_BINARY_DIR}/vdso_code_page.cpp")
add_custom_command(
    OUTPUT "${VDSO_ELF}" "${VDSO_CPP}"
    COMMAND ${BROOK_VDSO_CLANG} --target=x86_64-linux-gnu -O2 -Wall -Wextra -Werror
            -ffreestanding -fPIC -fno-builtin -fno-stack-protector
            -fno-asynchronous-unwind-tables -fno-unwind-tables -nostdlib
            -fuse-ld=lld -shared -Wl,-Bsymbolic -Wl,--hash-style=both
            -Wl,-soname=linux-vdso.so.1
            "-Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/vdso/layout.ld"
            "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/vdso/versions.map"
            "${CMAKE_CURRENT_SOURCE_DIR}/vdso/clock.c" -o "${VDSO_ELF}"
    COMMAND ${BROOK_PYTHON3} "${BROOK_ROOT}/scripts/bake_vdso.py"
            "${VDSO_ELF}" --cpp "${VDSO_CPP}"
    DEPENDS vdso/clock.c vdso/layout.ld vdso/versions.map "${BROOK_ROOT}/src/shared/pvclock_page.h"
            "${BROOK_ROOT}/scripts/bake_vdso.py"
    COMMENT "Building and validating Linux clock vDSO"
    VERBATIM
)

# Bake branding from the tracked source rather than a stale checked-in array.
set(BROOK_VOLUME_POP_ASSET "${CMAKE_CURRENT_SOURCE_DIR}/assets/volume-pop.s16le")
set(BOOT_LOGO_HEADER "${CMAKE_CURRENT_BINARY_DIR}/brook_boot_logo_data.h")
add_custom_command(
    OUTPUT "${BOOT_LOGO_HEADER}"
    COMMAND ${BROOK_PYTHON3} "${BROOK_ROOT}/scripts/bake_logo.py"
            "${BROOK_ROOT}/data/branding/brook-mark.png"
            "${BOOT_LOGO_HEADER}" 300
    DEPENDS "${BROOK_ROOT}/scripts/bake_logo.py"
            "${BROOK_ROOT}/data/branding/brook-mark.png"
    COMMENT "Baking Brook boot logo"
    VERBATIM
)

# Generate the atlas as a build dependency so unchanged inputs preserve it.
add_custom_command(
    OUTPUT  "${FONT_ATLAS_CPP}"
    COMMAND ${BROOK_PYTHON3}
            "${BROOK_ROOT}/scripts/bake_font.py"
            "${BROOK_FONT_TTF}"
            "${BROOK_FONT_SIZE}"
            "${FONT_ATLAS_CPP}"
    DEPENDS "${BROOK_ROOT}/scripts/bake_font.py" "${BROOK_FONT_TTF}" "${BROOK_PYTHON3}"
    COMMENT "Baking font atlas (${BROOK_FONT_SIZE}px Hack)"
    VERBATIM
)

# A separate proportional UI atlas leaves terminal advances unchanged.
set(BROOK_DESKTOP_FONT_TTF "${BROOK_FONT_TTF}")
if(DEFINED ENV{BROOK_DESKTOP_FONT_TTF} AND EXISTS "$ENV{BROOK_DESKTOP_FONT_TTF}")
    set(BROOK_DESKTOP_FONT_TTF "$ENV{BROOK_DESKTOP_FONT_TTF}")
endif()
set(DESKTOP_FONT_SOURCES "")
include("${BROOK_ROOT}/cmake/ChromeFonts.cmake")
brook_chrome_fonts(DESKTOP_FONT_SOURCES "${BROOK_PYTHON3}" "${BROOK_DESKTOP_FONT_TTF}" "${BROOK_FONT_TTF}"
                   "${CMAKE_CURRENT_BINARY_DIR}" NATIVE)

# ---------------------------------------------------------------------------
# FAT test image baking — generates a small FAT16 ramdisk embedded in the kernel.
# ---------------------------------------------------------------------------

set(FAT_IMAGE_SIZE_KB 360)
add_custom_command(
    OUTPUT  "${FAT_IMAGE_CPP}"
    COMMAND ${BROOK_PYTHON3}
            "${BROOK_ROOT}/scripts/make_fat_image.py"
            "${FAT_IMAGE_CPP}"
            "${FAT_IMAGE_SIZE_KB}"
    DEPENDS "${BROOK_ROOT}/scripts/make_fat_image.py" "${BROOK_PYTHON3}"
    COMMENT "Baking FAT test image (${FAT_IMAGE_SIZE_KB} KB)"
    VERBATIM
)

# ---------------------------------------------------------------------------
# FatFS build-directory copy
# ---------------------------------------------------------------------------
# FatFS ff.c uses #include "ffconf.h" which always finds the co-located file.
# To override settings without modifying the submodule, we copy the FatFS
# sources into the build tree and overlay our custom ffconf.h.

set(FATFS_SRC_DIR "${BROOK_ROOT}/src/third_party/fatfs/source")
set(FATFS_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/fatfs")

include("${BROOK_ROOT}/cmake/PrepareFatFs.cmake")
brook_prepare_fatfs("${FATFS_BUILD_DIR}")

# ---------------------------------------------------------------------------
# Kernel symbol address table (addr → name reverse lookup for crash dumps)
# ---------------------------------------------------------------------------
# This is a two-pass build: the first link uses an empty stub table, then a
# POST_BUILD step runs gen_ksym_table.py on the ELF to produce the real table.
# Run 'cmake --build' a second time for the final symbol table to be linked in.

set(KSYM_TABLE_CPP "${CMAKE_CURRENT_BINARY_DIR}/ksym_addr_table.cpp")

if(NOT EXISTS "${KSYM_TABLE_CPP}")
    file(WRITE "${KSYM_TABLE_CPP}"
"// Stub — will be replaced by gen_ksym_table.py after first link\n\
#include \"ksym_addrs.h\"\n\
namespace brook {\n\
extern const KsymAddrEntry g_ksymAddrTable[] = {{0,\"(none)\"}};\n\
extern const uint32_t g_ksymAddrCount = 0;\n\
}\n")
endif()

# ---------------------------------------------------------------------------
# Kernel executable
# ---------------------------------------------------------------------------

add_executable(kernel
    "${CMAKE_CURRENT_BINARY_DIR}/cursor_artwork_data.inc"
    src/cursor_artwork.cpp
    src/kernel_capabilities.cpp
    src/volume_pop.cpp
    "${BOOT_LOGO_HEADER}"
    src/kernel.cpp
    src/boot_volume_key.cpp
    src/cpu.cpp
    src/device.cpp
    src/fatfs_glue.cpp
    src/fw_cfg.cpp
    src/gdt.cpp
    src/idt.cpp
    src/ia32_tls.cpp
    src/input.cpp
    src/keyboard.cpp
    src/kprintf.cpp
    src/ksymtab.cpp
    src/module.cpp
    src/panic.cpp
    src/panic_test_reset.cpp
    src/panic_qr.cpp
    src/rust_runtime.cpp
    src/debug_pairing_sheet.cpp
    src/debug_pairing_desktop.cpp
    src/base45.cpp
    src/pci.cpp
    src/ramdisk.cpp
    src/fat_image_device.cpp
    src/writable_desktop.cpp
    src/runtime.cpp
    src/syscall.cpp
    src/syscall_common.cpp
    src/syscall_signal.cpp
    src/syscall_eventfd.cpp
    src/inotify.cpp
    src/pidfd.cpp
    src/syscall_timerfd.cpp
    src/syscall_memfd.cpp
    src/syscall_dsp.cpp
    src/syscall_pipe.cpp
    src/syscall_unix_socket.cpp
    src/syscall_maintenance_block.cpp
    src/syscall_drm.cpp
    src/syscall_memory.cpp
    src/syscall_time.cpp
    src/wait_stats.cpp
    src/syscall_poll.cpp
    src/syscall_epoll.cpp
    src/syscall_fd.cpp
    src/syscall_open.cpp
    src/syscall_rw.cpp
    src/syscall_stat.cpp
    src/syscall_dir.cpp
    src/syscall_path.cpp
    src/syscall_file_ops.cpp
    src/syscall_xattr.cpp
    src/syscall_mount.cpp
    src/syscall_ioctl.cpp
    src/nv_drm.cpp
    src/nv_drm_prime.cpp
    src/nv_layer.cpp
    src/gpu_sync.cpp
    src/syscall_socket.cpp
    src/syscall_process.cpp
    src/seccomp_bpf.cpp
    src/seccomp.cpp
    src/syscall_kcmp.cpp
    src/syscall_ptrace.cpp
    src/syscall_exec.cpp
    src/syscall_sched.cpp
    src/syscall_futex.cpp
    src/syscall_cred.cpp
    src/syscall_sysinfo.cpp
    src/compat_census.cpp
    src/devtmpfs.cpp
    src/device_discovery.cpp
    src/fido_hidraw.cpp
    src/lastlog.cpp
    src/syscall_sysv_ipc.cpp
    src/syscall_brook_system.cpp
    src/syscall_brook_wm.cpp
    src/syscall_brook_gpu.cpp
    src/syscall_brook_desktop.cpp
    src/syscall_strace.cpp
    src/user_copy.cpp
    src/user_access_scope.cpp
    src/user_copy_fault.cpp
    src/user_copy.S
    src/posix_timer.cpp
    src/sysv_sem.cpp
    src/sysv_shm.cpp
    src/posix_mqueue.cpp
    src/signal_fd.cpp
    src/process.cpp
    src/system_message.cpp
    src/memory/oom_recovery.cpp
    src/memory/address_space.cpp
    src/fs/compressed_vfs.cpp
    src/fs/compressed_image.cpp
    src/fs/ntfs_volume.cpp
    src/fs/ntfs_vfs.cpp
    src/memory/compressed_page_pool.cpp
    src/memory/page_store.cpp
    src/memory/page_store_probe.cpp
    src/memory/pageable_memory.cpp
    src/memory/mapping_transaction.cpp
    src/memory/file_page_cache_reclaim.cpp
    src/memory/file_page_cache.cpp
    src/memory/exec_page_cache.cpp
    src/memory/file_object.cpp
    src/record_locks.cpp
    src/file_locks.cpp
    src/memory/file_mapping_registry.cpp
    src/memory/mapping_pin_registry.cpp
    src/memory/mapping_ranges.cpp
    src/memory/user_mapping.cpp
    src/memory/mapping_access_timing.cpp
    src/scheduler.cpp
    src/compositor.cpp
    src/compositor_scene.cpp
    src/window.cpp
    src/agent_status.cpp
    src/session_lock.cpp
    src/session_lock_crypto.cpp
    src/desktop_disk_popup.cpp
    src/desktop_stats_popup.cpp
    src/desktop_task_manager.cpp
    src/process_resident.cpp
    src/chrome_raster.cpp
    src/chrome_frame.cpp
    src/chrome_shell.cpp
    src/chrome_snip.cpp
    src/snip.cpp
    src/chrome_launcher.cpp
    src/launcher_model.cpp
    src/shell_service.cpp
    src/system_notification.cpp
    src/terminal.cpp
    src/rtc.cpp
    src/boot_timezone.cpp
    src/kvmclock.cpp
    src/vmware_clock.cpp
    src/vmware_tools.cpp
    src/tsc_clock.cpp
    src/vdso.cpp
    src/display.cpp
    src/display_power.cpp
    src/display_idle.cpp
    src/display_output.cpp
    src/ahci_observe.cpp
    src/hw_inventory.cpp
    src/reset_cause.cpp
    src/platform/identity.cpp
    src/platform/quirks.cpp
    src/ia32_policy.cpp
    src/debug_bridge_v3_absent.cpp
    src/boot_status.cpp
    src/boot_stick.cpp
    src/boot_volume_scan.cpp
    src/boot_modules.cpp
    src/boot_features.cpp
    src/usb_system.cpp
    src/volumes.cpp
    src/usb_system_fsck.cpp
    src/live_store.cpp
    src/hda_observe.cpp
    src/native_tsc_observe.cpp
    src/ahci_readonly.cpp
    src/generic_storage_boot.cpp
    src/generic_data_check.cpp
    src/generic_startup.cpp
    src/ahci_system_volume.cpp
    src/panic_snapshot.cpp
    src/ssd_install_qemu.cpp
    src/dell_audio_probe.cpp
    src/dell_i2c_probe.cpp
    src/intel_vtd_observe.cpp
    src/intel_bdw_scanout.cpp
    src/intel_bdw_scanout_target.cpp
    src/intel_bdw_prepare.cpp
    src/intel_bdw_buffer.cpp
    src/intel_bdw_file.cpp
    src/intel_bdw_exec_snapshot.cpp
    src/intel_bdw_ioctl.cpp
    src/intel_bdw_wait_queue.cpp
    src/intel_bdw_hang_diag.cpp
    src/gpu_compositor.cpp
    src/frame_timing.cpp
    src/gpu_app.cpp
    src/gpu_completion.cpp
    src/cursor_timing.cpp
    src/mouse.cpp
    src/shell.cpp
    src/audio.cpp
    src/audio_settings.cpp
    src/thermal_sampler.cpp
    src/cpu_idle.cpp
    src/syscall_timing.cpp
    src/sched_decision_trace.cpp
    src/boot_logo.cpp
    src/klog.cpp
    src/smp.cpp
    src/ap_trampoline.S
    src/context_switch.S
    src/exception_stubs.S
    src/elf_loader.cpp
    src/exec_image.cpp
    src/vfs.cpp
    src/tmpfs.cpp
    src/compat_paths.cpp
    src/process_fs.cpp
    src/process_namespaces.cpp
    src/pid_namespace.cpp
    src/fs_context.cpp
    src/fatfs_vfs.cpp
    src/guard_readonly_view.cpp
    src/guard_checker_session.cpp
    src/ext2_vfs.cpp
    src/ext4_vfs.cpp
    src/procfs.cpp
    src/procfs_vfs.cpp
    src/net.cpp
    src/core_dump.cpp
    src/fault_signal_log.cpp
    src/core_autodump.cpp
    src/shutdown.cpp
    src/platform_power.cpp
    src/usb_boot_health.cpp
    src/lifecycle_channel.cpp
    src/debug_epoch.cpp
    src/debug_presence.cpp
    src/debug_hardware.cpp
    src/debug_jobs.cpp
    src/debug_ui.cpp
    src/tcp.cpp
    src/virtio_blk.cpp
    src/gpt.cpp
    src/acpi.cpp
    src/tpm.cpp
    src/boot_timing.cpp
    src/apic.cpp
    src/stall_watch.cpp
    src/sched_watchdog.cpp
    src/fault_guard.cpp
    src/stall_record.cpp
    src/last_gasp.cpp
    src/hard_lockup.cpp
    src/lock_watch.cpp
    src/tlb_test.cpp
    src/tty.cpp
    src/sync/kmutex.cpp
    src/sync/krwlock.cpp
    src/sync/ksemaphore.cpp
    src/serial_writer.cpp
    src/profiler.cpp
    src/flight_recorder.cpp
    src/flight_recorder_runtime.cpp
    src/watchdog.cpp
    src/sched_policy.cpp
    src/exception_info.cpp
    src/debug_overlay.cpp
    src/panic_screen.cpp
    # Default scheduler policy (statically linked fallback)
    "${BROOK_ROOT}/src/modules/sched_rr.cpp"
    # Memory subsystem
    src/memory/virtual_memory.cpp
    # Dell/Broadwell GPU work inside the VMM kernel page-table critical section
    src/intel_bdw_critical.cpp
    src/memory/physical_memory.cpp
    src/memory/heap.cpp
    src/ksym_addrs.cpp
    "${KSYM_TABLE_CPP}"
    "${FONT_ATLAS_CPP}"
    "${VDSO_CPP}"
    ${DESKTOP_FONT_SOURCES}
    "${BROOK_ROOT}/src/shared/src_km/serial.cpp"
    # FatFS (C source — compiled from a build-dir copy so our ffconf.h overlay
    # is found naturally by #include "ffconf.h" in ff.c / ff.h).
    "${FATFS_BUILD_DIR}/ff.c"
    "${FATFS_BUILD_DIR}/ffsystem.c"
    "${FATFS_BUILD_DIR}/ffunicode.c"
    # Nayuki QR Code Generator (C source)
    "${BROOK_ROOT}/src/third_party/qrcodegen/qrcodegen.c"
    # LZ4 compression (C source) — used in panic QR for data compression
    "${BROOK_ROOT}/src/third_party/lz4/lz4.c"
)

target_include_directories(kernel PRIVATE
    ${SHARED_INCLUDE_DIRS}
    "${CMAKE_CURRENT_SOURCE_DIR}/src"      # kernel src
    "${CMAKE_CURRENT_SOURCE_DIR}/src/memory" # memory subsystem headers
    "${CMAKE_CURRENT_BINARY_DIR}"          # for the generated font_atlas.cpp
    "${FATFS_BUILD_DIR}"                  # ff.h, diskio.h, our ffconf.h overlay
    "${BROOK_ROOT}/src/third_party/qrcodegen"    # qrcodegen.h
    "${BROOK_ROOT}/src/third_party/lz4"          # lz4.h
)

set(monocypher "${BROOK_ROOT}/src/third_party/monocypher")
target_sources(kernel PRIVATE "${monocypher}/monocypher.c" "${monocypher}/monocypher-ed25519.c")
target_include_directories(kernel PRIVATE "${monocypher}")

if(BROOK_GENERIC_INSTALL)
    target_sources(kernel PRIVATE src/generic_running_pair.cpp)
    target_compile_definitions(kernel PRIVATE BROOK_GENERIC_INSTALL=1)
    target_sources(kernel PRIVATE src/generic_esp_publication.cpp)
    if(NOT BROOK_GENERIC_UPDATE_PUBLIC_KEY STREQUAL "")
        set_source_files_properties(src/generic_esp_publication.cpp PROPERTIES
            COMPILE_DEFINITIONS BROOK_GENERIC_UPDATE_PUBLIC_KEY="${BROOK_GENERIC_UPDATE_PUBLIC_KEY}")
    endif()
endif()
if(BROOK_GENERIC_PAIRING_RUNTIME)
    target_compile_definitions(kernel PRIVATE BROOK_GENERIC_PAIRING_RUNTIME=1)
    target_sources(kernel PRIVATE src/debug_pairing_worker.cpp)
endif()
if(BROOK_GENERIC_FSCK_STALL_TEST)
    target_compile_definitions(kernel PRIVATE BROOK_GENERIC_FSCK_STALL_TEST=1)
endif()
if(BROOK_VOLUME_ENCRYPTION)
    set(brook_crypt_sources
        "${BROOK_ROOT}/src/shared/crypt/crypt_prims.c"
        "${BROOK_ROOT}/src/shared/crypt/brkvol.c"
        "${BROOK_ROOT}/src/third_party/bearssl/aes_ct64.c"
        "${BROOK_ROOT}/src/third_party/bearssl/aes_ct64_enc.c"
        "${BROOK_ROOT}/src/third_party/bearssl/aes_ct64_dec.c"
        "${BROOK_ROOT}/src/third_party/bearssl/ghash_ctmul64.c")
    target_sources(kernel PRIVATE ${brook_crypt_sources}
        src/cryptvol.cpp src/debug_brkvol.cpp "${BROOK_ROOT}/src/shared/crypt/xts_aesni.c")
    # AES-NI XTS for cryptvol data units (io-perf, 12 Dec). Kernel threads
    # already use SSE (per-thread FPU state); this file adds the AES opcodes
    # and is called only after a CPUID check.
    set_source_files_properties("${BROOK_ROOT}/src/shared/crypt/xts_aesni.c" PROPERTIES COMPILE_OPTIONS "-maes")
    # Integer-only constant-time code; keep it off the SIMD state like other
    # third-party C in the kernel.
    set_source_files_properties(${brook_crypt_sources} PROPERTIES COMPILE_OPTIONS
        "-mgeneral-regs-only;-mno-sse;-mno-sse2;-mfpmath=;-Wno-unused-parameter;-Wno-sign-compare")
    target_compile_definitions(kernel PRIVATE BROOK_VOLUME_ENCRYPTION=1
        "BROOK_CRYPTVOL_ROLE=\"${BROOK_CRYPTVOL_ROLE}\"")
    # TPM seal path (13 Dec, reseal option C): production volume-encryption
    # kernels pre-seal a TPM-only slot for a staged loader and prune stale
    # ones. Transient objects only, behind tpm2::SealCommandAllowed.
    target_sources(kernel PRIVATE src/tpm2/tpm2_client.cpp src/tpm2/tpm2_brkvol.cpp)
    target_compile_definitions(kernel PRIVATE BROOK_TPM_SEAL=1)
    if(BROOK_CRYPTVOL_QEMU_TEST)
        target_compile_definitions(kernel PRIVATE BROOK_CRYPTVOL_QEMU_TEST=1)
    endif()
    if(BROOK_BRKVOL_QEMU_SCRIPT)
        target_compile_definitions(kernel PRIVATE BROOK_BRKVOL_QEMU_SCRIPT=1)
    endif()
endif()

if(BROOK_BRIDGE_V3)
    set(operator_keys "")
    set(policy_bytes 0)
    if(NOT BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE STREQUAL "")
        if(NOT IS_ABSOLUTE "${BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE}")
            message(FATAL_ERROR "Bridge v3 operator keys require an absolute path")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE}")
        file(SIZE "${BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE}" policy_bytes)
        if(policy_bytes GREATER 130)
            message(FATAL_ERROR "Bridge v3 policy may contain at most two keys")
        endif()
        file(READ "${BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE}" operator_keys)
    endif()
    string(REGEX MATCHALL "[0-9a-f]+\n" key_lines "${operator_keys}")
    string(JOIN "" canonical_keys ${key_lines})
    string(LENGTH "${canonical_keys}" canonical_bytes)
    list(LENGTH key_lines key_count)
    list(REMOVE_DUPLICATES key_lines)
    list(LENGTH key_lines unique_count)
    if(NOT canonical_keys STREQUAL operator_keys OR NOT canonical_bytes EQUAL policy_bytes OR
       key_count GREATER 2 OR NOT key_count EQUAL unique_count)
        message(FATAL_ERROR "Bridge v3 policy requires up to two unique lowercase hexadecimal keys")
    endif()
    foreach(key IN LISTS key_lines)
        string(LENGTH "${key}" key_bytes)
        if(NOT key_bytes EQUAL 65 OR key MATCHES "^0+\n$")
            message(FATAL_ERROR "Bridge v3 policy requires one nonzero 64-digit key per line")
        endif()
    endforeach()
    string(REPLACE "\n" "\\n" operator_keys_literal "${operator_keys}")
    configure_file(src/debug_bridge_v3_keys.h.in debug_bridge_v3_keys.h @ONLY)
    target_sources(kernel PRIVATE src/debug_bridge_v3.cpp src/debug_bridge_v3_generic.cpp src/debug_bridge_v3_status.cpp src/debug_bridge_ro.cpp "${BROOK_ROOT}/src/shared/update/bridge_v3.c")
    target_include_directories(kernel PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_definitions(kernel PRIVATE BROOK_BRIDGE_V3=1)
endif()
if(BROOK_QEMU_LEGACY_OUTBOUND_DEBUG)
    target_compile_definitions(kernel PRIVATE BROOK_QEMU_LEGACY_OUTBOUND_DEBUG=1)
endif()
if(BROOK_RTX_PAIRING_RUNTIME)
    target_compile_definitions(kernel PRIVATE BROOK_RTX_PAIRING_RUNTIME=1)
    target_sources(kernel PRIVATE src/rtx_pairing_raster.cpp src/rtx_pairing_controller.cpp
        src/rtx_pairing_native.cpp src/rtx_pairing_desktop.cpp)
    if(BROOK_RTX_PAIRING_INERT_FIXTURE)
        target_compile_definitions(kernel PRIVATE BROOK_RTX_PAIRING_INERT_FIXTURE=1)
    else()
        configure_file(src/rtx_pairing_worker_digest.h.in rtx_pairing_worker_digest.h @ONLY)
        target_sources(kernel PRIVATE src/rtx_pairing_worker_image.cpp src/rtx_pairing_process.cpp
            src/rtx_pairing_start.cpp src/rtx_pairing_painter.cpp src/debug_pairing_sheet.cpp
            src/rtx_pairing_worker_ipc.cpp src/rtx_pairing_worker_syscall.cpp
            src/rtx_pairing_runtime.cpp src/rtx_pairing_runtime_kernel.cpp)
    endif()
endif()

target_compile_options(kernel PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wshadow
    -Wno-unused-parameter
    -Wno-unused-command-line-argument
    -msse2
    # SSE is the x86-64 default. Keep the explicit setting on other builds,
    # but let the ACPI interrupt code disable SIMD with -mgeneral-regs-only.
    $<$<NOT:$<BOOL:${BROOK_DELL_ACPI_MONITOR}>>:-mfpmath=sse>
    -fno-omit-frame-pointer  # enable RBP frame chain for profiler stack walking
)

# ---------------------------------------------------------------------------
# Build info defines (git hash + timestamp) for crash dumps
# ---------------------------------------------------------------------------
set(BUILD_INFO_CPP "${CMAKE_CURRENT_BINARY_DIR}/build_info_generated.cpp")
add_custom_target(refresh_build_info
    COMMAND ${BROOK_PYTHON3} "${BROOK_ROOT}/scripts/write_build_info.py"
            "${BROOK_ROOT}" "${BUILD_INFO_CPP}"
    BYPRODUCTS "${BUILD_INFO_CPP}"
    VERBATIM)
set_source_files_properties("${BUILD_INFO_CPP}" PROPERTIES GENERATED TRUE)
target_sources(kernel PRIVATE "${BUILD_INFO_CPP}")
add_dependencies(kernel refresh_build_info)
target_compile_definitions(kernel PRIVATE __BROOK_KERNEL__=1)
if(BROOK_DELL_ACPI_MONITOR)
    include(FetchContent)
    find_program(BROOK_PATCH patch REQUIRED)
    set(BROOK_UACPI_ARCHIVE "https://codeload.github.com/uACPI/uACPI/tar.gz/refs/tags/6.1.0"
        CACHE STRING "URL or local path of the pinned uACPI 6.1.0 archive")
    FetchContent_Declare(brook_uacpi
        URL "${BROOK_UACPI_ARCHIVE}"
        URL_HASH SHA256=3ea319c53984b90a65aacb55b868aab5a66cc7765ee06474e174eb70cc884519
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE
        PATCH_COMMAND "${BROOK_PATCH}" --batch -p1 -i "${BROOK_ROOT}/cmake/patches/uacpi-dell-monitor.patch")
    FetchContent_MakeAvailable(brook_uacpi)
    include("${brook_uacpi_SOURCE_DIR}/uacpi.cmake")
    target_sources(kernel PRIVATE ${UACPI_SOURCES} src/dell_acpi_monitor.cpp)
    set_source_files_properties(${UACPI_SOURCES} src/dell_acpi_monitor.cpp
        PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only")
    target_include_directories(kernel SYSTEM PRIVATE ${UACPI_INCLUDES})
    target_compile_definitions(kernel PRIVATE BROOK_DELL_ACPI_MONITOR=1 UACPI_NATIVE_MMIO UACPI_USE_BUILTIN_STRING)
endif()
if(BROOK_GPU_BLOCKED_RECOVERY_TEST)
    target_compile_definitions(kernel PRIVATE BROOK_GPU_BLOCKED_RECOVERY_TEST=1)
endif()
if(BROOK_EPOLL_TARGET_DIAGNOSTICS)
    target_compile_definitions(kernel PRIVATE BROOK_EPOLL_TARGET_DIAGNOSTICS=1)
endif()
if(BROOK_AHCI_WRITE_TEST_HOOKS)
    target_compile_definitions(kernel PRIVATE BROOK_AHCI_WRITE_TEST_HOOKS=1)
endif()
if(BROOK_USB_SEAL_TEST_HOOKS)
    target_compile_definitions(kernel PRIVATE BROOK_USB_SEAL_TEST_HOOKS=1)
endif()
if(BROOK_AHCI_PANIC_TEST)
    target_compile_definitions(kernel PRIVATE BROOK_AHCI_PANIC_TEST=1)
endif()
if(BROOK_AHCI_PANIC_CONTENTION_TEST)
    target_compile_definitions(kernel PRIVATE BROOK_AHCI_PANIC_CONTENTION_TEST=1)
endif()
if(BROOK_SSD_INSTALLER)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_INSTALLER=1)
endif()
if(BROOK_SSD_GUARD_CHECK)
    target_sources(kernel PRIVATE src/guard_checker_runner.cpp src/guard_fat_profile.cpp)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_GUARD_CHECK=1)
endif()
if(BROOK_SSD_GUARD_PENDING_TEST)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_GUARD_PENDING_TEST=1)
endif()
if(BROOK_SSD_GUARD_PENDING_TEST OR BROOK_SSD_AUTO_RECOVERY)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_GUARD_TRANSACTION=1)
endif()
if(BROOK_SSD_GUARD_EXT2_TEST OR BROOK_SSD_AUTO_RECOVERY)
    target_sources(kernel PRIVATE src/guard_repair_session.cpp)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_GUARD_REPAIR=1)
endif()
if(BROOK_SSD_GUARD_EXT2_TEST)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_GUARD_EXT2_TEST=1)
endif()
if(BROOK_SSD_GUARD_COMPLETE_TEST)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_GUARD_COMPLETE_TEST=1)
endif()
if(BROOK_SSD_GUARD_COMPLETE_TEST OR BROOK_SSD_AUTO_RECOVERY)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_GUARD_COMPLETION=1)
endif()
if(BROOK_SSD_AUTO_RECOVERY)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_AUTO_RECOVERY=1)
endif()
if(BROOK_GPU_CAPTURE_FAULT_TEST)
    target_compile_definitions(kernel PRIVATE BROOK_GPU_CAPTURE_FAULT_TEST=1)
endif()
if(BROOK_GENERIC_DELL_MEDIA)
    target_compile_definitions(kernel PRIVATE BROOK_GENERIC_DELL_MEDIA=1)
endif()
if(BROOK_GENERIC_DELL_GLASS)
    target_compile_definitions(kernel PRIVATE BROOK_GENERIC_DELL_GLASS=1)
endif()
# The Broadwell offscreen renderer's user surface (desktop-layer capture,
# renderer caps, GPU output buffers, present handoff): the guarded gen-4xx
# kernels and, with CPU-copy present, the generic Dell Glass build.
if(BROOK_SSD_AUTO_RECOVERY OR BROOK_GENERIC_DELL_GLASS)
    target_compile_definitions(kernel PRIVATE BROOK_BDW_OFFSCREEN_RENDERER=1)
endif()
if(BROOK_BDW_COHERENT_RENDER)
    if(NOT BROOK_SSD_GUARDED_DESKTOP_RESET AND NOT BROOK_GENERIC_DELL_MEDIA)
        message(FATAL_ERROR "Broadwell coherent render requires guarded recovery or the generic Dell media path")
    endif()
    target_compile_definitions(kernel PRIVATE BROOK_BDW_COHERENT_RENDER=1)
endif()
if(BROOK_BDW_RPS_TRIAL)
    if(NOT BROOK_SSD_GUARDED_DESKTOP_RESET OR NOT BROOK_GPU_SUBMISSION_TIMING)
        message(FATAL_ERROR "Broadwell RPS trial requires guarded recovery and submission timing")
    endif()
    target_compile_definitions(kernel PRIVATE BROOK_BDW_RPS_TRIAL=1)
endif()
if(BROOK_BDW_PERSISTENT_SCANOUT_MAP)
    if(NOT BROOK_SSD_GUARDED_DESKTOP_RESET)
        message(FATAL_ERROR "Broadwell persistent scanout map requires guarded desktop recovery")
    endif()
    target_compile_definitions(kernel PRIVATE BROOK_BDW_PERSISTENT_SCANOUT_MAP=1)
endif()
if(BROOK_BDW_SCANOUT_FLIP)
    if(NOT BROOK_SSD_GUARDED_DESKTOP_RESET)
        message(FATAL_ERROR "Broadwell page flip requires guarded desktop recovery")
    endif()
    target_compile_definitions(kernel PRIVATE BROOK_BDW_SCANOUT_FLIP=1)
endif()
if(BROOK_BDW_ZERO_COPY_SCANOUT)
    if(NOT BROOK_BDW_SCANOUT_FLIP)
        message(FATAL_ERROR "Zero-copy scanout requires BROOK_BDW_SCANOUT_FLIP (shared probe, display mapping and GOP restore)")
    endif()
    target_compile_definitions(kernel PRIVATE BROOK_BDW_ZERO_COPY_SCANOUT=1)
endif()
if(BROOK_BDW_VIDEO_ENGINE)
    if(NOT BROOK_SSD_AUTO_RECOVERY)
        message(FATAL_ERROR "Broadwell video engine bring-up requires guarded auto recovery (BROOK_SSD_AUTO_RECOVERY)")
    endif()
    target_compile_definitions(kernel PRIVATE BROOK_BDW_VIDEO_ENGINE=1)
endif()
if(BROOK_BDW_CACHE_PROBE)
    if(NOT BROOK_SSD_GUARDED_DESKTOP_RESET)
        message(FATAL_ERROR "Broadwell cache probe requires guarded desktop recovery")
    endif()
    target_compile_definitions(kernel PRIVATE BROOK_BDW_CACHE_PROBE=1)
endif()
if(BROOK_GPU_SUBMISSION_TIMING)
    target_compile_definitions(kernel PRIVATE BROOK_GPU_SUBMISSION_TIMING=1)
endif()
if(BROOK_HIGHRES_TRANSIENT)
    target_compile_definitions(kernel PRIVATE BROOK_HIGHRES_TRANSIENT=1)
endif()
if(BROOK_EFI_SHUTDOWN_TEST)
    target_compile_definitions(kernel PRIVATE BROOK_EFI_SHUTDOWN_TEST=1)
endif()
if(BROOK_SSD_GUARDED_DESKTOP)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_GUARDED_DESKTOP=1)
endif()
if(BROOK_VM_PERSISTENT_AHCI)
    target_compile_definitions(kernel PRIVATE BROOK_VM_PERSISTENT_AHCI=1)
endif()
if(BROOK_SSD_GUARDED_DESKTOP_RESET_TEST)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_GUARDED_DESKTOP_RESET_TEST=1)
endif()
if(BROOK_SSD_GUARDED_DESKTOP_RESET)
    target_compile_definitions(kernel PRIVATE BROOK_SSD_GUARDED_DESKTOP_RESET=1)
endif()
# Embedded FAT16 test image (~360 KB .rodata), mounted as / only when the
# loader supplies no initrd. Every current boot path supplies one, so it is
# off by default.
option(BROOK_EMBEDDED_FAT_IMAGE "Embed the FAT16 test image used as / when no initrd is supplied" OFF)
if(BROOK_EMBEDDED_FAT_IMAGE)
    target_sources(kernel PRIVATE "${FAT_IMAGE_CPP}")
    target_compile_definitions(kernel PRIVATE BROOK_EMBEDDED_FAT_IMAGE=1)
endif()
# NVIDIA desktop display support (RTX desktop images): nv-aux, nv-disp step 3 /
# head 1 / resident driver, dp-idle and link watch, the pre-reset GPU reset.
# Off by default so other kernels (the Dell pair) carry none of it.
option(BROOK_NV_DISPLAY "Build the NVIDIA desktop display code (RTX desktop images)" OFF)
if(BROOK_NV_DP_COLD_START)
    message(FATAL_ERROR "Remove -DBROOK_NV_DP_COLD_START=ON. Use scripts/build_rtx_smoke_files.py "
        "--session desktop --nv-display --nv-gsp --nv-dp-cold-start to opt in via the signed initrd.")
endif()
if(BROOK_RTX_PAIRING_RUNTIME AND NOT BROOK_NV_DISPLAY)
    message(FATAL_ERROR "RTX local pairing requires the protected NVIDIA presentation path")
endif()
if(BROOK_NV_DISPLAY)
    target_sources(kernel PRIVATE src/nv_disp_live.cpp)
    target_compile_definitions(kernel PRIVATE BROOK_NV_DISPLAY=1)
endif()
# NVIDIA GSP-RM (RTX 2080 / TU104, firmware 570.144): the M0 parsers, WPR2
# layout, radix3, cmdq/msgq, CPU sequencer and boot sequence (src/nv_gsp), and
# the M1 bridge verbs (`nv-gsp status|p3|fini|trace`, nv_gsp_live.cpp). Nothing
# runs at boot; the verbs need /etc/nv-gsp in the initrd.
option(BROOK_NV_GSP "Build the NVIDIA GSP-RM bring-up (bridge verbs only, gated by /etc/nv-gsp)" OFF)
if(BROOK_NV_GSP)
    target_sources(kernel PRIVATE src/nv_gsp/nv_gsp_m0.cpp src/nv_gsp_live.cpp)
    target_compile_definitions(kernel PRIVATE BROOK_NV_GSP=1)
endif()
set(BROOK_PANIC_INGEST_URL "" CACHE STRING "Panic scanner URL shown as a QR code on panic screens (empty: built-in default)")
if(BROOK_PANIC_INGEST_URL)
    target_compile_definitions(kernel PRIVATE "PANIC_INGEST_URL=\"${BROOK_PANIC_INGEST_URL}\"")
endif()
if(BROOK_MAPPING_TEST_HOOKS)
    target_sources(kernel PRIVATE src/memory/mapping_fault_test.cpp)
    target_compile_definitions(kernel PRIVATE BROOK_MAPPING_TEST_HOOKS=1)
endif()
if(BROOK_IA32_ENTRY)
    target_compile_definitions(kernel PRIVATE BROOK_IA32_ENTRY=1)
endif()
if(BROOK_RUST_PANIC_TEST_HOOK)
    target_compile_definitions(kernel PRIVATE BROOK_RUST_PANIC_TEST_HOOK=1)
endif()
if(BROOK_REGISTER_TEST_HOOKS)
    target_sources(kernel PRIVATE src/register_test.cpp src/register_test.S)
    target_compile_definitions(kernel PRIVATE BROOK_REGISTER_TEST_HOOKS=1)
endif()

if(BROOK_SCHED_START_TEST_HOOKS)
    target_compile_definitions(kernel PRIVATE BROOK_SCHED_START_TEST_HOOKS=1)
endif()

target_compile_definitions(kernel PRIVATE BROOK_SMP_BOOT_TEST_STAGE=${BROOK_SMP_BOOT_TEST_STAGE})

# Interrupt handler files and panic must NOT use SSE/FPU registers.
# -mgeneral-regs-only overrides the global -msse2/-mfpmath=sse for these files.
# Combined with __attribute__((interrupt)) this guarantees no XMM state is
# touched in ISRs, so no FXSAVE/FXRSTOR is needed in the interrupt path.
# panic.cpp is included because KernelPanic may be called from interrupt context.
set_source_files_properties(
    src/idt.cpp
    src/ia32_tls.cpp
    src/gpu_completion.cpp
    src/kvmclock.cpp
    src/vmware_clock.cpp
    src/tsc_clock.cpp
    src/apic.cpp
    src/stall_watch.cpp
    src/sched_watchdog.cpp
    src/fault_guard.cpp
    src/stall_record.cpp
    src/last_gasp.cpp
    src/hard_lockup.cpp
    src/lock_watch.cpp
    "${BROOK_ROOT}/src/shared/src_km/serial.cpp"
    src/tlb_test.cpp
    src/scheduler.cpp
    "${BROOK_ROOT}/src/modules/sched_rr.cpp"
    src/compositor.cpp
    src/keyboard.cpp
    src/cursor_timing.cpp
    src/mouse.cpp
    src/panic.cpp
    src/panic_test_reset.cpp
    src/panic_screen.cpp
    src/panic_qr.cpp
    src/exception_info.cpp
    src/profiler.cpp
    src/flight_recorder.cpp
    src/flight_recorder_runtime.cpp
    src/smp.cpp
    src/ksym_addrs.cpp
    # BdwScanoutPanicRestore runs on every panic and exception path.
    src/intel_bdw_scanout_target.cpp
    PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only;-mno-sse;-mno-sse2;-mfpmath="
)

# FatFS is third-party C code — suppress extra warnings that would fail -Werror.
set_source_files_properties(
    "${FATFS_BUILD_DIR}/ff.c"
    "${FATFS_BUILD_DIR}/ffsystem.c"
    "${FATFS_BUILD_DIR}/ffunicode.c"
    PROPERTIES COMPILE_OPTIONS
        "-Wno-unused-parameter;-Wno-unused-function;-Wno-sign-compare;-Wno-implicit-fallthrough;-Wno-unused-variable"
)

# qrcodegen is called from panic context — needs -mgeneral-regs-only AND warning suppression.
set_source_files_properties(
    "${BROOK_ROOT}/src/third_party/qrcodegen/qrcodegen.c"
    PROPERTIES COMPILE_OPTIONS
        "-mgeneral-regs-only;-mno-sse;-mno-sse2;-mfpmath=;-Wno-unused-parameter;-Wno-unused-function;-Wno-sign-compare;-Wno-implicit-fallthrough;-Wno-unused-variable"
)

# LZ4 — freestanding mode, no heap, panic-safe (no SSE).
# Explicit builtin keeps constant 2/4/8-byte copies inline under -fno-builtin;
# variable-size lowering may still call the existing kernel memcpy runtime.
set_source_files_properties(
    "${BROOK_ROOT}/src/third_party/lz4/lz4.c"
    PROPERTIES
        COMPILE_OPTIONS "-mgeneral-regs-only;-mno-sse;-mno-sse2;-mfpmath=;-include;${BROOK_ROOT}/src/third_party/lz4/lz4_freestanding.h;-Wno-unused-parameter;-Wno-unused-function;-Wno-sign-compare;-Wno-implicit-fallthrough;-Wno-unused-variable"
        COMPILE_DEFINITIONS "LZ4_FREESTANDING=1;LZ4_memcpy=__builtin_memcpy;LZ4_memset=memset;LZ4_memmove=memmove"
)

# Generated symbol table: suppress unused-const-variable (the extern refs are
# in ksym_addrs.cpp, so clang can't see them from this TU).
set_source_files_properties(
    "${KSYM_TABLE_CPP}"
    PROPERTIES COMPILE_OPTIONS "-Wno-unused-const-variable"
)

set_target_properties(kernel PROPERTIES
    OUTPUT_NAME "BROOK"
    SUFFIX      ".elf"
)

target_link_options(kernel PRIVATE
    -T "${CMAKE_CURRENT_SOURCE_DIR}/linker.ld"
    -nostdlib
    -static
    -z max-page-size=0x1000
)
# Section garbage collection: drops functions and data nothing references.
# linker.ld KEEPs the sections reached only through start/stop symbols
# (.ksymtab: module imports; .syscall_table). Modules resolve kernel symbols
# only through .ksymtab. Add --print-gc-sections to list what is dropped.
option(BROOK_KERNEL_GC_SECTIONS "Link the kernel with -ffunction-sections -fdata-sections --gc-sections" ON)
if(BROOK_KERNEL_GC_SECTIONS)
    target_compile_options(kernel PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(kernel PRIVATE --gc-sections)
endif()

# Dell guarded pairs must fit the installed loader's 8 MiB ELF limit.
# Keep the usual performance optimization level for other builds.
option(BROOK_KERNEL_OPTIMIZE_SIZE "Optimize the Release kernel for file size" OFF)
if(BROOK_KERNEL_OPTIMIZE_SIZE)
    target_compile_options(kernel PRIVATE "$<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:C,CXX>>:-Os>")
endif()

# Rust: brook_kernel as a static library. CMake puts <LINK_LIBRARIES> after the
# objects (kernel toolchain), so only archive members the C++ references are
# pulled in, and --gc-sections drops the rest.
include("${BROOK_ROOT}/cmake/BrookRust.cmake")
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(BROOK_KERNEL_RUST_PROFILE "kernel-dev")
else()
    set(BROOK_KERNEL_RUST_PROFILE "kernel-release")
endif()
set(BROOK_KERNEL_RUST_ENVIRONMENT "")
if(BROOK_KERNEL_OPTIMIZE_SIZE)
    list(APPEND BROOK_KERNEL_RUST_ENVIRONMENT "CARGO_PROFILE_KERNEL_RELEASE_OPT_LEVEL=s")
endif()
# The test hook's export exists only with the crate feature, so default
# kernels cannot contain it (the objects audit also rejects brook_rust_test_*
# exports unless a test hook is on).
set(BROOK_KERNEL_RUST_FEATURES "")
if(BROOK_RUST_PANIC_TEST_HOOK)
    list(APPEND BROOK_KERNEL_RUST_FEATURES "test-panic-hook")
endif()
brook_rust_staticlib(brook_rust_kernel
    CRATE brook_kernel
    FEATURES ${BROOK_KERNEL_RUST_FEATURES}
    TRIPLE x86_64-unknown-none
    PROFILE "${BROOK_KERNEL_RUST_PROFILE}"
    ENVIRONMENT ${BROOK_KERNEL_RUST_ENVIRONMENT})
target_link_libraries(kernel PRIVATE brook_rust_kernel)
get_target_property(BROOK_KERNEL_RUST_ARCHIVE brook_rust_kernel IMPORTED_LOCATION)
# The link map tells the objects audit which input object provides each
# symbol in BROOK.elf (Rust-origin code, mem* providers).
set(BROOK_KERNEL_LINK_MAP "${CMAKE_CURRENT_BINARY_DIR}/BROOK.map")
target_link_options(kernel PRIVATE "-Map=${BROOK_KERNEL_LINK_MAP}")
# brook_rust_test_* exports are allowed only in kernels built with a test hook.
set(BROOK_KERNEL_RUST_AUDIT_TEST_HOOKS "")
foreach(test_hook BROOK_MAPPING_TEST_HOOKS BROOK_REGISTER_TEST_HOOKS BROOK_SCHED_START_TEST_HOOKS
                  BROOK_AHCI_WRITE_TEST_HOOKS BROOK_USB_SEAL_TEST_HOOKS BROOK_RUST_PANIC_TEST_HOOK)
    if(${test_hook})
        set(BROOK_KERNEL_RUST_AUDIT_TEST_HOOKS "--test-hooks")
    endif()
endforeach()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE BOOL "" FORCE)

# Size guard: one kernel must fit the smallest hardware slot. The generic Dell
# loader caps the ELF at 16 MiB (BROOK_UPDATE_KERNEL_MAX); 15 MiB keeps 1 MiB of
# headroom. Release builds only (debug kernels are QEMU-only). 0 disables it.
set(BROOK_KERNEL_SIZE_LIMIT "15728640" CACHE STRING "Fail Release kernel links above this many bytes (0: no limit)")
if(NOT BROOK_KERNEL_SIZE_LIMIT MATCHES "^[0-9]+$")
    message(FATAL_ERROR "BROOK_KERNEL_SIZE_LIMIT must be a byte count")
endif()

# ---------------------------------------------------------------------------
# POST_BUILD: generate kernel symbol address table from the linked ELF.
# The generated .cpp replaces the stub so the NEXT build links the real table.
# Two builds are required for a complete symbol table.
# ---------------------------------------------------------------------------
set(KERNEL_CAPABILITIES_SCRIPT "${BROOK_ROOT}/scripts/kernel_capabilities.py")
set(KERNEL_CAPABILITIES_JSON "${CMAKE_CURRENT_BINARY_DIR}/kernel-capabilities.json")
set(KERNEL_INIT_ARRAY_SCRIPT "${BROOK_ROOT}/scripts/check_kernel_init_array.py")
set(KERNEL_SEGMENTS_SCRIPT "${BROOK_ROOT}/scripts/check_kernel_segments.py")
set(KERNEL_RUST_OBJECTS_SCRIPT "${BROOK_ROOT}/scripts/check_rust_objects.py")
set_property(TARGET kernel APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/linker.ld" "${KERNEL_CAPABILITIES_SCRIPT}" "${KERNEL_INIT_ARRAY_SCRIPT}"
    "${KERNEL_SEGMENTS_SCRIPT}" "${KERNEL_RUST_OBJECTS_SCRIPT}")
add_custom_command(TARGET kernel POST_BUILD
    BYPRODUCTS "${KERNEL_CAPABILITIES_JSON}"
    # The kernel never runs .init_array: dynamically initialized globals
    # would stay zero (see kernel_constinit.h). Fail the link instead.
    COMMAND ${BROOK_PYTHON3} "${KERNEL_INIT_ARRAY_SCRIPT}" "$<TARGET_FILE:kernel>"
    # The GOT Rust brings stays read-only; no orphan or unwind sections slip in.
    COMMAND ${BROOK_PYTHON3} "${KERNEL_SEGMENTS_SCRIPT}" "$<TARGET_FILE:kernel>"
    # Rust objects and their share of the kernel: see docs/brook/rust-objects-audit.md.
    COMMAND ${BROOK_PYTHON3} "${KERNEL_RUST_OBJECTS_SCRIPT}"
            --archive "${BROOK_KERNEL_RUST_ARCHIVE}"
            --kernel "$<TARGET_FILE:kernel>" --map "${BROOK_KERNEL_LINK_MAP}"
            ${BROOK_KERNEL_RUST_AUDIT_TEST_HOOKS}
    COMMAND ${BROOK_PYTHON3} "${KERNEL_CAPABILITIES_SCRIPT}"
            "$<TARGET_FILE:kernel>" --output "${KERNEL_CAPABILITIES_JSON}"
    COMMAND ${BROOK_PYTHON3} "${BROOK_ROOT}/scripts/gen_ksym_table.py"
            "$<TARGET_FILE:kernel>" "${KSYM_TABLE_CPP}.tmp"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${KSYM_TABLE_CPP}.tmp" "${KSYM_TABLE_CPP}"
    COMMAND ${CMAKE_COMMAND} -E rm "${KSYM_TABLE_CPP}.tmp"
    COMMAND ${CMAKE_COMMAND} -DKERNEL_ELF=$<TARGET_FILE:kernel>
            -DLIMIT=$<IF:$<CONFIG:Release>,${BROOK_KERNEL_SIZE_LIMIT},0>
            -DRUST_ARCHIVE=${BROOK_KERNEL_RUST_ARCHIVE}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/kernel_size.cmake"
    COMMENT "Generating kernel symbol address table (rebuild to link it in)"
    VERBATIM
)

# ---------------------------------------------------------------------------
# Driver module build system
# ---------------------------------------------------------------------------
# Modules are relocatable ELF64 objects (ET_REL) that the kernel loads at
# runtime via ModuleLoad().  They are compiled with the same freestanding
# kernel flags but linked with -r (partial link) instead of producing an
# executable.
#
# Usage:
#   add_driver_module(virtio_blk
#       src/virtio_blk_mod.cpp
#       src/pci.cpp
#   )
#
# Output: build/drivers/<name>.mod
# The run-qemu.sh script copies *.mod into build/esp/drivers/ so they
# appear at /boot/drivers/ in the QEMU virtual FAT filesystem.

set(DRIVER_MODULE_FLAGS
    "--target=x86_64-elf"
    "-ffreestanding"
    "-fno-stack-protector"
    "-mno-red-zone"
    "-fno-asynchronous-unwind-tables"
    "-mcmodel=kernel"
    "-fno-exceptions"
    "-fno-rtti"
    "-g"
    "-Wall" "-Wextra" "-Werror"
    "-Wshadow"
    "-Wno-unused-parameter"
    "-Wno-unused-command-line-argument"
    "-msse2" "-mfpmath=sse"
)

set(DRIVER_MODULE_INCLUDE_DIRS
    ${SHARED_INCLUDE_DIRS}
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/memory"
    "${BROOK_ROOT}/src/third_party/fatfs/source"
)

# Output directory for .mod files.
set(DRIVER_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/drivers")
file(MAKE_DIRECTORY "${DRIVER_OUTPUT_DIR}")

function(add_driver_module mod_name)
    # Parse optional EXTRA_FLAGS argument.
    cmake_parse_arguments(MOD "" "" "EXTRA_FLAGS" ${ARGN})
    set(MOD_SOURCES ${MOD_UNPARSED_ARGUMENTS})
    set(MOD_OBJ  "${DRIVER_OUTPUT_DIR}/${mod_name}.mod")

    # Build -I flags from the list.
    set(INCLUDE_FLAGS)
    foreach(inc IN LISTS DRIVER_MODULE_INCLUDE_DIRS)
        list(APPEND INCLUDE_FLAGS "-I${inc}")
    endforeach()

    # Compile each source to an object, then partial-link with -r.
    # C files use CMAKE_C_COMPILER and skip C++-only flags.
    set(OBJ_FILES)
    foreach(src IN LISTS MOD_SOURCES)
        get_filename_component(src_name "${src}" NAME_WE)
        get_filename_component(src_ext  "${src}" EXT)
        set(obj "${DRIVER_OUTPUT_DIR}/${mod_name}_${src_name}.o")
        set(depfile "${obj}.d")

        if("${src_ext}" STREQUAL ".c")
            set(_compiler "${CMAKE_C_COMPILER}")
            # C files: use gnu11 (not c11) so GNU extensions like asm() work
            set(_lang_flags "-std=gnu11")
        else()
            set(_compiler "${CMAKE_CXX_COMPILER}")
            set(_lang_flags "")
        endif()

        add_custom_command(
            OUTPUT  "${obj}"
            COMMAND "${_compiler}"
                    ${DRIVER_MODULE_FLAGS}
                    ${_lang_flags}
                    ${MOD_EXTRA_FLAGS}
                    ${INCLUDE_FLAGS}
                    -MMD -MF "${depfile}" -MT "${obj}"
                    -c "${src}" -o "${obj}"
            # Custom compiler commands need explicit depfile integration;
            # otherwise edits to included kernel/driver headers are ignored.
            DEPFILE "${depfile}"
            DEPENDS "${src}" "${BROOK_ROOT}/src/kernel/src/module_abi.h"
            COMMENT "Compiling module source ${src}"
            VERBATIM
        )
        list(APPEND OBJ_FILES "${obj}")
    endforeach()

    # Partial link → relocatable ELF (.mod).
    # Use ld.lld directly — clang driver with --target=x86_64-elf fails
    # if it can't find a GCC cross-toolchain for driver detection.
    find_program(LLD_LINKER ld.lld REQUIRED)
    add_custom_command(
        OUTPUT  "${MOD_OBJ}"
        COMMAND "${LLD_LINKER}"
                "-r"
                ${OBJ_FILES}
                -o "${MOD_OBJ}"
        DEPENDS ${OBJ_FILES}
        COMMENT "Linking driver module ${mod_name}.mod"
        VERBATIM
    )

    add_custom_target("module_${mod_name}" ALL DEPENDS "${MOD_OBJ}")
    # Track module targets so the symbol checker can depend on them (it needs
    # the compiled .mod binaries to exist before it inspects them).
    set_property(GLOBAL APPEND PROPERTY BROOK_MODULE_TARGETS "module_${mod_name}")
endfunction()

# Add driver module subdirectory (will be populated when drivers are extracted).
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/drivers/CMakeLists.txt")
    add_subdirectory(drivers)
endif()

# ---------------------------------------------------------------------------
# Build-time check: every undefined symbol referenced by a compiled module
# must resolve against the kernel's .ksymtab exports, or the module fails to
# load at boot. This inspects the .mod binaries directly (see the script for
# why a source-level scan is insufficient — cf. BRO-154).
# ---------------------------------------------------------------------------
get_property(BROOK_MODULE_TARGETS GLOBAL PROPERTY BROOK_MODULE_TARGETS)
add_custom_target(check_module_symbols ALL
    COMMAND bash "${BROOK_ROOT}/scripts/check-module-symbols.sh" "${DRIVER_OUTPUT_DIR}"
    WORKING_DIRECTORY "${BROOK_ROOT}"
    COMMENT "Checking module import/export symbol consistency"
    VERBATIM
)
if(BROOK_MODULE_TARGETS)
    add_dependencies(check_module_symbols ${BROOK_MODULE_TARGETS})
endif()

# Volume-change feedback clip, embedded with .incbin (see assets/README.md).
set_source_files_properties(src/volume_pop.cpp PROPERTIES
    COMPILE_DEFINITIONS "BROOK_VOLUME_POP_PATH=\"${BROOK_VOLUME_POP_ASSET}\""
    OBJECT_DEPENDS "${BROOK_VOLUME_POP_ASSET}")
