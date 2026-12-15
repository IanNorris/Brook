#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(dirname "$SCRIPT_DIR")"

# Parse arguments
BUILD_TYPE="debug"
DEBUG_FLAGS=""
INT_DEBUG=0
SCRIPT_NAME=""
HEADLESS=0
VNC_DISPLAY=""
VDE_SOCK=""
NIC_MAC=""
INSTANCE=""
INSTANCE_EXPLICIT=0
NO_AUDIO=0
VM_BRIDGE="${BROOK_VM_BRIDGE:-0}"
REAL_ESP=0
EXTRA_ARGS=()
for arg in "$@"; do
    case "$arg" in
        --release)
            BUILD_TYPE="release"
            ;;
        --debug)
            DEBUG_FLAGS="-s"
            ;;
        --headless)
            HEADLESS=1
            ;;
        --real-esp)
            REAL_ESP=1
            ;;
        --vnc)
            VNC_DISPLAY="__NEXT_VNC__"
            ;;
        --vde=*)
            VDE_SOCK="${arg#--vde=}"
            ;;
        --mac=*)
            NIC_MAC="${arg#--mac=}"
            ;;
        --instance=*)
            INSTANCE="${arg#--instance=}"
            INSTANCE_EXPLICIT=1
            ;;
        --no-audio)
            NO_AUDIO=1
            ;;
        --bridge)
            VM_BRIDGE=1
            ;;
        --int-debug)
            INT_DEBUG=1
            ;;
        --script=*)
            SCRIPT_NAME="${arg#--script=}"
            ;;
        --script)
            SCRIPT_NAME="__NEXT__"
            ;;
        *)
            if [ "$SCRIPT_NAME" = "__NEXT__" ]; then
                SCRIPT_NAME="$arg"
            elif [ "$VNC_DISPLAY" = "__NEXT_VNC__" ]; then
                VNC_DISPLAY="$arg"
            else
                EXTRA_ARGS+=("$arg")
            fi
            ;;
    esac
done

# Instance-derived TCP forwarding is 11237 + instance * 100. Check before
# copying boot artifacts, and bound the decimal input before shell arithmetic.
if (( INSTANCE_EXPLICIT )); then
    if ! [[ "$INSTANCE" =~ ^(0|[1-9][0-9]{0,2})$ ]] || (( INSTANCE > 542 )); then
        echo "Invalid VM instance '$INSTANCE': use a decimal integer from 0 to 542 (host port must fit 65535)." >&2
        exit 2
    fi
fi

case "${BROOK_NET_RESTRICT-0}" in
    0|1) ;;
    *) echo "BROOK_NET_RESTRICT must be 0 or 1" >&2; exit 2 ;;
esac
if [ "${BROOK_NET_RESTRICT-0}" = 1 ] && [ -n "$VDE_SOCK" ]; then
    echo "BROOK_NET_RESTRICT requires QEMU user networking, not VDE" >&2
    exit 2
fi

if [ "${VM_BRIDGE}" = "1" ]; then
    BROOK_AUDIODEV="${BROOK_AUDIODEV:-none}"
fi

# Override for an extracted guest build or another isolated artifact directory.
BUILD_DIR="${BROOK_BUILD_DIR:-${ROOT_DIR}/build/${BUILD_TYPE}}"
ESP_DIR="${BUILD_DIR}/esp/EFI/BOOT"
BOOTLOADER="${BUILD_DIR}/bootloader/BOOTX64.efi"

if [ ! -f "${BOOTLOADER}" ]; then
    echo "Bootloader not found at ${BOOTLOADER}"
    echo "Run: scripts/build.sh $(echo "${BUILD_TYPE}" | sed 's/./\U&/') first."
    exit 1
fi

# Set up EFI System Partition layout
mkdir -p "${ESP_DIR}"
cp "${BOOTLOADER}" "${ESP_DIR}/BOOTX64.EFI"

KERNEL_ELF="${BUILD_DIR}/kernel/BROOK.elf"
KERNEL_ESP_DIR="${BUILD_DIR}/esp/KERNEL"

if [ ! -f "${KERNEL_ELF}" ]; then
    echo "Warning: kernel not found at ${KERNEL_ELF}, running without kernel"
else
    mkdir -p "${KERNEL_ESP_DIR}"
    cp "${KERNEL_ELF}" "${KERNEL_ESP_DIR}/BROOK.ELF"
fi

# Build initrd image (contains BROOK.CFG + early driver modules)
"${SCRIPT_DIR}/make_initrd.sh" "--${BUILD_TYPE}"

# Archive debug symbols for crash decoder (idempotent — skips if already done)
"${SCRIPT_DIR}/archive_symbols.sh" --build-dir "${BUILD_DIR}" 2>&1 | sed 's/^/  /'

# Write default BROOK.CFG if not already present
BROOK_CFG="${BUILD_DIR}/esp/BROOK.CFG"
if [ ! -f "${BROOK_CFG}" ]; then
    cat > "${BROOK_CFG}" <<'EOF'
