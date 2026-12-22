#!/usr/bin/env python3
"""Build the generic RAM-only "desktop smoke" UEFI USB file set.

Target: a generic x86-64 UEFI PC booted once from USB (first use: the Z370 /
RTX 3080 desktop). The payload is derived from scripts/make_uefi_probe.py, not
from the Dell maintenance stick: the maintenance builder starts from the
private Dell source initrd, which carries identity-bound AHCI selectors.

What the payload binds or touches (everything else is never probed):
  * Loader: default bootloader build (no update slots, recovery menu, guard,
    boot-variable inventory). It reads its own volume; no EFI variable writes.
  * Kernel: Release kernel with BROOK_BRIDGE_V3=ON and the given operator
    public key(s); every Dell/SSD/AHCI-write/test option forced OFF. Built-in
    virtio-blk is the only built-in block driver (absent on real hardware).
    AHCI stays unbound: no /etc/ahci-* selector, no AHCI observation marker.
    There is no NVMe driver.
  * Modules: xhci, driving every xHCI controller with USB 2/3 hubs
    (USB storage read-only via /etc/usb-read-only, USB HID boot keyboard and
    mouse, CDC-ECM USB Ethernet), and i219: the onboard Intel I219-V
    (8086:15b8 only). It probes read-only at load; it attaches (rings, link,
    DHCP as a second interface) only with --i219-stage attach|reset or the
    operator's `bridge hardware nic attach|reset`. No GPU or HDA drivers.
  * /etc/hw-inventory: read-only boot inventory (CPU, memory map, ACPI table
    headers, MCFG, DMAR, PCI config space incl. ECAM extended capabilities).
  * /etc/boot-status: end-of-boot status block (every xHCI controller, its
    ports and devices incl. hubs, NICs, DHCP, bridge endpoint), re-printed on
    USB/network changes, and DHCP that keeps retrying on every NIC.
  * Root is the RAM initrd; nothing is mounted from any disk.

Writes only the new --output directory and --build-root. Run in nix-shell from
a clean checkout. Never pass a private seed: --operators takes public keys.
"""
from boot_module_requirements import validate_initrd
import argparse
import time
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import uuid
import sys
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from bridge_keyless_image import require_keyless_disk, require_keyless_image  # noqa: E402
from build_dell_image import build_provenance  # noqa: E402
from bridge_operator_policy import validate_operator_policy  # noqa: E402
from kernel_profiles import options as kernel_options  # noqa: E402

FORMAT = 'brook-rtx-smoke-v3'
FAT_LABEL = 'BROOK_RTX'
KERNEL_FLAGS = kernel_options('rtx-stick')  # scripts/kernel_profiles.py
LOADER_FLAGS = {
    'BROOK_BUILD_BOOT_INVENTORY': 'OFF', 'BROOK_BUILD_GUARDED_BOOTLOADER': 'OFF',
    'BROOK_GUARD_CHECK_DATA': 'OFF', 'BROOK_GUARD_ALTERNATE_RECOVERY': 'OFF',
    'BROOK_BUILD_RECOVERY_PROBE': 'OFF',
}
KERNEL_CONSOLE_SHORTCUT = 'BOOT/SHORTCUTS/KCONSOLE.RC'
DRIVERS = ('xhci', 'i219', 'sched_eevdf')
I219_STAGES = {'probe': (), 'attach': ('i219-attach',), 'reset': ('i219-reset',)}
MARKERS = ('usb-read-only', 'audio-muted', 'hw-inventory', 'boot-status', 'boot-stick-update',
           'sched-policy-eevdf')
# Exact /etc contents allowed in the initrd (lower-case FAT names).
ETC_ALLOWED = {*MARKERS, 'i219-attach', 'i219-reset', 'i219-poll', 'hardware-payload-id', 'resolv.conf', 'machine-id', 'ssl',
               'keyboard-layout', 'timezone', 'brook-tz-offsets', 'localtime',
               'bridge-v3-operators', 'rtx-update-signer', 'restart-prompt-seconds', 'session-lock', 'session-lock.argon2',
               # --session desktop only
               'live-store', 'usb-system', 'usb-system-no-fsck', 'usb-system-force-fsck', 'ext2-writeback-mib', 'ext2-stream-io', 'usb-profile-plan.pub', 'usb-system-trim', 'usb-bot-legacy', 'usb-bot-pipeline', 'usb-uas', 'usb-uas-fixture', 'volume-encryption', 'brkvol-trim', 'volatile-desktop', 'hardware-bulk', 'usb-audio-mixer', 'brook-notifications', 'nv-display', 'nv-dp-link-watch', 'nv-dp-reconnect', 'nv-dp-cold-start', 'nv-glass-extra-scanout-trial', 'chromium-alsa-device', 'steam-vk-icd',
               'nv-glass-direct-scanout-trial',
               # --nv-gsp (GSP-RM M1 bridge verbs) and its firmware record
               'nv-gsp', 'nv-gsp-firmware', 'nv-gsp-no-autostart', 'nv-drm', 'nv-drm-bar1-vram', 'nv-gsp-registry', 'nv-gsp-no-scrubber', 'usb-system-no-mount', 'nv-gsp-swgen0-ack', 'nv-gsp-primary', 'nv-gsp-no-ce-present', 'nv-gsp-headless-p4', 'nv-gsp-no-bar1-identity', 'nv-drm-vas-invalidate',
               # waylandd renderD130 dmabuf import (work/nv-dmabuf)
               'waylandd-nv-dmabuf', 'waylandd-shm-damage',
               'nv-drm-bar1-aperture', 'nv-drm-bar1-pool', 'nv-drm-gart-l2cache',
               'nv-drm-pages-4k', 'nv-drm-pages-64k', 'nv-drm-pages-2m', 'nv-drm-compression',
               # opt-in Xwayland input tracing (waylandd key delivery, brook-xwm X routing)
               'xwayland-input-trace',
               'waylandd-nv-no-layer', 'waylandd-nv-glass-source', 'waylandd-nv-vram-source', 'waylandd-nv-modifiers', 'nv-drm-tiled-bo', 'nv-glass', 'nv-glass-priority', 'lock-watch',
               # opt-in nv-drm per-channel EXEC timing and occupancy (`nv-gsp gpu stats`)
               'nv-drm-gpu-stats', 'nv-drm-completion-irq',
               # automatic PERF_BOOST hold (`nv-gsp perf hold`, on by default in display mode): optional
               # configuration (first line display|busy, optional cap minutes, 0 = unlimited), and the opt-out
               'nv-perf-hold', 'nv-perf-hold-off',
               # opt-in display usage-bounds trial (head-1 window MAX_PIXELS_FETCHED_PER_LINE, MIN_FRAME_IDLE)
               'nv-disp-usage-bounds',
               # phase-0 RM-owned display boot: no direct bring-up, firmware picture kept, `nv-disp rm` verbs
               'nv-disp-rm',
               # opt-out of the automatic display underflow mode RED and latch poll (`nv-disp underflow`)
               'nv-disp-underflow-off',
               # the retained /etc/hosts seed container runtimes bind (make_initrd.sh)
               'hosts',
               # trial: Glass waits this many ms after its render fence before presenting
               'nv-glass-settle-ms', 'nv-glass-import-cache',
               # trial: waylandd's minimum interval between Xwayland frame callbacks (microseconds)
               'waylandd-xwayland-frame-min-us'}
# --tcp-markers: the experimental windowed TCP sender (docs/tcp-sender-pipeline-plan.md), the
# set scripts/test_guard_repair_handoff_qemu.py exercises. The default sender is stop-and-wait
# (one MSS per RTT: ~1.2 Mbit/s upload at a 10 ms RTT, 27 Nov desktop speed test).
TCP_MARKERS = ('arp-async-probe', 'tcp-async-neighbor', 'tcp-try-transmit', 'tcp-async-send',
               'tcp-producer-wake', 'tcp-async-retry-1ms', 'tcp-worker-waiter', 'tcp-adaptive-flight16')
ETC_ALLOWED |= set(TCP_MARKERS)
RELEASE_NOTES_LIMIT = 4096
RELEASE_NOTES_PATH = 'ETC/brook-release-notes'
ETC_ALLOWED.update(('brook-release-notes', 'build-provenance', 'brook-xsmp'))
# Desktop live stick (--session desktop): the VMware RC session over the RAM
# store, plus the RTX status helper. If the store does not mount, the services
# fail to start and the kernel console, bridge and remote update stay usable.
DESKTOP_RC = b'''set wm
set vfb none
run --service --once --console --uid 1000 /nix/profile/bin/hardware-dbus
run --service --once --quiet --uid 0 /nix/profile/bin/hardware-login1
run --service --once --console --uid 1000 /nix/profile/bin/hardware-message
run --service --once --console /nix/profile/bin/waylandd
run --service --once --console /boot/HWSTATUS.ELF
'''
# Guest helpers in /boot: the boot-stick update receiver and the payload-ID reporter.
HELPERS = {'HWRTXUP.ELF': 'tools/hardware_rtx_update.c', 'HWSTATUS.ELF': 'tools/hardware_status.c'}
INIT_RC = b'set wm\nset vfb none\nkconsole\n'
def loader_config(width=1920, height=1080):
    """BROOK.CFG. DISPLAY_* is the loader's GOP cap: it picks the largest
    firmware mode that fits. BROOK.CFG is not part of PREV/: a cap that broke
    the boot would break the fallback too, so raise it only deliberately."""
    return (b'TARGET=KERNEL\\BROOK.ELF\nDEBUG_TEXT=1\nLOG_MEMORY=0\nLOG_INTERRUPTS=0\n'
            b'UPDATE_SLOTS=0\nRECOVERY_MENU=0\nSTICK_SETS=1\n' +
            f'DISPLAY_WIDTH={width}\nDISPLAY_HEIGHT={height}\n'.encode())


LOADER_CONFIG = loader_config()
README = '''Brook desktop smoke test (RAM only)

Boot once from the firmware boot menu (UEFI entry for this stick).
Secure Boot must be off for this unsigned development loader.
Brook runs from RAM: it does not mount, bind or write internal disks,
does not write EFI variables and does not change firmware settings.
USB storage is read-only, except this stick's own FAT volume during a
signed, operator-authenticated remote update (TCP 1235). PREV/ holds the
previous file set; the loader boots it if a new set was never confirmed.
Remove the stick and reboot to return.
Bridge: v3 operator-authenticated TCP 1234 over a CDC-ECM USB NIC.
'''
NAMES = ('EFI/BOOT/BOOTX64.EFI', 'KERNEL/BROOK.ELF', 'INITRD.IMG', 'BROOK.CFG', 'README.TXT', 'SET.BIN')


def run(argv, **kw):
    print('+', ' '.join(map(str, argv)), flush=True)
    return subprocess.run(list(map(str, argv)), check=True, **kw)