# Brook OS boot configuration
TARGET=KERNEL\BROOK.ELF
DEBUG_TEXT=0
LOG_MEMORY=0
LOG_INTERRUPTS=0
EOF
fi

# Find OVMF firmware - check env vars first (set by shell.nix), then common paths
OVMF_CODE="${OVMF_CODE:-}"
OVMF_VARS="${OVMF_VARS:-}"

if [ -z "${OVMF_CODE}" ]; then
    OVMF_SEARCH_PATHS=(
        # NixOS system profile (if OVMF added to environment.systemPackages)
        "/run/current-system/sw/share/OVMF"
        "/nix/var/nix/profiles/default/share/OVMF"
        # Debian/Ubuntu
        "/usr/share/OVMF"
        "/usr/share/ovmf"
        # Arch
        "/usr/share/edk2-ovmf/x64"
        "/usr/share/edk2/ovmf"
        # Fedora
        "/usr/share/edk2/ovmf"
    )

    for dir in "${OVMF_SEARCH_PATHS[@]}"; do
        if [ -f "${dir}/OVMF_CODE.fd" ]; then
            OVMF_CODE="${dir}/OVMF_CODE.fd"
            OVMF_VARS="${dir}/OVMF_VARS.fd"
            break
        elif [ -f "${dir}/OVMF.fd" ]; then
            OVMF_CODE="${dir}/OVMF.fd"
            OVMF_VARS="${dir}/OVMF.fd"
            break
        fi
    done
fi

# NixOS fallback: ask Nix where OVMF lives in the store
if [ -z "${OVMF_CODE}" ] && command -v nix-build &>/dev/null; then
    echo "Locating OVMF via nix-build..."
    OVMF_STORE="$(nix-build '<nixpkgs>' -A OVMF.fd --no-out-link 2>/dev/null || true)"
    if [ -n "${OVMF_STORE}" ] && [ -f "${OVMF_STORE}/FV/OVMF_CODE.fd" ]; then
        OVMF_CODE="${OVMF_STORE}/FV/OVMF_CODE.fd"
        OVMF_VARS="${OVMF_STORE}/FV/OVMF_VARS.fd"
    fi
fi

if [ -z "${OVMF_CODE}" ]; then
    echo "Error: OVMF firmware not found."
    echo "Easiest fix — run from the repo's nix-shell which sets \$OVMF_CODE automatically:"
    echo "  cd $(dirname "$SCRIPT_DIR") && nix-shell && ./scripts/run-qemu.sh"
    echo ""
    echo "Or set manually: export OVMF_CODE=/path/to/OVMF_CODE.fd"
    exit 1
fi

# Copy OVMF vars to a writable location (UEFI needs writable NVRAM for boot entries etc.)
# Use /tmp so we don't need write access to the build directory just to start QEMU.
OVMF_VARS_COPY="$(mktemp /tmp/brook-OVMF_VARS-XXXXXX.fd)"
cp "${OVMF_VARS}" "${OVMF_VARS_COPY}"
trap 'rm -f "${OVMF_VARS_COPY}"' EXIT

# Build a real FAT32 ESP image if --real-esp was passed.
# Some OVMF builds (e.g. Nix OVMF) don't detect QEMU's fat:rw: virtual device
# as a bootable medium. A real FAT32 image on IDE always works.
ESP_IMG=""
if [ "${REAL_ESP}" = "1" ]; then
    ESP_IMG="$(mktemp /tmp/brook-esp-XXXXXX.img)"
    trap 'rm -f "${OVMF_VARS_COPY}" "${ESP_IMG}"' EXIT
    dd if=/dev/zero of="${ESP_IMG}" bs=1M count=64 2>/dev/null
    mkfs.vfat -F 32 "${ESP_IMG}" >/dev/null
    # Recursively copy ESP directory contents into the FAT32 image
    (cd "${BUILD_DIR}/esp" && find . -type d | while read -r d; do
        [ "$d" = "." ] && continue
        mmd -i "${ESP_IMG}" "::${d#.}" 2>/dev/null || true
    done
    find . -type f | while read -r f; do
        mcopy -i "${ESP_IMG}" "$f" "::${f#.}"
    done)
    echo "  ESP image: ${ESP_IMG} (real FAT32)"
fi

echo "Starting QEMU (${BUILD_TYPE})..."
echo "  OVMF: ${OVMF_CODE}"
echo "  ESP:  ${BUILD_DIR}/esp"

if [ -n "${DEBUG_FLAGS}" ]; then
    echo "  GDB:  listening on localhost:1234 (run scripts/gdb-kernel.sh in another terminal)"
fi

# Use persistent disk image (shared between debug/release).
# Create it automatically on first run if missing.
#
# Optional toggles:
#   BROOK_SKIP_UPDATE_DISK=1   — skip syncing files to disk
#   BROOK_USB_KBD=1            — attach USB keyboard (off by default; PS/2 is primary)
#   BROOK_USB_MOUSE=1          — attach USB mouse (off by default; virtio-tablet is primary)
#   BROOK_NET_DEVICE=usb-ecm    — use QEMU USB Ethernet instead of virtio-net
#   BROOK_NET_DEVICE=none       — no guest NIC (bridge unavailable)
DISK_IMG="${BROOK_DISK_IMG:-${ROOT_DIR}/brook_disk.img}"
if [ ! -f "${DISK_IMG}" ]; then
    echo "Creating persistent disk image..."
    "${SCRIPT_DIR}/create_disk.sh"
fi
# Always sync latest files to disk (skip if BROOK_SKIP_UPDATE_DISK=1).
if [ "${BROOK_SKIP_UPDATE_DISK:-0}" != "1" ]; then
    "${SCRIPT_DIR}/update_disk.sh" "--${BUILD_TYPE}"
fi

# Optional ext2 disk image (added as second virtio drive)
EXT2_DISK="${BROOK_EXT2_DISK:-${ROOT_DIR}/brook_ext2_disk.img}"
EXT2_DRIVE=""
if [ -f "${EXT2_DISK}" ]; then
    EXT2_DRIVE="-drive if=virtio,format=raw,file=${EXT2_DISK},file.locking=off"
    echo "  Ext2 disk: ${EXT2_DISK}"
fi

# Optional Nix store disk (third virtio drive, mounted at /nix)
NIX_DISK="${BROOK_NIX_DISK:-${ROOT_DIR}/brook_nix_disk.img}"
NIX_DRIVE=""
if [ -f "${NIX_DISK}" ]; then
    NIX_DRIVE="-drive if=virtio,format=raw,file=${NIX_DISK},file.locking=off"
    echo "  Nix disk:  ${NIX_DISK}"

    # Make sure /nix/bin/curl etc. are present.  Disks created before
    # commit 5d53fb5 don't bundle them, and `nix install` then fails with
    # "curl not found".  Probe with debugfs (read-only, no mount) and
    # auto-run update_nix_disk.sh --tools when missing.  Skipped when
    # BROOK_SKIP_UPDATE_DISK=1.
    if [ "${BROOK_SKIP_UPDATE_DISK:-0}" != "1" ] && command -v debugfs >/dev/null 2>&1; then
        if ! debugfs -R 'stat /bin/curl' "${NIX_DISK}" 2>/dev/null | grep -q 'Inode:'; then
            echo "  Nix disk missing /nix/bin/curl — refreshing bundled tools..."
            "${SCRIPT_DIR}/update_nix_disk.sh" --tools || \
                echo "  WARNING: update_nix_disk.sh failed; nix install may not work"
        fi
    fi
fi

HOME_DISK="${BROOK_HOME_DISK:-${ROOT_DIR}/brook_home_disk.img}"
# Prefer GPT disk if available (tests GPT partition scanner on virtio)
GPT_DISK="${BROOK_GPT_DISK:-${ROOT_DIR}/brook_gpt_disk.img}"
if [ -f "${GPT_DISK}" ]; then
    HOME_DISK="${GPT_DISK}"
fi
HOME_DRIVE=""
if [ -f "${HOME_DISK}" ]; then
    HOME_DRIVE="-drive if=virtio,format=raw,file=${HOME_DISK},file.locking=off"
    echo "  Home disk: ${HOME_DISK}"
fi

DATA_DISK="${BROOK_DATA_DISK:-${ROOT_DIR}/brook_data_disk.img}"
DATA_DRIVE=""
if [ -f "${DATA_DISK}" ]; then
    DATA_DRIVE="-drive if=virtio,format=raw,file=${DATA_DISK},file.locking=off"
    echo "  Data disk: ${DATA_DISK} (image)"
fi

# Media folder: mount a host directory as a virtual FAT drive (like the ESP).
# Set BROOK_MEDIA_DIR to a directory path, or use the default ./media/.
MEDIA_DIR="${BROOK_MEDIA_DIR:-${ROOT_DIR}/media}"
if [ -d "${MEDIA_DIR}" ] && [ -z "${DATA_DRIVE}" ]; then
    DATA_DRIVE="-drive if=virtio,format=raw,file=fat:rw:${MEDIA_DIR}"
    echo "  Media folder: ${MEDIA_DIR} (fat:rw)"
fi

# Pathname IPC needs a filesystem with Unix inode ownership and modes. Keep
# this separate from the optional media drive and from persistent user data.
# It lives under build/ (ignored by git), not the source tree, so a smoke run never leaves the
# worktree dirty for the merge gate.
TMP_DISK="${BROOK_TMP_DISK:-${ROOT_DIR}/build/brook_tmp_disk.img}"
TMP_DRIVE=()
if [ "${TMP_DISK}" != none ]; then
    if [ ! -f "${TMP_DISK}" ]; then
        mkdir -p "$(dirname "${TMP_DISK}")"
        python3 "${SCRIPT_DIR}/create_tmp_disk.py" --output "${TMP_DISK}"
    fi
    TMP_DRIVE=(-drive "if=virtio,format=raw,file=${TMP_DISK},file.locking=off")
    echo "  Runtime disk: ${TMP_DISK} (/tmp)"
fi