def sha(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def fat_sha(image, name, offset=None):
    target = f'{image}@@{offset}' if offset else str(image)
    data = subprocess.check_output(['mtype', '-i', target, '::/' + name])
    return hashlib.sha256(data).hexdigest()


def stick_set(kernel, initrd, payload_id):
    """SET.BIN (src/shared/update/stick_set.h): the pair the loader may boot."""
    ident = payload_id.encode()
    if not 0 < len(ident) < 48:
        raise SystemExit('payload ID must be 1..47 bytes')
    raw = struct.pack('<8sQQ', b'BRKSET01', len(kernel), len(initrd))
    raw += hashlib.sha256(kernel).digest() + hashlib.sha256(initrd).digest() + ident.ljust(48, b'\0')
    return raw + struct.pack('<I', zlib.crc32(raw))


def build_helpers(build_root, initrd, policy_file, signer_hex, *, usb_profiles=False, pairing_receiver=False,
                  paired_suffix=False):
    """Static musl helpers with the v3 policy digest; the signer public key."""
    vendor = ROOT / 'src/third_party/monocypher'
    objects = []
    for source in (ROOT / 'src/shared/update/bridge_v3.c', vendor / 'monocypher.c', vendor / 'monocypher-ed25519.c'):
        obj = build_root / ('helper-' + source.stem + '.o')
        run([os.environ['MUSL_CC'], '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-I', vendor, '-c', source, '-o', obj])
        objects.append(obj)
    flags = ['-static', '-O2', '-Wall', '-Wextra', '-Werror', '-DBROOK_BRIDGE_V3', '-I', vendor]
    if pairing_receiver:
        if policy_file is not None:
            raise SystemExit('paired helpers require a keyless image')
        flags.append('-DBROOK_BRIDGE_V3_PAIRED_HELPER=1')
    else:
        flags.append(f'-DBROOK_BRIDGE_V3_POLICY_SHA256="{sha(policy_file)}"')
        run(['mcopy', '-o', '-i', initrd, policy_file, '::/ETC/bridge-v3-operators'])
    signer = build_root / 'rtx-update-signer'
    signer.write_text(signer_hex + '\n')
    run(['mcopy', '-o', '-i', initrd, signer, '::/ETC/rtx-update-signer'])
    digests = {}
    helpers = dict(HELPERS)
    if pairing_receiver:
        del helpers['HWSTATUS.ELF']   # No autonomous boot listener for paired helpers.
    if usb_profiles:
        helpers['HWBULK.ELF'] = 'tools/hardware_bulk.c'
    # HWBULKZ.ELF: the general bulk helper (get/put/frame + zlib), so hw_transfer frame/framez
    # screenshots work on the desktop; HWBULK.ELF stays the profile-only receiver.
    helpers['HWBULKZ.ELF'] = 'tools/hardware_bulk.c'
    assert not paired_suffix or pairing_receiver
    from build_dell_image import bridge_compression
    zlib_flags, zlib_archive = bridge_compression()
    for name, source in helpers.items():
        output = name.removesuffix('.ELF') + '2.ELF' if paired_suffix else name
        binary = build_root / output
        definitions = (['-DBROOK_BULK_USB_PROFILE'] if name == 'HWBULK.ELF' else
                       [*zlib_flags, '-DBROOK_BULK_MARKER="/etc/rtx-update-signer"'] if name == 'HWBULKZ.ELF' else [])
        libraries = [zlib_archive] if name == 'HWBULKZ.ELF' else []
        run([os.environ['MUSL_CC'], *flags, *definitions, ROOT / source, *objects, *libraries, '-o', binary])
        run(['mcopy', '-o', '-i', initrd, binary, '::/BOOT/' + output])
        if subprocess.check_output(['mtype', '-i', initrd, '::/BOOT/' + output]) != binary.read_bytes():
            raise SystemExit(output + ' readback mismatch')
        digests[output] = sha(binary)
    # Advertise the capability only for a set shipping the matched receiver.
    fat_write(initrd, 'ETC/hardware-framez-head', b'1\n')
    if pairing_receiver:
        fat_write(initrd, 'ETC/paired-hardware-helpers', b'1\n')
        fat_write(initrd, 'ETC/boot-stick-update', b'1\n')
    return digests


def fat_write(image, path, data):
    subprocess.run(['mcopy', '-o', '-i', str(image), '-', '::/' + path], input=data, check=True)
    if subprocess.check_output(['mtype', '-i', str(image), '::/' + path]) != data:
        raise SystemExit('FAT readback mismatch for ' + path)


# The GSP-RM firmware set (nix/nv-gsp-firmware.nix output). Every listed file
# must be in its SHA256SUMS; the kernel re-checks its own pinned hashes.
NV_GSP_FIRMWARE_FILES = ('lib/firmware/nvidia/tu104/gsp/gsp-570.144.bin',
                         'lib/firmware/nvidia/tu104/gsp/booter_load-570.144.bin',
                         'lib/firmware/nvidia/tu104/gsp/booter_unload-570.144.bin',
                         'lib/firmware/nvidia/tu104/gsp/bootloader-570.144.bin',
                         'lib/firmware/nvidia/tu104/acr/bl.bin')
NV_GSP_LICENCE_FILES = ('share/licenses/nv-gsp-firmware/LICENCE.nvidia',
                        'share/licenses/nv-gsp-firmware/WHENCE.nouveau')
NV_GSP_INITRD_ROOT = '/boot/nvgsp'


def nv_gsp_firmware_sums(root):
    sums = {}
    for row in (root / 'SHA256SUMS').read_text().splitlines():
        digest, name = row.split('  ', 1)
        sums[name] = digest
    if sorted(sums) != sorted(NV_GSP_FIRMWARE_FILES):
        raise SystemExit(f'{root}: unexpected SHA256SUMS entries')
    for name, digest in sums.items():
        if sha(root / name) != digest:
            raise SystemExit(f'{root}/{name}: sha256 mismatch')
    for name in NV_GSP_LICENCE_FILES:
        if not (root / name).is_file():
            raise SystemExit(f'{root}/{name}: missing licence file')
    return sums


def embed_nv_gsp_firmware(initrd, root):
    """Copy the firmware set and its licence into the initrd under
    /boot/nvgsp (paths as below lib/firmware), read back byte for byte."""
    sums = nv_gsp_firmware_sums(root)
    made = set()
    for name in (*NV_GSP_FIRMWARE_FILES, *NV_GSP_LICENCE_FILES):
        rel = name.removeprefix('lib/firmware/')
        parts = ('BOOT/NVGSP/' + rel).split('/')
        for i in range(1, len(parts)):
            d = '::/' + '/'.join(parts[:i])
            if d not in made and subprocess.run(['mdir', '-i', str(initrd), d], capture_output=True).returncode:
                run(['mmd', '-i', initrd, d])
            made.add(d)
        run(['mcopy', '-o', '-i', initrd, root / name, '::/' + '/'.join(parts)])
        if subprocess.check_output(['mtype', '-i', str(initrd), '::/' + '/'.join(parts)]) != (root / name).read_bytes():
            raise SystemExit('FAT readback mismatch for ' + name)
    fat_write(initrd, 'ETC/nv-gsp-firmware', (NV_GSP_INITRD_ROOT + '\n').encode())
    return {'root': NV_GSP_INITRD_ROOT, 'source': str(root), 'sha256': sums}


def gc_root(path, root):
    """Register an indirect GC root so the host's periodic nix-gc cannot
    delete store paths this set (or its live store) depends on."""
    root.parent.mkdir(parents=True, exist_ok=True)
    run(['nix-store', '--add-root', str(root), '--indirect', '--realise', str(path)], stdout=subprocess.DEVNULL)


def embed_usb_profile_runtime(args, initrd, profile):
    import shlex
    import zipfile

    helper = (profile / 'bin/brook-stage-profile').resolve(strict=True)
    lines = helper.read_text().strip().splitlines()
    if len(lines) != 3 or not lines[1].startswith('export BROOK_STAGE_OPENSSL='):
        raise ValueError('Unexpected selected-profile launcher')
    openssl = lines[1].split('=', 1)[1]
    command = shlex.split(lines[2])
    if len(command) != 7 or command[0] != 'exec' or command[2:5] != ['-B', '-E', '-s'] or command[6] != '$@':
        raise ValueError('Unexpected selected-profile runtime command')
    python, support = command[1], Path(command[5]).parent
    for path in (helper, openssl, python, support):
        if not re.fullmatch(r'/nix/store/[A-Za-z0-9+._/=-]+', str(path)) or '..' in Path(path).parts:
            raise ValueError('Selected-profile runtime is outside the Nix store')
    payload = args.build_root / 'usb-stage.pyz'
    with zipfile.ZipFile(payload, 'x', compression=zipfile.ZIP_STORED) as archive:
        archive.write(ROOT / 'tools/nix-install/stage_usb_profile.py', '__main__.py')
        archive.write(ROOT / 'tools/nix-install/stage_usb_nar.py', 'stage_usb_nar.py')
    fat_write(initrd, 'BOOT/USBSTAGE.PYZ', payload.read_bytes())
    launcher = (f'export BROOK_STAGE_OPENSSL={shlex.quote(openssl)}\n'
                f'exec {shlex.quote(python)} -B -E -s /boot/USBSTAGE.PYZ '
                f'{shlex.quote(str(support))} {shlex.quote(str(helper))} {sha(helper)} "$@"\n')
    fat_write(initrd, 'BOOT/USBSTAGE.RC', launcher.encode())


FSCK_PIN_HEADER = ROOT / 'src/kernel/src/usb_system_fsck_policy.h'
FSCK_INITRD_PATH = 'BOOT/E2FSCK.ELF'


def fsck_pin():
    """The kernel only executes the e2fsck whose SHA-256 it pins."""
    found = re.findall(r'UsbSystemFsckSha256\[\] =\s*"([0-9a-f]{64})";', FSCK_PIN_HEADER.read_text())
    if len(found) != 1:
        raise SystemExit(f'{FSCK_PIN_HEADER}: expected one UsbSystemFsckSha256 pin')
    return found[0]


def embed_usb_system_fsck(args, initrd, roots):
    """Static e2fsck (pinned nixpkgs pkgsStatic.e2fsprogs) for boot repair of BROOK_SYSTEM."""
    from hardware_recovery_fsck import validate_checker
    out = Path(subprocess.check_output(
        ['nix-build', '-o', str(roots / 'e2fsprogs-static'), '-E',
         f'(import {ROOT / "nix/nixpkgs.nix"} {{}}).pkgsStatic.e2fsprogs'], text=True).strip().splitlines()[-1])
    binary = (out / 'bin/e2fsck').resolve(strict=True)
    info = validate_checker(binary)
    pin = fsck_pin()
    if info['sha256'] != pin:
        raise SystemExit(f'{binary}: sha256 {info["sha256"]} does not match the kernel pin {pin}')
    data = binary.read_bytes()
    fat_write(initrd, FSCK_INITRD_PATH, data)
    if subprocess.check_output(['mtype', '-i', str(initrd), '::/' + FSCK_INITRD_PATH]) != data:
        raise SystemExit(FSCK_INITRD_PATH + ' readback mismatch')
    if args.usb_system_no_fsck:
        fat_write(initrd, 'ETC/usb-system-no-fsck', b'1\n')
    if getattr(args, 'ext2_writeback_mib', None):  # ext2 write-behind on BROOK_SYSTEM (coalesced writes, <= ~1 s at risk)
        fat_write(initrd, 'ETC/ext2-writeback-mib', f'{args.ext2_writeback_mib}\n'.encode())
    if getattr(args, 'usb_system_force_fsck', False):  # check BROOK_SYSTEM at every boot of this set, even when clean
        fat_write(initrd, 'ETC/usb-system-force-fsck', b'1\n')
    return {'path': '/BOOT/E2FSCK.ELF', 'source': str(binary), 'bytes': info['bytes'],
            'sha256': info['sha256'], 'command': 'e2fsck -p -f /dev/brook-usb-system',
            'automatic': not args.usb_system_no_fsck}


def nv_glass_icd(path):
    # Keep the exact Nix store identity admitted at assembly. The JSON must
    # point back into the same Mesa output and name the actual NVK driver.
    path = path.absolute()
    if not re.fullmatch(r'/nix/store/[a-z0-9]{32}-[a-zA-Z0-9+._-]+/share/vulkan/icd[.]d/[a-zA-Z0-9+._-]+[.]json',
                        str(path)):
        raise ValueError('NVK ICD must be a JSON file in a Mesa Nix store output')
    root = path.parents[3]
    try:
        if not path.is_file() or path.stat().st_size > 65536:
            raise ValueError('expected a bounded regular NVK ICD file')
        data = path.read_bytes()
        library = Path(json.loads(data)['ICD']['library_path'])
    except (OSError, KeyError, TypeError, ValueError) as error:
        raise ValueError(f'cannot read NVK ICD {path}: {error}') from error
    if library != root / 'lib/libvulkan_nouveau.so' or not library.is_file():
        raise ValueError('NVK ICD must point at the Mesa output’s libvulkan_nouveau.so')
    return path, root, library


def embed_nv_glass(args, initrd, rc):
    icd, mesa, library = nv_glass_icd(args.nv_glass_icd)
    start = (b'run --service --once --console --uid 1000 /boot/VKSUP.ELF --nv-glass '
             + str(icd).encode('ascii') + (b' --nv-glass-no-blur' if args.nv_glass_no_blur else b'')
             + b' /boot/VKRENDER.ELF')
    if len(start) >= 256:  # Kernel Console MAX_LINE includes the terminator.
        raise ValueError('NVK ICD path is too long for the boot service command')

    roots = args.build_root / 'gcroots'
    package = Path(run(['nix-build', '-o', roots / 'nv-glass',
                        ROOT / 'tools/vulkan-compositor-admission-pkg/default.nix'],
                       stdout=subprocess.PIPE, text=True).stdout.strip())
    gc_root(mesa, roots / 'nv-glass-mesa')
    services = {}
    from check_wire_schema import require_matching_wires
    require_matching_wires(args.kernel_elf, {'VKRENDER.ELF': package / 'bin/brook-desktop-renderer'})
    for name, binary in (('VKSUP.ELF', 'brook-desktop-supervisor'),
                         ('VKRENDER.ELF', 'brook-desktop-renderer')):
        payload = (package / 'bin' / binary).read_bytes()
        fat_write(initrd, 'BOOT/' + name, payload)
        services[name] = hashlib.sha256(payload).hexdigest()
    dependencies = run(['nix-store', '--query', '--requisites', package, mesa],
                       stdout=subprocess.PIPE, text=True).stdout.splitlines()
    fat_write(initrd, 'ETC/nv-glass', b'1\n')
    if args.nv_glass_import_cache_default:
        fat_write(initrd, 'ETC/nv-glass-import-cache', b'1\n')
    if args.nv_glass_priority:
        fat_write(initrd, 'ETC/nv-glass-priority', b'1\n')
    if getattr(args, 'nv_glass_settle_ms', 0):
        fat_write(initrd, 'ETC/nv-glass-settle-ms', f'{args.nv_glass_settle_ms}\n'.encode())
    if args.nv_glass_source:
        fat_write(initrd, 'ETC/waylandd-nv-glass-source', b'1\n')
    if args.nv_glass_vram_source:
        fat_write(initrd, 'ETC/waylandd-nv-vram-source', b'1\n')
    if args.nv_glass_modifiers:
        fat_write(initrd, 'ETC/waylandd-nv-modifiers', b'1\n')
        # NVK only has DRM format modifiers when the kernel reports tiled BOs.
        fat_write(initrd, 'ETC/nv-drm-tiled-bo', b'1\n')
    # Glass owns composition in both source modes. Keep the legacy layer off.
    fat_write(initrd, 'ETC/waylandd-nv-no-layer', b'1\n')
    return rc + start + b'\n', {
        'package': str(package),
        'services': services,
        'icd': str(icd),
        'blur': not args.nv_glass_no_blur,
        **({'priority': True} if args.nv_glass_priority else {}),
        'direct_source': args.nv_glass_source,
        **({'vram_source': True} if args.nv_glass_vram_source else {}),
        **({'modifiers': True} if args.nv_glass_modifiers else {}),
        'icd_sha256': sha(icd),
        'driver': str(library),
        'driver_sha256': sha(library),
        'runtime_store_paths': sorted(set(dependencies) - {str(package)}),
    }


def write_dp_markers(args, initrd):
    if getattr(args, 'nv_dp_link_watch', False):
        fat_write(initrd, 'ETC/nv-dp-link-watch', b'1\n')
    if getattr(args, 'nv_dp_reconnect', False):
        fat_write(initrd, 'ETC/nv-dp-reconnect', b'1\n')
    if getattr(args, 'nv_dp_cold_start', False):
        fat_write(initrd, 'ETC/nv-dp-cold-start', b'1\n')


def desktop_payload(args, initrd):
    """Embed desktop boot assets from a signed plan or the fallback RAM store."""
    from stage_clearwater_shell import add_clearwater_start, embed_clearwater_executables, embed_terminal_shortcut
    from make_vmware_image import wallpaper_raw, check_wallpaper
    roots = args.build_root / 'gcroots'
    store = None
    if args.usb_system:
        plan, plan_hash, key_bytes = args.checked_profile_plan
        profile = Path('/nix/store') / plan['profile']['root']
        fat_write(initrd, 'ETC/usb-profile-plan.pub', key_bytes)
        embed_usb_profile_runtime(args, initrd, profile)
    else:
        if not args.live_store:
            raise SystemExit('Fallback desktop requires --live-store')
        store = json.loads(args.live_store.read_text())
        if store.get('format') != 'brook-rtx-live-store/1' or not re.fullmatch(
                r'(guid=[0-9a-f]{32}|lba=\d+ sectors=\d+) bytes=\d+ sha256=[0-9a-f]{64}\n', store['record']):
            raise SystemExit('Unexpected live-store manifest')
        profile = Path(store['profile'])
    if not (profile / 'bin/bash').is_file():
        raise SystemExit(f'Profile {profile} is missing the boot shell. Realise it on the host first.')
    gc_root(profile, roots / 'desktop-profile')
    for directory in ('::/BOOT/BIN', '::/DATA', '::/NIX'):
        if subprocess.run(['mdir', '-i', str(initrd), directory], capture_output=True).returncode:
            run(['mmd', '-i', initrd, directory])
    supervisor = Path(subprocess.check_output(['nix-build', '-o', str(roots / 'clearwater-supervisor'),
        str(ROOT / 'tools/vulkan-compositor-pkg/clearwater-supervisor.nix')], text=True).strip())
    shell = Path(subprocess.check_output(['nix-build', '-o', str(roots / 'clearwater-shell'),
        str(ROOT / 'tools/clearwater-shell-pkg/default.nix')], text=True).strip())
    from check_wire_schema import require_matching_wires
    require_matching_wires(args.kernel_elf, {'CWSHELL.ELF': shell / 'bin/CWSHELL.ELF'})
    embed_clearwater_executables(initrd, supervisor / 'bin/CWSUP.ELF', shell / 'bin/CWSHELL.ELF')
    if getattr(args, 'brook_notifications', False):
        fat_write(initrd, 'ETC/brook-notifications', b'1\n')
    embed_terminal_shortcut(initrd)
    if getattr(args, 'session_lock', False):
        fat_write(initrd, 'ETC/session-lock', b'1\n')
        if args.session_lock_record is not None:
            record = args.session_lock_record.read_bytes()
            if (len(record) != 56 or record[:8] != b'BRKLCK\x01\x00'
                    or not any(record[8:24]) or not any(record[24:])):
                raise SystemExit('Invalid session lock verifier')
            fat_write(initrd, 'ETC/session-lock.argon2', record)
    fat_write(initrd, 'ETC/volatile-desktop', b'1\n')
    fat_write(initrd, 'ETC/keyboard-layout', (args.keyboard_layout + '\n').encode())
    fat_write(initrd, 'ETC/hardware-bulk', b'1\n')
    fat_write(initrd, 'ETC/usb-audio-mixer', b'1\n')
    write_dp_markers(args, initrd)
    if args.nv_gsp:  # GSP-RM: bridge verbs, and at desktop start p4 keep-display + CE present
        fat_write(initrd, 'ETC/nv-gsp', b'1\n')
        if args.nv_gsp_no_autostart:  # opt out of the boot-time GSP-RM + CE present
            fat_write(initrd, 'ETC/nv-gsp-no-autostart', b'1\n')
        if args.nv_drm:  # M5: /dev/dri/renderD130 (nouveau uAPI for Mesa NVK) once GSP-RM is up
            fat_write(initrd, 'ETC/nv-drm', b'1\n')
            if getattr(args, 'nv_drm_completion_irq', False):
                fat_write(initrd, 'ETC/nv-drm-completion-irq', b'1\n')
            if args.nv_drm_gpu_stats:  # debug: per-channel EXEC timing and occupancy counters
                fat_write(initrd, 'ETC/nv-drm-gpu-stats', b'1\n')
            # PERF_BOOST hold: on by default (display mode: while a monitor is awake or a client submits)
            if getattr(args, 'no_nv_perf_hold', False):
                fat_write(initrd, 'ETC/nv-perf-hold-off', b'1\n')
            elif args.nv_perf_hold:  # optional configuration: mode, cap minutes
                cap = f'{args.nv_perf_hold_max_min}\n' if args.nv_perf_hold_max_min is not None else ''
                fat_write(initrd, 'ETC/nv-perf-hold', f'{args.nv_perf_hold}\n{cap}'.encode())
        if getattr(args, 'nv_drm_gart_l2cache', False):
            fat_write(initrd, 'ETC/nv-drm-gart-l2cache', b'1\n')
        if getattr(args, 'nv_drm_bar1_vram', False):
            fat_write(initrd, 'ETC/nv-drm-bar1-vram', b'1\n')
        if getattr(args, 'nv_drm_bar1_pool', False):
            fat_write(initrd, 'ETC/nv-drm-bar1-pool', nv_bar1_pool_marker(
                getattr(args, 'nv_drm_bar1_program', []), getattr(args, 'nv_drm_bar1_max_bo_kib', None)))
        if getattr(args, 'nv_drm_bar1_aperture', False):
            fat_write(initrd, 'ETC/nv-drm-bar1-aperture', b'1\n')
        if args.nv_gsp_no_bar1_identity:  # A/B: keep-display P4 without the BAR1 identity map
            fat_write(initrd, 'ETC/nv-gsp-no-bar1-identity', b'1\n')
        if getattr(args, 'waylandd_nv_dmabuf', False):  # waylandd imports NVK dmabufs on renderD130
            fat_write(initrd, 'ETC/waylandd-nv-dmabuf', b'1\n')
            # per-launch opt-out of the session's MESA_VK_WSI_DEBUG=sw,noshm (native Wayland only)
            fat_write(initrd, 'BOOT/BIN/VKDIRECT', (ROOT / 'tools/vkdirect/vkdirect').read_bytes())
        if args.nv_drm and getattr(args, 'steam_vk_icd', None):  # brook-steam exports it as VK_DRIVER_FILES
            fat_write(initrd, 'ETC/steam-vk-icd', (args.steam_vk_icd + '\n').encode())
        if getattr(args, 'xwayland_input_trace', False):  # log where Xwayland input goes (diagnostic)
            fat_write(initrd, 'ETC/xwayland-input-trace', b'1\n')
        if args.nv_drm_vas_invalidate:  # A/B: renderD130 VM_BIND invalidates its own PDB only
            fat_write(initrd, 'ETC/nv-drm-vas-invalidate', b'1\n')
        if getattr(args, 'nv_drm_pages', None):
            fat_write(initrd, 'ETC/nv-drm-pages-' + args.nv_drm_pages, b'1\n')
        if getattr(args, 'nv_drm_compression', False):  # TU10x compression trial (needs 64k/2m pages)
            fat_write(initrd, 'ETC/nv-drm-compression', b'1\n')
        if args.nv_gsp_headless_p4:  # A/B: nv-disp drives the heads, GSP-RM boots headless
            fat_write(initrd, 'ETC/nv-gsp-headless-p4', b'1\n')
        if args.nv_gsp_no_ce_present:  # A/B: keep nv-disp, but no CE present at autostart
            fat_write(initrd, 'ETC/nv-gsp-no-ce-present', b'1\n')
        if args.nv_gsp_primary:  # A/B: GspSystemInfo.bIsPrimary=1 (nouveau r570)
            fat_write(initrd, 'ETC/nv-gsp-primary', b'1\n')
        if args.nv_gsp_swgen0_ack:  # A/B: ack GSP SWGEN0 per drain (nouveau r535_gsp_intr)
            fat_write(initrd, 'ETC/nv-gsp-swgen0-ack', b'1\n')
        if args.nv_gsp_no_scrubber:  # A/B: no TU10x GR scrubber channel after golden
            fat_write(initrd, 'ETC/nv-gsp-no-scrubber', b'1\n')
        if args.nv_gsp_registry:  # extra GSP-RM registry DWORDs, "KEY VALUE" lines (A/B tests)
            lines = []
            for kv in args.nv_gsp_registry:
                k, _, v = kv.partition('=')
                if not k or not k.replace('_', '').isalnum() or len(k) > 47:
                    raise SystemExit(f'--nv-gsp-registry: bad key {k!r}')
                int(v, 0)
                lines.append(f'{k} {v}')
            fat_write(initrd, 'ETC/nv-gsp-registry', ('\n'.join(lines) + '\n').encode())
    if args.nv_display:  # desktop presents by flipping head 0 (D2); GOP copy otherwise
        fat_write(initrd, 'ETC/nv-display', b'1\n')
        if getattr(args, 'nv_disp_usage_bounds', False):  # trial: realistic window usage bounds at the head-1 modeset
            fat_write(initrd, 'ETC/nv-disp-usage-bounds', b'1\n')
        if getattr(args, 'nv_disp_rm', False):  # phase 0: firmware picture kept, GSP-RM up, `nv-disp rm` spike verbs
            fat_write(initrd, 'ETC/nv-disp-rm', b'1\n')
        if getattr(args, 'no_nv_disp_underflow', False):  # opt-out: no automatic underflow RED mode / poll
            fat_write(initrd, 'ETC/nv-disp-underflow-off', b'1\n')
    if args.tcp_markers:  # experimental windowed TCP sender (upload throughput)
        for name in TCP_MARKERS:
            fat_write(initrd, f'ETC/{name}', b'1\n')
    fat_write(initrd, 'ETC/chromium-alsa-device', b'default\n')  # read by the store's brook-chromium
    if args.usb_system:
        # Persistent /nix on the SSD's BROOK_SYSTEM partition (usb_system.cpp)
        # The volume identity stays fixed across signed profile generations.
        ssd = json.loads(args.usb_system.read_text())
        if ssd.get('format') != 'brook-ssd-system/1' or ssd.get('partition_name') != 'BROOK_SYSTEM' or \
                ssd.get('partition_entry') != 2 or ssd.get('fs_type') != 'ext2':
            raise SystemExit('unexpected ssd-system.json')
        # usb_system.cpp admits the extent only if the ext2 fills it exactly
        # (LargeExt2ClassifyHeader) and it ends within 32-bit LBAs. Refuse a
        # record Brook would refuse at boot, e.g. a GPT grow without resize2fs.
        first, sectors = int(ssd['first_lba']), int(ssd['sectors'])
        if sectors % 8 or first + sectors > 1 << 32 or \
                ('fs_blocks' in ssd and int(ssd['fs_blocks']) * 8 != sectors):
            raise SystemExit('ssd-system.json: fs_blocks does not fill the partition extent')
        record = (f"BRKUSB1\n{uuid.UUID(ssd['partition_guid']).bytes_le.hex()}\n"
                  f"{int(ssd['first_lba'])},{int(ssd['sectors'])}\n{uuid.UUID(ssd['fs_uuid']).hex}\n")
        fat_write(initrd, 'ETC/usb-system', record.encode())
        if args.ext2_stream_io:
            fat_write(initrd, 'ETC/ext2-stream-io', b'1\n')
        if args.usb_uas:
            fat_write(initrd, 'ETC/usb-uas', b'1\n')
            if args.usb_uas_fixture:
                fat_write(initrd, 'ETC/usb-uas-fixture', b'1\n')
        if args.usb_bot != 'default':
            fat_write(initrd, 'ETC/usb-bot-' + args.usb_bot, b'1\n')
        if args.usb_system_no_mount:  # GSP bisect boots: never touch BROOK_SYSTEM (no /nix, no desktop)
            fat_write(initrd, 'ETC/usb-system-no-mount', b'1\n')
        if args.usb_system_trim:
            fat_write(initrd, 'ETC/usb-system-trim', (args.usb_system_trim + '\n').encode())
        if args.volume_encryption:  # signed image default; needs a BROOK_VOLUME_ENCRYPTION kernel
            fat_write(initrd, 'ETC/volume-encryption', b'1\n')
        if args.brkvol_trim:
            fat_write(initrd, 'ETC/brkvol-trim', (args.brkvol_trim + '\n').encode())
        fsck = embed_usb_system_fsck(args, initrd, roots)
    else:
        fat_write(initrd, 'ETC/live-store', store['record'].encode())
    fat_write(initrd, 'BOOT/BIN/BASH', (profile / 'bin/bash').read_bytes())
    for spec in getattr(args, 'boot_bin', None) or []:   # test images: extra executables, /boot/bin/NAME
        name, _, src = spec.partition('=')
        if not re.fullmatch(r'[A-Z0-9]{1,8}', name) or not Path(src).is_file():
            raise SystemExit(f'--boot-bin: expected NAME=PATH with NAME 1..8 of A-Z0-9, got {spec!r}')
        fat_write(initrd, f'BOOT/BIN/{name}', Path(src).read_bytes())
    wallpaper = wallpaper_raw()
    check_wallpaper(wallpaper)
    fat_write(initrd, 'BOOT/WALLPAPER.RAW', wallpaper)
    if args.usb_system:
        storage = {'record': record, 'profile': str(profile), 'plan_sha256': plan_hash,
                   'plan_key_sha256': hashlib.sha256(key_bytes).hexdigest(), 'fsck': fsck}
    else:
        storage = {k: store[k] for k in
                   ('bytes', 'sha256', 'partition_guid', 'partition_name', 'profile', 'record', 'slot')
                   if k in store}
    rc = DESKTOP_RC
    if getattr(args, 'brook_xsmp', False):
        for program in ('brook-xsmp', 'hardware-xsmp'):
            executable = profile / 'bin' / program
            if not executable.is_file() or not os.access(executable, os.X_OK):
                raise SystemExit(f'--brook-xsmp: profile is missing {program}')
        fat_write(initrd, 'ETC/brook-xsmp', b'1\n')
        launch = b'run --service --once --console --uid 1000 --gid 100 /nix/profile/bin/hardware-xsmp\n'
        rc = rc.replace(b'run --service --once --console /nix/profile/bin/waylandd\n',
                        launch + b'run --service --once --console /nix/profile/bin/waylandd\n')
    if getattr(args, 'waylandd_shm_damage', False):
        fat_write(initrd, 'ETC/waylandd-shm-damage', b'1\n')
    if getattr(args, 'waylandd_xwayland_frame_min_us', None) is not None:
        fat_write(initrd, 'ETC/waylandd-xwayland-frame-min-us', f'{args.waylandd_xwayland_frame_min_us}\n'.encode())
    if getattr(args, 'waylandd', None):   # hardware try: a waylandd build whose runtime closure is on the SSD
        w = Path(args.waylandd)
        if not w.is_file():
            raise SystemExit(f'--waylandd: {w} is not a file')
        fat_write(initrd, 'BOOT/BIN/WAYLANDD', w.read_bytes())
        rc = rc.replace(b'/nix/profile/bin/waylandd', b'/boot/bin/WAYLANDD')
    if getattr(args, 'xwm', None):   # a brook-xwm build (closure on the SSD) instead of the profile's
        x = Path(args.xwm)
        if not x.is_file() or not getattr(args, 'waylandd', None):
            raise SystemExit(f'--xwm: {x} is not a file, or --waylandd is missing')
        fat_write(initrd, 'BOOT/BIN/BROOKXWM', x.read_bytes())
        line = b'run --service --once --console /boot/bin/WAYLANDD\n'
        if line not in rc:
            raise SystemExit('--xwm: no /boot/bin/WAYLANDD service line in INIT.RC')
        rc = rc.replace(line, line[:-1] + b' --xwayland /nix/profile/bin/Xwayland --xwm /boot/bin/BROOKXWM\n')
    # Give the shell service a head start on the first overlay capture.
    rc = add_clearwater_start(rc)
    glass = None
    if args.nv_glass:
        rc, glass = embed_nv_glass(args, initrd, rc)
    return rc, storage, glass



def etc_listing(image):
    out = subprocess.check_output(['mdir', '-a', '-b', '-i', str(image), '::/ETC'], text=True)
    return sorted(line.rstrip('/').rsplit('/', 1)[-1].lower() for line in out.splitlines() if line.startswith('::/'))


def read_release_notes(path):
    if path is None:
        return None
    try:
        with path.open('rb') as source:
            data = source.read(RELEASE_NOTES_LIMIT + 1)
        if len(data) > RELEASE_NOTES_LIMIT:
            raise ValueError('must be at most 4096 bytes')
        notes = data.decode('utf-8').replace('\r\n', '\n').replace('\t', ' ')
        if any((ord(c) < 32 and c != '\n') or ord(c) == 127 for c in notes):
            raise ValueError('unsupported control character')
        if not notes.strip():
            raise ValueError('must contain a title or text')
        return notes
    except (OSError, ValueError) as exc:
        raise SystemExit(f'--release-notes: {path}: {exc}') from exc


def build(args):
    release_notes = read_release_notes(args.release_notes)
    for tool in ('mcopy', 'mmd', 'mtype', 'mdir', 'mkfs.fat', 'sfdisk', 'cmake', 'ninja'):
        if not shutil.which(tool):
            raise SystemExit(f'Missing {tool}; run inside nix-shell')
    if 'HOST_CC' not in os.environ:
        raise SystemExit('Run inside the pinned nix-shell')
    for path in (args.output, args.build_root):
        if os.path.lexists(path):
            raise SystemExit(f'{path} must not exist')
    if args.image is not None and os.path.lexists(args.image):
        raise SystemExit(f'{args.image} must not exist')
    if args.usb_system:
        from usb_profile_plan import checked_plan
        args.checked_profile_plan = checked_plan(args.profile_plan, args.profile_plan_public_key)
    from boot_compression import INITRD, KERNEL, compress, read_signer
    if args.operators.name.endswith('.seed'):
        raise SystemExit('--operators takes the public key file, never a seed')
    signer_hex = args.update_signer.read_text().strip()
    if not re.fullmatch('[0-9a-f]{64}', signer_hex):
        raise SystemExit('--update-signer takes a file with the 64-hex-digit Ed25519 public key')
    if args.payload_tag and not re.fullmatch('[a-z0-9]{1,8}', args.payload_tag):
        raise SystemExit('--payload-tag: 1..8 lowercase letters/digits')
    policy = args.operators.read_bytes()
    keys = validate_operator_policy(policy)
    if not keys:
        raise SystemExit('At least one operator public key is required')
    compression = None
    if args.boot_compression_seed:
        other_keys = (*keys, bytes.fromhex(signer_hex))
        if args.usb_system:
            # checked_plan already validated the DER shape as Ed25519.
            der = subprocess.check_output(
                ['openssl', 'pkey', '-pubin', '-outform', 'DER'],
                input=args.checked_profile_plan[2])
            other_keys += (der[-32:],)
        compression = read_signer(args.boot_compression_seed, other_keys)
    commit = subprocess.check_output(['git', '-C', ROOT, 'rev-parse', 'HEAD'], text=True).strip()
    dirty = bool(subprocess.check_output(['git', '-C', ROOT, 'status', '--porcelain', '--untracked-files=no']))
    if dirty and not args.allow_dirty:
        raise SystemExit('Commit tracked changes first (or --allow-dirty for a throwaway build)')

    if args.nv_gsp:
        KERNEL_FLAGS['BROOK_NV_GSP'] = 'ON'
    if args.ia32_wow64:
        KERNEL_FLAGS['BROOK_IA32_ENTRY'] = 'ON'
    args.build_root.mkdir(mode=0o700, parents=True)
    operators = args.build_root / 'operators.pub'
    operators.write_bytes(policy)
    kernel_build = args.build_root / 'kernel'
    panic_url = os.environ.get('BROOK_PANIC_INGEST_URL') or \
        (args.panic_ingest_url_file.read_text().strip() if args.panic_ingest_url_file.exists() else '')
    loader_build = args.build_root / 'loader'
    run(['cmake', '-S', ROOT / 'src/kernel', '-B', kernel_build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
         f'-DCMAKE_TOOLCHAIN_FILE={ROOT}/cmake/toolchains/kernel-x86_64-clang.cmake',
         f'-DBROOK_BRIDGE_V3_OPERATOR_KEYS_FILE:FILEPATH={operators}',
         f'-DBROOK_PANIC_INGEST_URL:STRING={panic_url}',
         *[f'-D{k}:BOOL={v}' for k, v in KERNEL_FLAGS.items()]])
    run(['cmake', '--build', kernel_build])
    run(['cmake', '-S', ROOT / 'src/bootloader', '-B', loader_build, '-G', 'Ninja',
         f'-DCMAKE_TOOLCHAIN_FILE={ROOT}/cmake/toolchains/uefi-x86_64-clang.cmake',
         *[f'-D{k}:BOOL={v}' for k, v in LOADER_FLAGS.items()],
         *([f'-DBROOK_BOOT_COMPRESSION_KEY={compression.verify_key.encode().hex()}']
           if compression else [])])
    run(['cmake', '--build', loader_build, '--target', 'bootloader'])
    kernel = kernel_build / 'BROOK.elf'
    loader = loader_build / 'BOOTX64.efi'
    args.kernel_elf = kernel  # desktop_payload checks the shell's wire schema against it

    # Initrd: only the selected modules, through the standard initrd script.
    stage = args.build_root / 'initrd'
    (stage / 'kernel/drivers').mkdir(parents=True)
    for name in DRIVERS:
        shutil.copy2(kernel_build / 'drivers' / f'{name}.mod', stage / 'kernel/drivers' / f'{name}.mod')
    short = commit[:8] + ('-dirty' if dirty else '')
    payload_id = f'brook-rtx-smoke-{short}' + (f'-{args.payload_tag}' if args.payload_tag else '')
    markers = (*MARKERS, *I219_STAGES[args.i219_stage])
    if getattr(args, "lock_watch", False):
        markers += ("lock-watch",)
    if args.i219_poll:
        markers += ('i219-poll',)
    env = dict(os.environ, BROOK_BUILD_DIR=str(stage), BROOK_INITRD_MARKERS=','.join(markers),
               BROOK_HARDWARE_PAYLOAD_ID=payload_id, BROOK_TIMEZONE=args.timezone)
    if args.session == 'desktop':
        # +32 MiB for the 28.7 MB GSP firmware set when it rides in the initrd
        env['BROOK_INITRD_KIB'] = '57344' if args.nv_gsp_firmware else '24576'
    env.pop('BROOK_PROVIDER_PAYLOAD', None)
    run(['bash', ROOT / 'scripts/make_initrd.sh', '--release'], env=env)
    initrd = stage / 'esp/INITRD.IMG'
    provenance, assembly = build_provenance(commit, dirty, None)
    fat_write(initrd, 'ETC/build-provenance', provenance)
    if release_notes is not None:
        fat_write(initrd, RELEASE_NOTES_PATH, release_notes.encode('utf-8'))
    run(['mmd', '-i', initrd, '::BOOT'])
    init_rc = args.build_root / 'INIT.RC'
    init_rc_bytes = INIT_RC
    live = glass = None
    shortcuts = {}
    if args.session == 'desktop':
        init_rc_bytes, live, glass = desktop_payload(args, initrd)
        shortcut = (ROOT / 'data/shortcuts/kernel_console.rc').read_bytes()
        fat_write(initrd, KERNEL_CONSOLE_SHORTCUT, shortcut)
        shortcuts[KERNEL_CONSOLE_SHORTCUT] = hashlib.sha256(shortcut).hexdigest()
    if getattr(args, 'restart_prompt_seconds', None) is not None:
        fat_write(initrd, "ETC/restart-prompt-seconds", f"{args.restart_prompt_seconds}\n".encode())
    nv_gsp_fw = embed_nv_gsp_firmware(initrd, args.nv_gsp_firmware) if args.nv_gsp_firmware else None
    if args.nv_gsp_firmware_store:
        # The desktop store already carries the set (build_rtx_live_store.py --nv-gsp-firmware).
        store = json.loads(args.nv_gsp_firmware_store.read_text())
        fw = Path(store['nv_gsp_firmware'])
        nv_gsp_firmware_sums(fw)
        fat_write(initrd, 'ETC/nv-gsp-firmware', f'{fw}/lib/firmware\n'.encode())
        nv_gsp_fw = {'root': f'{fw}/lib/firmware', 'source': 'store', 'store_sha256': store['sha256']}
    init_rc.write_bytes(init_rc_bytes)
    run(['mcopy', '-o', '-i', initrd, init_rc, '::BOOT/INIT.RC'])
    validate_initrd(initrd)
    helpers = build_helpers(args.build_root, initrd, operators, signer_hex, usb_profiles=bool(args.usb_system))
    etc = etc_listing(initrd)
    unexpected = sorted(set(etc) - ETC_ALLOWED)
    if unexpected or not set(MARKERS) <= set(etc):
        raise SystemExit(f'Unexpected initrd /etc contents: {etc}')
    if release_notes is not None and subprocess.check_output(
            ['mtype', '-i', initrd, '::/' + RELEASE_NOTES_PATH]) != release_notes.encode('utf-8'):
        raise SystemExit('Initrd release notes differ from the manifest text')
    if ("lock-watch" in etc) != getattr(args, "lock_watch", False):
        raise SystemExit("Initrd lock-watch marker differs from the requested setting")
    if ('brook-notifications' in etc) != getattr(args, 'brook_notifications', False):
        raise SystemExit('Initrd notifications marker differs from the requested trial setting')
    if ('brook-xsmp' in etc) != getattr(args, 'brook_xsmp', False):
        raise SystemExit('Initrd XSMP marker differs from the requested trial setting')
    if ('nv-glass-import-cache' in etc) != args.nv_glass_import_cache_default:
        raise SystemExit('NVIDIA Glass import-cache marker mismatch')
    if ('nv-glass-priority' in etc) != args.nv_glass_priority:
        raise SystemExit('Initrd Glass priority marker differs from the requested trial setting')
    link_watch = getattr(args, 'nv_dp_link_watch', False)
    if ('nv-dp-link-watch' in etc) != link_watch:
        raise SystemExit('Initrd DP link watch must match the trial setting')
    if ('nv-dp-reconnect' in etc) != getattr(args, 'nv_dp_reconnect', False):
        raise SystemExit('Initrd DP reconnect marker differs from the requested trial setting')
    if ('nv-dp-cold-start' in etc) != getattr(args, 'nv_dp_cold_start', False):
        raise SystemExit('Initrd DP cold-start marker differs from the requested trial setting')
    disp_rm = getattr(args, 'nv_disp_rm', False)
    if ('nv-drm-completion-irq' in etc) != getattr(args, 'nv_drm_completion_irq', False):
        raise SystemExit('Initrd completion IRQ marker differs from the requested trial setting')
    if ('nv-drm-gart-l2cache' in etc) != getattr(args, 'nv_drm_gart_l2cache', False):
        raise SystemExit('Initrd GART L2 marker differs from requested setting')
    if ('nv-drm-compression' in etc) != getattr(args, 'nv_drm_compression', False):
        raise SystemExit('Initrd compression marker differs from requested setting')
    if ('nv-drm-bar1-pool' in etc) != getattr(args, 'nv_drm_bar1_pool', False):
        raise SystemExit('Initrd fixed BAR1 overflow marker differs from requested setting')
    if ('nv-disp-rm' in etc) != disp_rm:
        raise SystemExit('Initrd RM display marker must match the setting')
    drivers = subprocess.check_output(['mdir', '-b', '-i', str(initrd), '::/DRIVERS'], text=True).split()
    if sorted(d.rsplit('/', 1)[-1].lower() for d in drivers) != sorted(f'{d}.mod' for d in DRIVERS):
        raise SystemExit(f'Unexpected initrd drivers: {drivers}')
    require_keyless_image(initrd)

    staged = args.build_root / 'files'
    sources = {'EFI/BOOT/BOOTX64.EFI': loader, 'KERNEL/BROOK.ELF': kernel, 'INITRD.IMG': initrd}
    for name, src in sources.items():
        (staged / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, staged / name)
    config = loader_config(*args.display_max)
    (staged / 'BROOK.CFG').write_bytes(config)
    (staged / 'README.TXT').write_text(README)
    if (staged / 'KERNEL/BROOK.ELF').read_bytes()[:4] != b'\x7fELF' or \
            (staged / 'EFI/BOOT/BOOTX64.EFI').read_bytes()[:2] != b'MZ':
        raise SystemExit('Unexpected kernel or loader format')
    for name in NAMES:
        if name != 'SET.BIN':
            require_keyless_disk(staged / name)
    if compression:
        for name, kind, maximum in (('KERNEL/BROOK.ELF', KERNEL, 32 << 20),
                                    ('INITRD.IMG', INITRD, 128 << 20)):
            path = staged / name
            path.write_bytes(compress(path.read_bytes(), kind, compression, maximum))
    (staged / 'SET.BIN').write_bytes(stick_set((staged / 'KERNEL/BROOK.ELF').read_bytes(),
                                               (staged / 'INITRD.IMG').read_bytes(), payload_id))
    require_keyless_disk(staged / 'SET.BIN')
    files = {name: {'bytes': (staged / name).stat().st_size, 'sha256': sha(staged / name)} for name in NAMES}
    manifest = {
        'format': FORMAT, 'commit': commit, 'dirty': dirty, 'payload_id': payload_id,
        'assembly': assembly,
        'release_notes': release_notes,
        'build_time': int(time.time()), 'tag': args.payload_tag or '',
        'fat_label': FAT_LABEL, 'files': files,
        'kernel_options': KERNEL_FLAGS, 'loader_options': LOADER_FLAGS,
        'loader_config': config.decode(), 'init_rc': init_rc_bytes.decode(),
        'session': args.session, 'live_store': live if not args.usb_system else None,
        'usb_system': live if args.usb_system else None,
        'initrd': {'drivers': list(DRIVERS), 'etc': etc, 'markers': list(markers), 'shortcuts': shortcuts},
        'i219_stage': args.i219_stage,
        'i219_poll': args.i219_poll,
        'keyboard_layout': args.keyboard_layout,
        'timezone': args.timezone,
        'nv_gsp': {'verbs': bool(args.nv_gsp), 'firmware': nv_gsp_fw},
        **({'nv_glass': glass} if glass else {}),
        'helpers': helpers,
        'update_signer_public': signer_hex,
        'bridge_v3': {'operator_keys': len(keys), 'policy_sha256': hashlib.sha256(policy).hexdigest()},
        'hardware_scope': {
            'root': 'RAM initrd; /nix on BROOK_SYSTEM' if args.usb_system else 'RAM initrd',
            'storage': 'AHCI unbound (no selectors), no NVMe driver, USB mass storage read-only (EROFS in xhci) '
                       'except a write window over the boot-stick partition during a signed authenticated update, '
                       'built-in virtio-blk only exists in VMs'
                       + (', persistent writes restricted to BROOK_SYSTEM by its lease' if args.usb_system else ''),
            'firmware': 'no EFI variable writes, no firmware/flash access, no AML interpreter (uACPI off)',
            'pci_writes': 'every xHCI controller (BIOS handoff, controller reset, memory+bus-master enable, '
                          'MSI/MSI-X); the I219-V 8086:15b8 command register (memory, bus master, INTx off) '
                          'and its MAC/PHY registers once attached (never NVM/flash cycles); '
                          'virtio devices exist only in VMs',
            'cpu_msrs': 'volatile only: PAT, APIC, TSC_AUX, EPB 0/15->6 as Linux, MWAIT idle; reset on reboot',
            'inventory': 'read-only config reads (CF8 and MCFG ECAM mapped read-only); no BAR sizing',
            'display': 'firmware GOP framebuffer only',
        },
    }
    if args.nv_gsp:
        manifest['hardware_scope']['gsp'] = (
            ('bridge calls only (nv-gsp verbs, each GPU-writing verb at most once per boot): '
             if args.nv_gsp_no_autostart else
             'at desktop start GSP-RM boots (p4 keep-display) and the CE present path turns on, plus the '
             'bridge verbs (each GPU-writing verb at most once per boot): ') + 'GPU fn0 PCI command '
            'bus-master enable and GSP/SEC2 falcon registers (FWSEC from the card VBIOS, booter_unload from the '
            'pinned 570.144 set); PROM read-only; no VBIOS/flash writes, no clock/fan/voltage changes')
    if compression:
        manifest['boot_compression'] = {'codec': 'lz4', 'public_key': compression.verify_key.encode().hex()}
    staged_manifest = staged / 'manifest.json'
    staged_manifest.write_text(json.dumps(manifest, indent=2) + '\n')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    os.mkdir(args.output, 0o755)
    for item in staged.iterdir():
        item.rename(args.output / item.name)

    if args.image is not None:
        build_image(args.output, files, args.image)
    print(json.dumps(manifest, indent=2))


def build_image(files_dir, files, image):
    """GPT disk with one FAT32 ESP labelled BROOK_RTX, for QEMU (or dd by hand)."""
    mib = 1 << 20
    total = sum(row['bytes'] for row in files.values()) + (files_dir / 'manifest.json').stat().st_size
    # Three retained sets, one incoming staging copy and space to archive
    # the confirmed root before replacing it. Round up for FAT metadata.
    esp_bytes = max(64 * mib, ((total * 5 + 64 * mib + 32 * mib - 1) // (32 * mib)) * (32 * mib))
    image.parent.mkdir(parents=True, exist_ok=True)
    esp = image.with_suffix('.esp.tmp')
    with esp.open('xb') as f:
        f.truncate(esp_bytes)
    run(['mkfs.fat', '-F', '32', '-n', FAT_LABEL, esp])
    run(['mmd', '-i', esp, '::EFI', '::EFI/BOOT', '::KERNEL'])
    for name in [*NAMES, 'manifest.json']:
        run(['mcopy', '-i', esp, files_dir / name, '::/' + name])
        if fat_sha(esp, name) != sha(files_dir / name):
            raise SystemExit('FAT readback mismatch: ' + name)
    with image.open('xb') as f:
        f.truncate(esp_bytes + 2 * mib)
    run(['sfdisk', '--no-reread', '--no-tell-kernel', image],
        input=f'label: gpt\nunit: sectors\n\nstart=2048,size={esp_bytes // 512},type=U,name="BROOK_RTX"\n', text=True)
    with image.open('r+b') as dst, esp.open('rb') as src:
        dst.seek(mib)
        shutil.copyfileobj(src, dst)
    esp.unlink()
    for name in NAMES:
        if fat_sha(image, name, mib) != files[name]['sha256']:
            raise SystemExit('Raw image readback mismatch: ' + name)
    (image.parent / (image.name + '.sha256')).write_text(f'{sha(image)}  {image.name}\n')


def nv_bar1_pool_marker(programs, max_bo_kib=None):
    if any(not name or name == '1' or name.startswith('max-bo-kib=') or any(
            not 32 <= ord(char) <= 126 or char in '/\\' for char in name) for name in programs):
        raise ValueError('BAR1 program names must be executable basenames in printable ASCII')
    marker = ''.join(name + '\n' for name in programs).encode('ascii')
    if max_bo_kib is not None:
        if not 64 <= max_bo_kib <= 49152:
            raise ValueError('--nv-drm-bar1-max-bo-kib must be 64 through 49152')
        marker += f'max-bo-kib={max_bo_kib}\n'.encode('ascii')
    if len(marker) > 512:
        raise ValueError('BAR1 pool marker exceeds 512 bytes')
    return marker


def parse_args(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--output', type=Path, required=True, help='new file-set directory')
    p.add_argument('--build-root', type=Path, required=True, help='new private build directory')
    p.add_argument('--operators', type=Path, required=True, help='operator public key file (one hex key per line)')
    p.add_argument('--update-signer', type=Path, required=True,
                   help='file with the boot-stick update Ed25519 public key (hex); see scripts/rtx_smoke_update.py signer-public')
    p.add_argument('--payload-tag', help='suffix for the payload ID (a trivially different set for update tests)')
    p.add_argument('--release-notes', type=Path, metavar='FILE',
                   help='UTF-8 title and bullet lines for the build popup, up to 4096 bytes')
    p.add_argument('--image', type=Path, help='also write a raw GPT/FAT32 disk image here')
    p.add_argument('--i219-stage', choices=sorted(I219_STAGES), default='probe',
                   help='I219-V bring-up stage at boot (default probe: read-only)')
    p.add_argument('--i219-poll', action='store_true',
                   help='keep an attached I219-V in polling mode for comparison or recovery')
    p.add_argument('--display-max', default='1920x1080', metavar='WxH',
                   help='GOP mode cap in BROOK.CFG (kernel supports up to 4096x2160); outside PREV/ fallback')
    p.add_argument('--allow-dirty', action='store_true')
    p.add_argument('--ia32-wow64', action='store_true',
                   help='enable the mixed-mode IA-32 entry path used by Wine WoW64')
    p.add_argument('--desktop-profile', choices=('ian-rtx',),
                   help="deployment preset for Ian's RTX desktop")
    p.add_argument('--timezone', metavar='IANA_ZONE',
                   help='desktop time zone (defaults to BROOK_TIMEZONE, then the deployment preset or Etc/UTC)')
    p.add_argument('--keyboard-layout', choices=('gb', 'us'), default='gb')
    p.add_argument('--boot-compression-seed', type=Path,
                   help='sign and enable LZ4 boot payloads with a private 32-byte Ed25519 seed')
    p.add_argument('--restart-prompt-seconds', type=int, choices=range(1, 601), metavar='1..600')
    p.add_argument('--tcp-markers', action='store_true',
                   help='/etc markers for the experimental windowed TCP sender (async send + adaptive 16-slot flight)')
    p.add_argument('--nv-glass', action='store_true',
                   help='opt into the RTX Glass renderer; CPU composition is the default')
    p.add_argument('--nv-glass-source', action='store_true',
                   help='opt into fenced LINEAR GART client sources for Glass')
    p.add_argument('--nv-glass-modifiers', action='store_true',
                   help='with --nv-glass-source: offer NVIDIA block-linear modifiers and the real GPU device to '
                        'Wayland clients, so their swapchain images are sampled in place by Glass')
    p.add_argument('--nv-glass-vram-source', action='store_true',
                   help='with --nv-glass-source: also admit LINEAR VRAM client buffers (no CPU fallback yet)')
    p.add_argument('--nv-glass-no-blur', action='store_true',
                   help='disable backdrop blur for a matched RTX Glass timing control')
    p.add_argument("--lock-watch", action="store_true",
                   help="record long kernel lock holds and acquisition stacks during a diagnostic trial")
    p.add_argument('--nv-glass-import-cache-default', action='store_true',
                   help='default to retained NVIDIA Glass GPU imports in this set')
    p.add_argument('--nv-glass-priority', action='store_true',
                   help='try high interleave and a short slice for authenticated RTX Glass rendering')
    p.add_argument('--nv-glass-icd', type=Path, metavar='NVK_ICD_JSON',
                   help='exact Mesa NVK ICD in the /nix store on BROOK_SYSTEM, required by --nv-glass')
    p.add_argument('--brook-notifications', action='store_true',
                   help='trial stacked Clearwater notifications and the history tray')
    p.add_argument('--brook-xsmp', action='store_true',
                   help='enable the restartable local XSMP manager in an updated desktop profile')
    p.add_argument('--nv-dp-link-watch', action='store_true',
                   help='observe both DP links and EDID on the qualified RTX board; disable experimental dp-idle')
    p.add_argument('--nv-dp-reconnect', action='store_true',
                   help='trial RM-assisted recovery of both previously trained RTX DP links')
    p.add_argument('--nv-dp-cold-start', action='store_true',
                   help='trial TU104 DisplayPort modeset after a no-GOP boot (signed initrd opt-in)')
    p.add_argument('--session-lock', action='store_true',
                   help='enable the opt-in kernel session lock and its display fences')
    p.add_argument('--session-lock-record', type=Path, metavar='VERIFIER',
                   help='password verifier for --session-lock (see make_session_lock_record.py)')
    p.add_argument('--nv-display', action='store_true',
                   help='desktop image: /etc/nv-display = 1 (RTX head-0 flip presentation at desktop start)')
    p.add_argument('--nv-disp-usage-bounds', action='store_true',
                   help='with --nv-display: /etc/nv-disp-usage-bounds (trial: head-1 window usage bounds at the '
                        'active width and HEAD_SET_MIN_FRAME_IDLE, as NVIDIA modeset programs them)')
    p.add_argument('--nv-disp-rm', action='store_true',
                   help='with --nv-display --nv-gsp: /etc/nv-disp-rm (phase 0 of the RM-owned display: no direct '
                        'bring-up, the firmware picture stays, GSP-RM boots keep-display, `nv-disp rm` spike verbs)')
    p.add_argument('--no-nv-disp-underflow', action='store_true',
                   help='with --nv-display: /etc/nv-disp-underflow-off (no automatic underflow mode RED or 5 s latch '
                        'poll; the `nv-disp underflow` verbs still work)')
    p.add_argument('--panic-ingest-url-file', type=Path,
                   default=Path('/data/Programming/Brook/shared/dell/panic-ingest-url'),
                   help='file holding the panic scanner URL for the panic QR (same as the Dell build); '
                        'BROOK_PANIC_INGEST_URL overrides; missing file keeps the built-in default')
    p.add_argument('--session', choices=('kconsole', 'desktop'), default='kconsole',
                   help='desktop with a persistent USB system or a fallback live store')
    p.add_argument('--live-store', type=Path, metavar='STORE_MANIFEST',
                   help='store-manifest.json from build_rtx_live_store.py')
    p.add_argument('--usb-system', type=Path, metavar='SSD_SYSTEM_JSON',
                   help='desktop image: boot /nix persistently from the SSD BROOK_SYSTEM partition described by '
                        'write-brook-ssd-system.sh\'s ssd-system.json (writes /etc/usb-system, not /etc/live-store)')
    p.add_argument('--profile-plan', type=Path, help='signed selected profile plan directory for --usb-system')
    p.add_argument('--profile-plan-public-key', type=Path, help='Ed25519 public key admitted by the USB set')
    p.add_argument('--ext2-stream-io', action='store_true',
                   help='enable sequential readahead and cache retention on BROOK_SYSTEM')
    p.add_argument('--usb-uas', action='store_true', help='try tagged USB Attached SCSI in SuperSpeed')
    p.add_argument('--volume-encryption', action='store_true',
                   help='image default volume-encryption=on (/etc/volume-encryption; no boot-partition staging)')
    p.add_argument('--brkvol-trim', metavar="'dry-run|run [MIN_MIB [MAX_MIB]]'",
                   help='discard free space of the loader-unlocked BRKVOL volume before it mounts')
    p.add_argument('--usb-uas-fixture', action='store_true', help='permit QEMU UAS-only boot fixture discovery')
    p.add_argument('--usb-bot', choices=('default', 'legacy', 'pipeline'), default='default',
                   help='USB system BOT test mode: legacy 64 KiB or experimental read data/status pipelining')
    p.add_argument('--usb-system-trim', metavar="'dry-run|run [MIN_MIB [MAX_MIB]]'",
                   help="scan clean ext2 free extents before mount; send UNMAP only with 'run'")
    p.add_argument('--steam-vk-icd', metavar='NVK_ICD_JSON',
                   help='with --nv-drm: /etc/steam-vk-icd, the /nix/store ICD JSON that brook-steam exports as '
                        'VK_DRIVER_FILES so pressure-vessel imports NVK into game containers')
    p.add_argument('--ext2-writeback-mib', type=int, choices=range(1, 17), metavar='1..16',
                   help='/etc/ext2-writeback-mib: ext2 write-behind queue size (coalesced writes; ~1 s at risk on power loss)')
    p.add_argument('--usb-system-force-fsck', action='store_true',
                   help='/etc/usb-system-force-fsck: e2fsck -p -f BROOK_SYSTEM at every boot of this set, even when clean')
    p.add_argument('--usb-system-no-fsck', action='store_true',
                   help='write /etc/usb-system-no-fsck: a not-clean BROOK_SYSTEM is refused, not repaired at boot')
    p.add_argument('--nv-gsp', action='store_true',
                   help='desktop image: BROOK_NV_GSP kernel and /etc/nv-gsp (GSP-RM verbs; boots GSP-RM + CE present at desktop start unless --nv-gsp-no-autostart)')
    p.add_argument('--usb-system-no-mount', action='store_true',
                   help='with --usb-system: identify the SSD but never mount BROOK_SYSTEM (bisect boots: a forced '
                        'hang cannot dirty the store; boot updates still allowed; desktop and lastlog stay off)')
    p.add_argument('--boot-bin', action='append', default=[], metavar='NAME=PATH',
                   help='test images: also ship PATH as /boot/bin/NAME (e.g. a static busybox for no-mount boots)')
    p.add_argument('--nv-gsp-no-bar1-identity', action='store_true', help='with --nv-display: keep-display P4, no BAR1 identity map (A/B)')
    p.add_argument('--waylandd', type=Path, metavar='BIN', help='run this waylandd from /boot/bin (its closure must be on the SSD)')
    p.add_argument('--xwm', type=Path, metavar='BIN', help='with --waylandd: run this brook-xwm from /boot/bin (its closure must be on the SSD)')
    p.add_argument('--waylandd-shm-damage', action='store_true',
                   help='try damage-only Wayland SHM redraws via /etc/waylandd-shm-damage')
    p.add_argument('--xwayland-input-trace', action='store_true',
                   help='/etc/xwayland-input-trace: waylandd logs key delivery, brook-xwm logs where X routes presses')
    p.add_argument('--waylandd-nv-dmabuf', action='store_true', help='with --nv-drm: /etc/waylandd-nv-dmabuf (renderD130 dmabuf import)')
    p.add_argument('--nv-drm-vas-invalidate', action='store_true',
                   help='keep the historical VAS-invalidate marker for older kernels')
    p.add_argument('--nv-drm-pages', choices=('4k', '64k', '2m'),
                   help='matched NVIDIA VRAM VM_BIND trial (choose 4k for the experiment control)')
    p.add_argument('--nv-drm-compression', action='store_true',
                   help='with --nv-drm-pages 64k or 2m: /etc/nv-drm-compression (TU10x colour/Z compression trial)')
    p.add_argument('--nv-gsp-headless-p4', action='store_true', help='with --nv-display: GSP-RM boots headless (A/B)')
    p.add_argument('--nv-gsp-no-ce-present', action='store_true', help='with --nv-gsp: autostart without CE present (A/B)')
    p.add_argument('--nv-gsp-primary', action='store_true', help='with --nv-gsp: SET_SYSTEM_INFO bIsPrimary=1 (A/B)')
    p.add_argument('--nv-gsp-swgen0-ack', action='store_true', help='with --nv-gsp: ack GSP SWGEN0 each drain (A/B)')
    p.add_argument('--nv-gsp-no-scrubber', action='store_true', help='with --nv-gsp: skip the TU10x GR scrubber channel (A/B)')
    p.add_argument('--nv-gsp-registry', action='append', default=[], metavar='KEY=VALUE',
                   help='with --nv-gsp: extra GSP-RM registry DWORD (repeatable), e.g. RMElpg=0')
    p.add_argument('--nv-drm', action='store_true',
                   help='with --nv-gsp: /etc/nv-drm (M5: /dev/dri/renderD130, the nouveau uAPI subset for Mesa NVK, '
                        'published once GSP-RM is up)')
    p.add_argument('--waylandd-xwayland-frame-min-us', type=int, default=None, metavar='US',
                   help='/etc/waylandd-xwayland-frame-min-us: minimum interval between Xwayland frame callbacks '
                        '(0..100000, default 15000 in waylandd; /nix/var/brook/waylandd-xwayland-frame-min-us or '
                        'BROOK_WAYLAND_XWAYLAND_FRAME_MIN_US override it)')
    p.add_argument('--nv-glass-settle-ms', type=int, default=0, metavar='MS',
                   help='with --nv-glass: /etc/nv-glass-settle-ms (trial: Glass waits MS ms, 1 to 200, after its '
                        'render fence before presenting; also settable at run time in /tmp/brook-nv-glass-settle-ms)')
    p.add_argument('--nv-drm-completion-irq', action='store_true',
                   help='with --nv-gsp --nv-drm: wake verified NVIDIA fence waits and allow the completion route probe')
    p.add_argument('--nv-drm-gpu-stats', action='store_true',
                   help='with --nv-drm: /etc/nv-drm-gpu-stats (debug: per-channel EXEC timing and occupancy, '
                        'read with the `nv-gsp gpu stats` verb)')
    p.add_argument('--nv-perf-hold', choices=('display', 'busy'),
                   help='with --nv-gsp --nv-drm: write the optional /etc/nv-perf-hold configuration (the hold renews a 60 s '
                        'PERF_BOOST every 20 s and is on by default in display mode = while a monitor is awake or a client '
                        'submits; busy = while clients or Glass are busy; read with `nv-gsp perf hold`)')
    p.add_argument('--nv-perf-hold-max-min', type=int, metavar='N',
                   help='with --nv-perf-hold: stop holding after N minutes of continuous hold (0 = unlimited, the default; 1-240)')
    p.add_argument('--no-nv-perf-hold', action='store_true',
                   help='with --nv-gsp --nv-drm: /etc/nv-perf-hold-off (no automatic PERF_BOOST hold; `nv-gsp perf hold on` still enables it)')
    p.add_argument('--nv-drm-gart-l2cache', action='store_true',
                   help='trial TU104 cached system-memory BOs with EXEC cache maintenance')
    p.add_argument('--nv-drm-bar1-vram', action='store_true',
                   help='opt in to strict CPU-visible local VRAM through the TU104 BAR1 identity map')
    p.add_argument('--nv-drm-bar1-pool', action='store_true',
                   help='use the static 186 MiB BAR1 pool with GART overflow when requested')
    p.add_argument('--nv-drm-bar1-program', action='append', default=[], metavar='BASENAME',
                   help='reserve the fixed pool for this executable basename, repeatable')
    p.add_argument('--nv-drm-bar1-max-bo-kib', type=int, metavar='N',
                   help='skip the fixed BAR1 pool for BOs larger than N KiB (64–49152)')
    p.add_argument('--nv-drm-bar1-aperture', action='store_true',
                   help='trial a 1 GiB CPU-visible VRAM heap with fault-driven BAR1 slots')
    p.add_argument('--nv-gsp-no-autostart', action='store_true',
                   help='with --nv-gsp: /etc/nv-gsp-no-autostart (no GSP-RM / CE present at boot; verbs only)')
    p.add_argument('--nv-gsp-firmware', type=Path, metavar='NIX_OUT',
                   help='nix/nv-gsp-firmware.nix output to carry in the signed initrd (/boot/nvgsp, /etc/nv-gsp-firmware)')
    p.add_argument('--nv-gsp-firmware-store', type=Path, metavar='STORE_MANIFEST',
                   help='store-manifest.json of a store built with --nv-gsp-firmware: /etc/nv-gsp-firmware names '
                        'the store copy (the store itself must be the one this set boots)')
    args = p.parse_args(argv)
    if args.brook_notifications and args.session != 'desktop':
        p.error('--brook-notifications requires --session desktop')
    if args.brook_xsmp and args.session != 'desktop':
        p.error('--brook-xsmp requires --session desktop')
    if args.nv_dp_cold_start:
        if not (args.nv_display and args.nv_gsp and args.session == 'desktop'):
            p.error('--nv-dp-cold-start requires --nv-display --nv-gsp --session desktop')
        if args.nv_disp_rm or args.nv_gsp_no_autostart or args.nv_gsp_headless_p4 or args.nv_gsp_no_ce_present:
            p.error('--nv-dp-cold-start requires direct display, GSP-RM autostart and CE present')
    if args.nv_dp_reconnect:
        if not args.nv_gsp or args.nv_gsp_no_autostart:
            p.error('--nv-dp-reconnect requires GSP-RM autostart')
        args.nv_dp_link_watch = True
    if args.nv_dp_link_watch and (not args.nv_display or args.session != 'desktop'):
        p.error('--nv-dp-link-watch requires --nv-display --session desktop')
    if args.session_lock_record is not None and not args.session_lock:
        p.error('--session-lock-record requires --session-lock')
    if args.session_lock and args.session != 'desktop':
        p.error('--session-lock requires --session desktop')
    if args.desktop_profile and args.session != 'desktop':
        p.error('--desktop-profile requires --session desktop')
    profile_timezone = 'Europe/London' if args.desktop_profile == 'ian-rtx' else 'Etc/UTC'
    if args.timezone is None:
        args.timezone = os.environ.get('BROOK_TIMEZONE') or profile_timezone
    if args.nv_drm_pages and not (args.nv_drm and args.nv_gsp and args.session == 'desktop'):
        p.error('--nv-drm-pages requires --session desktop --nv-gsp --nv-drm')
    if args.nv_drm_compression and args.nv_drm_pages not in ('64k', '2m'):
        p.error('--nv-drm-compression requires --nv-drm-pages 64k or 2m')
    if args.waylandd_xwayland_frame_min_us is not None and not 0 <= args.waylandd_xwayland_frame_min_us <= 100000:
        p.error('--waylandd-xwayland-frame-min-us must be 0..100000')
    if args.nv_glass_settle_ms and not (args.nv_glass and 1 <= args.nv_glass_settle_ms <= 200):
        p.error('--nv-glass-settle-ms requires --nv-glass and a value from 1 to 200')
    if args.nv_drm_completion_irq and not (args.nv_drm and args.nv_gsp):
        p.error('--nv-drm-completion-irq requires --nv-gsp --nv-drm')
    if args.nv_drm_gpu_stats and not (args.nv_drm and args.nv_gsp):
        p.error('--nv-drm-gpu-stats requires --nv-gsp --nv-drm')
    if (args.nv_perf_hold or args.no_nv_perf_hold) and not (args.nv_drm and args.nv_gsp):
        p.error('--nv-perf-hold and --no-nv-perf-hold require --nv-gsp --nv-drm')
    if args.nv_perf_hold and args.no_nv_perf_hold:
        p.error('--nv-perf-hold and --no-nv-perf-hold are mutually exclusive')
    if args.nv_perf_hold_max_min is not None and (not args.nv_perf_hold or not 0 <= args.nv_perf_hold_max_min <= 240):
        p.error('--nv-perf-hold-max-min requires --nv-perf-hold and 0 (unlimited) to 240 minutes')
    if args.nv_disp_usage_bounds and not args.nv_display:
        p.error('--nv-disp-usage-bounds requires --nv-display')
    if args.nv_disp_rm:
        if not (args.nv_display and args.nv_gsp and args.session == 'desktop'):
            p.error('--nv-disp-rm requires --nv-display --nv-gsp --session desktop')
        if (args.nv_gsp_no_autostart or args.nv_gsp_headless_p4 or args.nv_gsp_no_bar1_identity
                or args.nv_dp_link_watch or args.nv_disp_usage_bounds):
            p.error('--nv-disp-rm needs GSP autostart with the BAR1 identity map and no direct-path trials '
                    '(link watch, DP reconnect, usage bounds)')
    if args.no_nv_disp_underflow and not args.nv_display:
        p.error('--no-nv-disp-underflow requires --nv-display')
    if args.nv_glass_modifiers and not args.nv_glass_source:
        p.error('--nv-glass-modifiers requires --nv-glass-source')
    if args.nv_glass_vram_source and not args.nv_glass_source:
        p.error('--nv-glass-vram-source requires --nv-glass-source')
    if args.nv_glass_source and not args.nv_glass:
        p.error('--nv-glass-source requires --nv-glass')
    if args.nv_glass_no_blur and not args.nv_glass:
        p.error('--nv-glass-no-blur requires --nv-glass')
    if args.nv_glass_import_cache_default and not args.nv_glass:
        p.error('--nv-glass-import-cache-default requires --nv-glass')
    if args.nv_glass_priority and not args.nv_glass:
        p.error('--nv-glass-priority requires --nv-glass')
    if args.nv_drm_gart_l2cache and not args.nv_drm:
        p.error('--nv-drm-gart-l2cache requires --nv-drm')
    if args.nv_drm_bar1_max_bo_kib is not None and not args.nv_drm_bar1_pool:
        p.error('--nv-drm-bar1-max-bo-kib requires --nv-drm-bar1-pool')
    if args.nv_drm_bar1_program and not args.nv_drm_bar1_pool:
        p.error('--nv-drm-bar1-program requires --nv-drm-bar1-pool')
    if args.nv_drm_bar1_pool:
        try:
            nv_bar1_pool_marker(args.nv_drm_bar1_program, args.nv_drm_bar1_max_bo_kib)
        except ValueError as error:
            p.error(str(error))
    if args.nv_drm_bar1_pool and (args.nv_drm_bar1_vram or args.nv_drm_bar1_aperture or args.nv_disp_rm):
        p.error('--nv-drm-bar1-pool conflicts with the strict or fault-driven BAR1 options and RM display')
    if args.nv_drm_bar1_aperture and not args.nv_drm_bar1_vram:
        p.error('--nv-drm-bar1-aperture requires --nv-drm-bar1-vram')
    if (args.nv_drm_bar1_vram or args.nv_drm_bar1_pool) and (
            not (args.session == 'desktop' and args.nv_display and args.nv_gsp and args.nv_drm)
            or args.nv_gsp_no_autostart or args.nv_gsp_no_bar1_identity or args.nv_gsp_headless_p4
            or (args.nv_drm_bar1_pool and args.nv_gsp_no_ce_present)):
        flag = '--nv-drm-bar1-pool' if args.nv_drm_bar1_pool else '--nv-drm-bar1-vram'
        p.error(f'{flag} requires desktop NV display, GSP autostart, renderD130 and BAR1 identity')
    if args.nv_glass != bool(args.nv_glass_icd):
        p.error('--nv-glass and --nv-glass-icd must be used together')
    if args.nv_glass:
        if (not (args.session == 'desktop' and args.nv_display and args.nv_gsp and args.nv_drm
                 and args.waylandd_nv_dmabuf and args.waylandd)
                or args.nv_gsp_no_autostart or args.nv_gsp_no_ce_present
                or args.nv_gsp_no_bar1_identity or args.usb_system_no_mount):
            p.error('--nv-glass requires the desktop, an NV DMA-BUF Waylandd, NV display, '
                    'GSP autostart, BAR1 identity and CE present')
        try:
            nv_glass_icd(args.nv_glass_icd)
        except ValueError as error:
            p.error(str(error))
    if args.nv_gsp_firmware and args.nv_gsp_firmware_store:
        p.error('--nv-gsp-firmware and --nv-gsp-firmware-store are alternatives')
    if args.nv_gsp_firmware_store and not args.nv_gsp:
        p.error('--nv-gsp-firmware-store needs --nv-gsp')
    if args.nv_gsp_firmware and not (args.nv_gsp and args.session == 'desktop'):
        p.error('--nv-gsp-firmware needs --nv-gsp and --session desktop')
    if args.steam_vk_icd and not (args.nv_drm and args.steam_vk_icd.startswith('/nix/store/')
                                  and args.steam_vk_icd.endswith('.json') and Path(args.steam_vk_icd).is_file()):
        p.error('--steam-vk-icd needs --nv-drm and an existing /nix/store/.../*.json ICD')
    if args.nv_gsp and args.session != 'desktop':
        p.error('--nv-gsp needs --session desktop')
    if args.usb_system:
        if args.session != 'desktop' or not args.profile_plan or not args.profile_plan_public_key or args.live_store:
            p.error('--usb-system needs --session desktop, --profile-plan and --profile-plan-public-key')
    elif args.profile_plan or args.profile_plan_public_key:
        p.error('Profile plans require --usb-system')
    if args.usb_uas_fixture and not args.usb_uas:
        p.error("--usb-uas-fixture needs --usb-uas")
    if args.ext2_stream_io and not args.usb_system:
        p.error("--ext2-stream-io needs --usb-system")
    if args.usb_uas and not args.usb_system:
        p.error("--usb-uas needs --usb-system")
    if args.usb_bot != "default" and not args.usb_system:
        p.error("--usb-bot needs --usb-system")
    if args.usb_system_no_fsck and not args.usb_system:
        p.error("--usb-system-no-fsck needs --usb-system")
    if (args.volume_encryption or args.brkvol_trim) and not args.usb_system:
        p.error("--volume-encryption and --brkvol-trim need --usb-system")
    if args.brkvol_trim and not re.fullmatch(r'(dry-run|run)( [0-9]+){0,2}', args.brkvol_trim):
        p.error("--brkvol-trim needs 'dry-run' or 'run' with optional MiB limits")
    if args.usb_system_trim and (not args.usb_system or not re.fullmatch(
            r'(dry-run|run)( [0-9]+){0,2}', args.usb_system_trim)):
        p.error("--usb-system-trim needs --usb-system and 'dry-run' or 'run' with optional MiB limits")

    match = re.fullmatch(r'(\d{3,4})x(\d{3,4})', args.display_max)
    if not match or int(match[1]) > 4096 or int(match[2]) > 2160:
        p.error('--display-max: WxH up to 4096x2160')
    args.display_max = (int(match[1]), int(match[2]))
    args.output = args.output.absolute()
    args.build_root = args.build_root.absolute()
    args.image = args.image.absolute() if args.image else None
    args.nv_gsp_firmware = args.nv_gsp_firmware.resolve() if args.nv_gsp_firmware else None
    if args.usb_system_trim and args.usb_system_trim.split()[0] == "run":
        fields = args.usb_system_trim.split()
        if len(fields) != 3 or not 0 < int(fields[1]) <= int(fields[2]) <= 524288:
            p.error("--usb-system-trim run requires positive MIN_MIB and MAX_MIB")
    return args


def main():
    build(parse_args())


if __name__ == '__main__':
    main()