# Select boot script: --script <name> copies data/scripts/<name>.rc to INIT.RC
# on the disk image. Without --script, the existing INIT.RC is used.
if [ -n "${SCRIPT_NAME}" ]; then
    # Try exact path first, then data/scripts/<name>.rc, then data/scripts/<name>
    if [ -f "${SCRIPT_NAME}" ]; then
        SCRIPT_FILE="${SCRIPT_NAME}"
    elif [ -f "${ROOT_DIR}/data/scripts/${SCRIPT_NAME}.rc" ]; then
        SCRIPT_FILE="${ROOT_DIR}/data/scripts/${SCRIPT_NAME}.rc"
    elif [ -f "${ROOT_DIR}/data/scripts/${SCRIPT_NAME}" ]; then
        SCRIPT_FILE="${ROOT_DIR}/data/scripts/${SCRIPT_NAME}"
    else
        echo "Error: boot script '${SCRIPT_NAME}' not found."
        echo "Available scripts:"
        ls "${ROOT_DIR}/data/scripts/"*.rc 2>/dev/null | while read -r f; do
            basename "$f" .rc
        done
        exit 1
    fi
    echo "  Boot script: ${SCRIPT_FILE}"
    mcopy -o -i "${DISK_IMG}" "${SCRIPT_FILE}" "::INIT.RC"
fi

if [ "$HEADLESS" -eq 1 ]; then
    SERIAL_OPT="${SERIAL_OPT:--serial stdio}"
    BROOK_AUDIODEV="${BROOK_AUDIODEV:-none}"
    if [ -n "$VNC_DISPLAY" ] && [ "$VNC_DISPLAY" != "__NEXT_VNC__" ]; then
        DISPLAY_OPT="-vnc ${VNC_DISPLAY}"
    else
        DISPLAY_OPT="-vnc none"
    fi
else
    SERIAL_OPT="-serial stdio"
    # BROOK_DISPLAY selects the QEMU UI backend. Default sdl; set BROOK_DISPLAY=gtk
    # to get the View menu (switch between heads — e.g. virtio-vga's VGA surface
    # vs the virtio-gpu scanout). gtk needs host GTK libs + a real display.
    DISPLAY_OPT="-display ${BROOK_DISPLAY:-sdl}"
fi

# Network device selection: default is user-mode slirp with tcp host-forward.
# --vde=SOCK switches to a VDE switch peer link (for VM<->VM traffic).
NIC_MAC_ARG=""
if [ -n "${NIC_MAC}" ]; then
    NIC_MAC_ARG=",mac=${NIC_MAC}"
fi
if [ -n "${VDE_SOCK}" ]; then
    NETDEV_OPT="-netdev vde,id=net0,sock=${VDE_SOCK}"
    echo "  Net:  VDE switch at ${VDE_SOCK}"
else
    # Hostfwd base port: 11237 + instance offset (to avoid collision when running pairs)
    HOSTFWD_BASE=11237
    if [ -n "${INSTANCE}" ]; then
        HOSTFWD_BASE=$((11237 + INSTANCE * 100))
    fi
    NETDEV_OPT="-netdev user,id=net0,hostfwd=tcp:127.0.0.1:${HOSTFWD_BASE}-:1234"
    if [ "${BROOK_NET_RESTRICT-0}" = 1 ]; then
        NETDEV_OPT+=",restrict=on"
        echo "  Net:  restricted user networking with local debug forward"
    fi
fi

# Per-instance QEMU monitor socket and audio disable
MONITOR_SOCK="/tmp/qemu_monitor.sock"
if [ -n "${INSTANCE}" ]; then
    MONITOR_SOCK="/tmp/qemu_monitor_${INSTANCE}.sock"
fi

# Diagnostic comparison: QEMU's timer-paced codec adjusts DMA progress based on
# backend occupancy. Keep its normal default until both modes are validated.
# Timer-paced HDA can discard full codec buffers while advancing guest DMA.
# Callback pacing with a small host buffer preserves source progression in the
# matched native/browser controls. Keep explicit overrides for diagnostics.
HDA_USE_TIMER="${BROOK_HDA_USE_TIMER:-off}"
case "${HDA_USE_TIMER}" in
    on|off) ;;
    *) echo "BROOK_HDA_USE_TIMER must be on or off" >&2; exit 2 ;;
esac
AUDIO_BUFFER_US="${BROOK_AUDIO_BUFFER_US:-20000}"
if ! [[ "$AUDIO_BUFFER_US" =~ ^[0-9]{4,7}$ ]] || (( 10#$AUDIO_BUFFER_US < 1000 || 10#$AUDIO_BUFFER_US > 1000000 )); then
    echo "BROOK_AUDIO_BUFFER_US must be 1000..1000000 microseconds" >&2; exit 2
fi
AUDIO_BUFFER_US=$((10#$AUDIO_BUFFER_US))
# Independent diagnostic control. PipeWire also derives its requested node
# latency from this period; it is not solely an HDA callback frequency knob.
AUDIO_TIMER_US="${BROOK_AUDIO_TIMER_US:-5000}"
if ! [[ "$AUDIO_TIMER_US" =~ ^[0-9]{4,7}$ ]] || (( 10#$AUDIO_TIMER_US < 1000 || 10#$AUDIO_TIMER_US > 1000000 )); then
    echo "BROOK_AUDIO_TIMER_US must be 1000..1000000 microseconds" >&2; exit 2
fi
AUDIO_TIMER_US=$((10#$AUDIO_TIMER_US))
AUDIO_OPTS="-audiodev ${BROOK_AUDIODEV:-pipewire},id=hda0,out.buffer-length=${AUDIO_BUFFER_US},timer-period=${AUDIO_TIMER_US} \
    -device ich9-intel-hda,bus=pcie.0,addr=0x1b \
    -device hda-output,audiodev=hda0,use-timer=${HDA_USE_TIMER}"
if [ "${NO_AUDIO}" -eq 1 ]; then
    AUDIO_OPTS="-audiodev none,id=hda0"
fi

# Compositor mode: BROOK_COMPOSITE=gpu enables GPU (virgl BLIT) window
# composition in the kernel compositor. Passed via fw_cfg opt/composite; the
# compositor only uses it when the virtio-gpu 3D path is also live (otherwise it
# transparently falls back to the CPU composite path). Default: GPU when available.
FWCFG_OPTS="-fw_cfg name=opt/composite,string=${BROOK_COMPOSITE:-gpu}"
if [ -n "${BROOK_GLASS:-}" ]; then
    FWCFG_OPTS="${FWCFG_OPTS} -fw_cfg name=opt/glass,string=${BROOK_GLASS}"
fi
if [ "${BROOK_GPU_THUMB:-0}" = "1" ]; then
    FWCFG_OPTS="${FWCFG_OPTS} -fw_cfg name=opt/gputhumb,string=1"
fi
if [ "${BROOK_GPU_FULL:-0}" = "1" ]; then
    FWCFG_OPTS="${FWCFG_OPTS} -fw_cfg name=opt/gpufull,string=1"
fi
if [ -n "${BROOK_GPU_OPACITY:-}" ]; then
    FWCFG_OPTS="${FWCFG_OPTS} -fw_cfg name=opt/gpuopacity,string=${BROOK_GPU_OPACITY}"
fi
if [ -n "${BROOK_GPU_BLUR:-}" ]; then
    FWCFG_OPTS="${FWCFG_OPTS} -fw_cfg name=opt/gpublur,string=${BROOK_GPU_BLUR}"
fi
if [ -n "${BROOK_GPU_OVERLAY_OPACITY:-}" ]; then
    FWCFG_OPTS="${FWCFG_OPTS} -fw_cfg name=opt/gpuoverlayopacity,string=${BROOK_GPU_OVERLAY_OPACITY}"
fi
if [ "${BROOK_GPU_LAUNCH:-0}" = "1" ]; then
    FWCFG_OPTS="${FWCFG_OPTS} -fw_cfg name=opt/gpulaunch,string=1"
fi
if [ -n "${BROOK_GPU_MOUSE:-}" ]; then
    FWCFG_OPTS="${FWCFG_OPTS} -fw_cfg name=opt/gpumouse,string=${BROOK_GPU_MOUSE}"
fi

# GPU device selection.
#   default            : stdvga (q35) primary + virtio-gpu-pci secondary head.
#                        Boot GOP comes from stdvga; the virtio-gpu driver drives
#                        a secondary head (screendump it via the 'vgpu' id).
#   BROOK_VIRTIO_VGA=1 : single virtio-vga device as the primary display. Its VGA
#                        compat provides the boot GOP (bare virtio-gpu-pci does
#                        NOT — the bootloader needs a GOP source), and the
#                        virtio-gpu interface drives the live desktop. stdvga is
#                        dropped, so bochs_display won't load.
if [ "${BROOK_VIRTIO_VGA:-0}" = "1" ]; then
    GPU_OPTS="-vga none -device virtio-vga,id=vgpu"
else
    GPU_OPTS="-device virtio-gpu-pci,id=vgpu"
fi

# ---------------------------------------------------------------------------
# Hardware-accelerated GPU mode (BROOK_GPU=gl | venus).
#
# Switches the secondary head to virtio-gpu-gl (Virgl/Venus 3D transport) and
# the display to egl-headless backed by the host's DRM render node, so 3D
# command streams are executed on the real host GPU.  Requires a QEMU built
# with virglrenderer + OpenGL display support and a working host GL/Vulkan
# stack — neither is in the Brook dev shell's QEMU (10.x, no virgl), so we
# resolve nixpkgs#qemu_full + mesa + libglvnd on demand and point the EGL/GBM
# loader at them.  In-container the render node is the host Intel iGPU.
#
#   BROOK_GPU=gl    : Virgl (GL) + Venus capset available; blob resources on.
#   BROOK_GPU=venus : as gl, plus host-visible blob memory (memfd machine RAM)
#                     for Vulkan vkMapMemory — the Venus end-to-end target.
#
# egl-headless may not provide an HMP screendump surface. The VM bridge uses
# guest compositor readback to capture accelerated output instead.
MEM_BACKEND_OPTS=""
if [ -n "${BROOK_GPU:-}" ] && [ "${BROOK_GPU}" != "0" ]; then
    GPU_RENDERNODE="${BROOK_RENDERNODE:-/dev/dri/renderD128}"
    if [ ! -e "${GPU_RENDERNODE}" ]; then
        echo "ERROR: BROOK_GPU=${BROOK_GPU} needs a DRM render node at ${GPU_RENDERNODE} (none found)." >&2
        exit 1
    fi
    echo "  GPU:  hardware mode '${BROOK_GPU}' via ${GPU_RENDERNODE} (resolving qemu_full + mesa)..."
    # Resolve a virgl/venus-capable QEMU and the matching host GL stack.  Each
    # may be pre-provided via env (BROOK_GPU_QEMU / BROOK_GPU_MESA /
    # BROOK_GPU_GLVND) to skip the nix lookups — useful when backgrounding,
    # where a concurrent `nix build` can stall on a held eval lock.
    QEMU_FULL_PATH="${BROOK_GPU_QEMU:-$(nix build --no-link --print-out-paths nixpkgs#qemu_full 2>/dev/null | tail -1)}"
    MESA_PATH="${BROOK_GPU_MESA:-$(nix build --no-link --print-out-paths nixpkgs#mesa 2>/dev/null | tail -1)}"
    GLVND_PATH="${BROOK_GPU_GLVND:-$(nix build --no-link --print-out-paths nixpkgs#libglvnd 2>/dev/null | tail -1)}"
    VULKAN_PATH=""
    RENDERER_PATH=""
    if [ "${BROOK_GPU}" = "venus" ]; then
        RENDERER_PATH="${BROOK_GPU_RENDERER:-$(nix-build "${SCRIPT_DIR}/../tools/venus-renderer-pkg" --no-out-link 2>/dev/null | tail -1)}"
        if [ ! -r "${RENDERER_PATH}/lib/libvirglrenderer.so.1" ]; then
            echo "ERROR: Venus needs the bounded renderer; set BROOK_GPU_RENDERER to its package output." >&2
            exit 1
        fi
        # virgl_render_server loads libvulkan dynamically for Venus. QEMU's
        # normal GL closure/search path is insufficient on NixOS.
        VULKAN_PATH="${BROOK_GPU_VULKAN:-$(nix build --no-link --print-out-paths nixpkgs#vulkan-loader 2>/dev/null | tail -1)}"
        if [ ! -r "${VULKAN_PATH}/lib/libvulkan.so" ]; then
            echo "ERROR: Venus needs a Vulkan loader; set BROOK_GPU_VULKAN to its package output." >&2
            exit 1
        fi
        if [ -n "${BROOK_GPU_HOST_ICD:-}" ]; then
            if [ ! -r "${BROOK_GPU_HOST_ICD}" ]; then
                echo "ERROR: BROOK_GPU_HOST_ICD is not a readable Vulkan ICD manifest." >&2
                exit 1
            fi
            export VK_DRIVER_FILES="${BROOK_GPU_HOST_ICD}"
        fi
    fi
    if [ -z "${QEMU_FULL_PATH}" ] || [ -z "${MESA_PATH}" ] || [ -z "${GLVND_PATH}" ]; then
        echo "ERROR: failed to resolve qemu_full/mesa/libglvnd via nix." >&2
        exit 1
    fi
    QEMU_BIN="${QEMU_FULL_PATH}/bin/qemu-system-x86_64"
    # Point QEMU's bundled libgbm/EGL (libglvnd) at the full mesa backends.
    export GBM_BACKENDS_PATH="${MESA_PATH}/lib/gbm"
    export LIBGL_DRIVERS_PATH="${MESA_PATH}/lib/dri"
    export __EGL_VENDOR_LIBRARY_DIRS="${MESA_PATH}/share/glvnd/egl_vendor.d"
    export LD_LIBRARY_PATH="${GLVND_PATH}/lib:${MESA_PATH}/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
    if [ -n "${VULKAN_PATH}" ]; then
        export LD_LIBRARY_PATH="${RENDERER_PATH}/lib:${VULKAN_PATH}/lib:${LD_LIBRARY_PATH}"
    fi
    # Display backend for the accelerated path:
    #   (default)              egl-headless — renders the GL scanout OFFSCREEN on
    #                          the host GPU (no window); for CI/headless + monitor
    #                          screendump. NB: plain screendump can't read back the
    #                          GL offscreen scanout reliably.
    #   BROOK_GPU_DISPLAY=sdl  open a real SDL window with native GL present.
    #   BROOK_GPU_DISPLAY=gtk  GTK window — but this qemu_full's GTK is built
    #                          WITHOUT OpenGL ("OpenGL is not supported by display
    #                          backend 'gtk'"), so gl=on fails. Use sdl for a
    #                          windowed accelerated desktop.
    # sdl/gtk require a host display (X11/Wayland) reachable by the qemu_full
    # binary; virgl/Venus still execute the guest's GL/Vulkan on the host GPU —
    # the window just presents the resulting scanout, so you SEE the live desktop.
    case "${BROOK_GPU_DISPLAY:-headless}" in
        sdl)
            DISPLAY_OPT="-display sdl,gl=on"
            ;;
        gtk)
            DISPLAY_OPT="-display gtk,gl=on"
            ;;
        *)
            DISPLAY_OPT="-display egl-headless,rendernode=${GPU_RENDERNODE}"
            ;;
    esac
    # Use the VGA-class GL device (virtio-vga-gl) as the PRIMARY display, not a
    # secondary virtio-gpu-gl-pci behind stdvga. virtio-vga-gl provides the boot
    # GOP (VGA compat) AND the virtio-gpu 3D interface, so the existing driver
    # takeover (primary-VGA path) drives the live desktop through the host GPU —
    # exactly like BROOK_VIRTIO_VGA but GL-capable. With stdvga gone, bochs won't
    # load and the screendump captures the GPU-presented frame.
    # (Set BROOK_GPU_SECONDARY=1 to keep the old stdvga-primary + idle GL
    # secondary topology for A/B.)
    if [ "${BROOK_GPU_SECONDARY:-0}" = "1" ]; then
        if [ "${BROOK_GPU}" = "venus" ]; then
            GPU_OPTS="-device virtio-gpu-gl-pci,id=vgpu,blob=true,venus=true,hostmem=${BROOK_GPU_HOSTMEM:-4G}"
            MEM_BACKEND_OPTS="-object memory-backend-memfd,id=mem1,size=${BROOK_MEMORY:-8G},share=on"
            MACHINE_MEMBACKEND=",memory-backend=mem1"
        else
            GPU_OPTS="-device virtio-gpu-gl-pci,id=vgpu,blob=true"
        fi
    else
        if [ "${BROOK_GPU}" = "venus" ]; then
            GPU_OPTS="-vga none -device virtio-vga-gl,id=vgpu,blob=true,venus=true,hostmem=${BROOK_GPU_HOSTMEM:-4G}"
            # Host-visible blob memory needs shareable machine RAM (memfd). The
            # ,memory-backend=mem1 suffix is appended to the -machine q35 line.
            MEM_BACKEND_OPTS="-object memory-backend-memfd,id=mem1,size=${BROOK_MEMORY:-8G},share=on"
            MACHINE_MEMBACKEND=",memory-backend=mem1"
        elif [ "${BROOK_GPU_HOSTVIS:-0}" = "1" ]; then
            # BRO-188 / option B: virgl + host-visible blob memory. Adds the
            # shared-memory BAR (hostmem) + shareable memfd machine RAM so Mesa
            # can create coherent, CPU-mappable blob staging buffers (no async
            # transfer race on readback).
            GPU_OPTS="-vga none -device virtio-vga-gl,id=vgpu,blob=true,hostmem=${BROOK_GPU_HOSTMEM:-4G}"
            MEM_BACKEND_OPTS="-object memory-backend-memfd,id=mem1,size=${BROOK_MEMORY:-8G},share=on"
            MACHINE_MEMBACKEND=",memory-backend=mem1"
        else
            GPU_OPTS="-vga none -device virtio-vga-gl,id=vgpu,blob=true"
        fi
    fi
fi

KVM_FLAGS=""
if [ -e /dev/kvm ] && [ -r /dev/kvm ] && [ -w /dev/kvm ] && [ "${NO_KVM:-}" != "1" ]; then
    KVM_FLAGS="-enable-kvm -cpu host"
else
    KVM_FLAGS="-cpu qemu64"
fi

# Prevent GNOME fractional scaling from affecting QEMU's display output.
# Force native Wayland rendering at 1x scale regardless of system setting.
export GDK_SCALE=1
export GDK_DPI_SCALE=1
export QT_SCALE_FACTOR=1
export GDK_BACKEND=x11

# Interrupt/CPU-reset debug logging (--int-debug flag)
INT_DEBUG_FLAGS=""
if [ "${INT_DEBUG}" -eq 1 ]; then
    INT_DEBUG_LOG="/tmp/qemu_int_$(date +%Y%m%d_%H%M%S).log"
    INT_DEBUG_FLAGS="-d cpu_reset -D ${INT_DEBUG_LOG}"
    echo "INT DEBUG: logging CPU resets to ${INT_DEBUG_LOG}"
fi

# Create USB test disk if it doesn't exist
USB_TEST_IMG="${BROOK_USB_TEST_IMG:-${SCRIPT_DIR}/../usb_test.img}"
if [ ! -f "${USB_TEST_IMG}" ]; then
    dd if=/dev/zero of="${USB_TEST_IMG}" bs=1M count=32 status=none
    echo "Created 32MB USB test disk"
fi

# Absolute tablet remains the automation-friendly default. Native game review
# can select the built-in PS/2 relative mouse so the frontend can grab it.
POINTER_INPUT_OPTS=()
MACHINE_POINTER_OPTS=""
case "${BROOK_POINTER_DEVICE:-tablet}" in
    tablet) POINTER_INPUT_OPTS=(-device virtio-tablet-pci) ;;
    ps2) ;;
    vmmouse)
        MACHINE_POINTER_OPTS=",vmport=on"
        POINTER_INPUT_OPTS=(-fw_cfg name=opt/brook/vmmouse,string=1)
        ;;
    *) echo "BROOK_POINTER_DEVICE must be tablet, ps2 or vmmouse" >&2; exit 2 ;;
esac
USB_INPUT_OPTS=()
if [ "${BROOK_USB_KBD:-0}" = "1" ]; then
    USB_INPUT_OPTS+=(-device usb-kbd,bus=xhci.0)
fi
if [ "${BROOK_USB_MOUSE:-0}" = "1" ]; then
    USB_INPUT_OPTS+=(-device usb-mouse,bus=xhci.0)
fi
NET_DEVICE_OPTS=()
case "${BROOK_NET_DEVICE:-virtio}" in
    virtio) NET_DEVICE_OPTS=(-device "virtio-net-pci,netdev=net0${NIC_MAC_ARG}") ;;
    usb-ecm) NET_DEVICE_OPTS=(-device "usb-net,bus=xhci.0,netdev=net0${NIC_MAC_ARG}") ;;
    # No guest NIC (e.g. to check the disconnected taskbar indicator); the
    # debug bridge needs a NIC and is unavailable.
    none) NETDEV_OPT="" ;;
    *) echo "BROOK_NET_DEVICE must be virtio, usb-ecm or none" >&2; exit 2 ;;
esac

QEMU_COMMAND=("${QEMU_BIN:-qemu-system-x86_64}")
if [ "${VM_BRIDGE}" = "1" ]; then
    if [ -n "${VDE_SOCK}" ]; then
        echo "Bridge requires the local guest debug forward (VDE is not supported yet)." >&2
        exit 1
    fi
    QEMU_COMMAND=(python3 "${ROOT_DIR}/tools/vm_bridge/launch.py"
        --kernel "${KERNEL_ELF}" --disk "${DISK_IMG}" --debug-port "${HOSTFWD_BASE}"
        --provenance "${BROOK_VM_PROVENANCE:-user}" --scenario "${SCRIPT_NAME:-existing-boot-script}"
        -- "${QEMU_BIN:-qemu-system-x86_64}")
fi
# Interactive runs support guest-requested restart and poweroff. Tests needing
# the old stop-on-reboot behavior can request it explicitly.
REBOOT_ARGS=()
case "${BROOK_REBOOT_POLICY:-reset}" in
    reset) ;;
    shutdown) REBOOT_ARGS=(-no-reboot) ;;
    *) echo "BROOK_REBOOT_POLICY must be reset or shutdown" >&2; exit 2 ;;
esac
"${QEMU_COMMAND[@]}" \
    -machine q35${MACHINE_MEMBACKEND:-}${MACHINE_POINTER_OPTS} \
    ${KVM_FLAGS} \
    -smp "${BROOK_SMP:-8}" \
    -m "${BROOK_MEMORY:-8G}" \
    ${MEM_BACKEND_OPTS:-} \
    -drive if=pflash,format=raw,readonly=on,file="${OVMF_CODE}" \
    -drive if=pflash,format=raw,file="${OVMF_VARS_COPY}" \
    $(if [ -n "${ESP_IMG}" ]; then echo "-drive if=ide,format=raw,file=${ESP_IMG}"; else echo "-drive format=raw,file=fat:rw:${ESP_OVERRIDE:-${BUILD_DIR}/esp}"; fi) \
    -drive if=virtio,format=raw,file="${DISK_IMG}",file.locking=off \
    ${EXT2_DRIVE} \
    ${NIX_DRIVE} \
    ${HOME_DRIVE} \
    ${DATA_DRIVE} \
    "${TMP_DRIVE[@]}" \
    "${POINTER_INPUT_OPTS[@]}" \
    ${GPU_OPTS} \
    -device virtio-rng-pci \
    -device qemu-xhci,id=xhci \
    "${NET_DEVICE_OPTS[@]}" \
    "${USB_INPUT_OPTS[@]}" \
    -drive if=none,id=usbdisk,file="${USB_TEST_IMG}",format=raw,file.locking=off \
    -device usb-storage,bus=xhci.0,drive=usbdisk \
    ${AUDIO_OPTS} \
    ${NETDEV_OPT} \
    ${FWCFG_OPTS} \
    ${SERIAL_OPT} \
    ${DISPLAY_OPT} \
    -monitor unix:${MONITOR_SOCK},server,nowait \
    "${REBOOT_ARGS[@]}" \
    ${DEBUG_FLAGS} \
    ${INT_DEBUG_FLAGS} \
    "${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"}"

# If a profile was written to the boot disk, offer to extract it.
if mcopy -i "${DISK_IMG}" ::profile.txt /dev/null 2>/dev/null; then
    echo ""
    echo "  Profile found on boot disk. To extract and convert:"
    echo "    mcopy -i ${DISK_IMG} ::profile.txt ./profile.txt"
    echo "    python3 ${SCRIPT_DIR}/profiler_to_speedscope.py profile.txt"
fi
