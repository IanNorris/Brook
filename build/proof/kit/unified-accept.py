#!/usr/bin/env python3
"""Installer, PS/2, shutdown and Recovery acceptance for one disposable unified Dell disk.

Adapted from the d7880da5 accept.py. The variant (fixture by default, or production) supplies
PLAN.json, release.pub and media/RELEASE-MEDIA.json. Evidence directories live directly under
EVIDENCE. Installer source is dc4469ee (remote debugging intent, --remote-debugging off).
"""
import argparse
import contextlib
import fcntl
import hashlib
import json
from pathlib import Path
import os
import re
import shutil
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
TOP = HERE.parent
VARIANT = TOP / ("variant-" + os.environ.get("BROOK_UNIFIED_VARIANT", "fixture"))
INBOX = TOP / "kvm"  # evidence root (named INBOX to keep the original checks)
RELEASE_ROOTS = (Path("/data/Programming/Codex/Brook/build/brook-inbox"), VARIANT)
ROOT = Path("/data/Programming/Codex/Brook")
INSTALLER = ROOT / "build/dell-install-remote-debug-intent"
D788_KIT = ROOT / "build/brook-inbox/dell-production-shutdown-drain-d7880da5"
OLD_DESKTOP = ROOT / "build/brook-inbox/dell-writable-shadow-0634b44d/input"
PUBLIC_KEY = VARIANT / "release.pub"
MEDIA_DIR = VARIANT / "media"
RELEASE_RECEIPT = MEDIA_DIR / "RELEASE-MEDIA.json"
PLAN = json.loads((VARIANT / "PLAN.json").read_text())
EFI = PLAN["efi_sha256"]
INSTALLER_COMMIT = "dc4469ee0b436ebce78fc9de8b3fb1e86a3bb640"
KERNEL = PLAN["kernel_sha256"]
KEY = PLAN["public_key_sha256"]
RAW_INITRD = PLAN["initrd_raw_sha256"]
ISO = TOP / "rescue-iso/result/iso/nixos-minimal-26.05pre-git-x86_64-linux.iso"
ISO_SHA = "4c12ad2790c2811dbaabaae6e1c2158ec86896e198b890d712c265460910f82b"
ELF_CHECK = "1959e830c4f4636c80cea085dd4b76a89701b2c064e1c77f91ea66962a7a3944"
GIB = 1024**3
FICLONERANGE = 0x4020940D
sys.path[:0] = [str(INSTALLER / "scripts"), str(D788_KIT)]
from boot_compression import INITRD, expand
from rescue_console import rescue_install
from plan_dell_generic_qemu import disk_snapshot, firmware_paths, qemu_command
from signed_boot_pair import INITRD_MAX, NORMAL, RECOVERY, verify_manifest
from verify_dell_install_release import verify_fallback_efi, verify_initrd

SIGNED_A = b"Brook signed slot A: verified"
SIGNED_RECOVERY = b"Brook signed slot Recovery: verified"
CHECK = b"generic-storage: running pinned e2fsck -f -n before /nix mount"
CHECK_OK = b"generic-storage: checker completion code=1 status=0 closed=1"
WRITABLE = b"generic-storage: checked /nix ready writable; home bound"
MACHINE_ID = b"generic-startup: installed machine ID ready for session D-Bus"
INIT = b"SHELL: executing script '/nix/boot/INIT.RC'"
SHELL = b"CLEARWATER_SHELL_READY pid="
FINISHED = b"generic-startup: checked desktop script completed status=0"
LOCAL_CONFIRM = b"WM: launcher shutdown confirmed"
REC_XHCI = b"generic-startup: loading NIC-free Recovery xHCI"
REC_RO = b"generic-storage: read-only snapshot published"
REC_SCHED = b"processes queued, starting scheduler"
BRIDGE_LOCAL = re.compile(rb"(?m)^BRIDGE_V3_LOCAL build=\S+ boot_id=[0-9a-f]{32} operators=(\d+) ready=(\d+)\r?$")
PAIRING_ERRORS = (b"debug-pairing: checked worker unavailable", b"debug-pairing: checked worker must be static",
                  b"debug-pairing: cannot create checked worker")
AUX = re.compile(rb"(?m)^MOUSE: negotiated protocol id=(\d+) \((\d+)-byte packets\)\r?$")
PHASE = re.compile(rb"shutdown: request=(d{16}[0-9a-f]{16}) phase=(cleanup|syncing|ready|committing) result=0\r?$", re.M)
POWER_OFF = re.compile(rb"(?m)^power: \d+ quiesce hooks? ran before power-off\r?$")
HASH = re.compile(r"[0-9a-f]{64}")


def read_regular(path):
    path = Path(path)
    if (not path.is_absolute() or not stat.S_ISREG(path.lstat().st_mode) or
            path.resolve() != path or path.is_relative_to("/dev") or
            any(c in str(path) for c in ',\r\n"')):
        raise ValueError("expected an ordinary absolute fixture path")
    return path


def digest(data):
    return hashlib.sha256(data).hexdigest()


def file_digest(path):
    with read_regular(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def read_json(path):
    return json.loads(read_regular(path).read_text())


def write_json(path, record):
    with path.open("x") as out:
        json.dump(record, out, indent=2)
        out.write("\n")


def child_dir(path, prefix, *, fresh=False):
    if (path.parent != INBOX or not path.name.startswith(prefix) or
            not re.fullmatch(r"[a-zA-Z0-9._-]+", path.name)):
        raise ValueError(f"choose a direct {prefix} directory under {INBOX}")
    if fresh:
        path.mkdir(mode=0o700)
    if path.is_symlink() or path.resolve() != path or not path.is_dir():
        raise ValueError("expected a private ordinary evidence directory")
    return path


def trusted_public():
    data = read_regular(PUBLIC_KEY).read_bytes()
    if len(data) != 32 or digest(data) != KEY:
        raise ValueError("variant public pin differs")
    return data


def check_source():
    actual = subprocess.check_output(["git", "-C", str(INSTALLER), "rev-parse", "HEAD"], text=True).strip()
    status = subprocess.check_output(["git", "-C", str(INSTALLER), "status", "--porcelain",
                                     "--untracked-files=no"], text=True)
    if actual != INSTALLER_COMMIT or status:
        raise ValueError("installer worktree does not match the approved source")


def release_schema(receipt):
    if (receipt.get("kernel_sha256") != KERNEL or receipt.get("public_key_sha256") != KEY or
            receipt.get("installer_commit") != INSTALLER_COMMIT or receipt.get("variant") != PLAN["variant"]):
        raise ValueError("release receipt does not bind the planned kernel, key, installer and variant")
    if receipt.get("efi_sha256") != EFI:
        raise ValueError("release receipt does not bind the planned EFI")
    for field in ("initrd_sha256", "inventory_sha256"):
        if not isinstance(receipt.get(field), str) or not HASH.fullmatch(receipt[field]):
            raise ValueError("release receipt is missing a verified SHA-256: " + field)
    layers = receipt.get("layers")
    if not isinstance(layers, list) or not 1 <= len(layers) <= 4:
        raise ValueError("expected a bounded whole release backing chain")
    if any(not isinstance(layer, dict) or set(layer) != {"path", "format", "sha256"} or
           layer["format"] not in ("qcow2", "raw") or not isinstance(layer["sha256"], str) or
           not HASH.fullmatch(layer["sha256"]) or not isinstance(layer["path"], str) for layer in layers):
        raise ValueError("invalid release layer description")
    if (layers[0]["path"] != str(MEDIA_DIR / "BROOKREL.qcow2") or
            layers[0]["path"] != receipt.get("media") or layers[0]["format"] != "qcow2" or
            len({x["path"] for x in layers}) != len(layers) or any(x["format"] == "raw" for x in layers[:-1])):
        raise ValueError("release top or backing order differs")
    return layers


def verify_release_media(receipt):
    layers = release_schema(receipt)
    for layer in layers:
        path = read_regular(layer["path"])
        if not any(path.is_relative_to(r) for r in RELEASE_ROOTS) or file_digest(path) != layer["sha256"]:
            raise ValueError("release medium layer differs from its attestation")
    top = read_regular(receipt["media"])
    chain = json.loads(subprocess.check_output(["qemu-img", "info", "--backing-chain", "--output=json", top], text=True))
    if len(chain) != len(layers):
        raise ValueError("QEMU sees a different number of layers")
    for i, (observed, layer) in enumerate(zip(chain, layers)):
        next_path = layers[i+1]["path"] if i+1 < len(layers) else None
        features = observed.get("format-specific", {}).get("data", {})
        if (observed["filename"] != layer["path"] or observed["format"] != layer["format"] or
                observed.get("full-backing-filename") != next_path or observed.get("encrypted") or
                features.get("data-file") or observed["virtual-size"] != chain[0]["virtual-size"]):
            raise ValueError("QEMU release topology differs from the attestation")
    return top


def require_kvm(work, min_space=9 * GIB):
    kvm = Path("/dev/kvm")
    if not stat.S_ISCHR(kvm.stat().st_mode):
        raise ValueError("KVM is required")
    fd = os.open(kvm, os.O_RDWR | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        if fcntl.ioctl(fd, 0xAE00, 0) != 12:
            raise ValueError("KVM version differs")
    finally:
        os.close(fd)
    available = re.search(r"^MemAvailable:\s+(\d+) kB$", Path("/proc/meminfo").read_text(), re.M)
    if not available or int(available[1]) < 8 * 1024**2:
        raise ValueError("requires 8 GiB of host MemAvailable")
    if shutil.disk_usage(work).free < min_space:
        raise ValueError(f"requires {min_space // GIB} GiB free for this arm")


def installed_snapshot(image, release, key):
    disk = disk_snapshot(image, "production")
    if disk["bytes"] != 8 * GIB or disk["loader_sha256"] != release["efi_sha256"]:
        raise ValueError("unexpected installed disk or EFI digest")
    table = json.loads(subprocess.check_output(["sfdisk", "--json", image], text=True))["partitiontable"]
    esp, data = table["partitions"]
    sector = table["sectorsize"]

    def read(name):
        return subprocess.check_output(["mtype", "-i", f"{image}@@{esp['start'] * sector}", "::/" + name])

    efi = read("EFI/BOOT/BOOTX64.EFI")
    verify_fallback_efi(efi)
    if key not in efi or digest(efi) != release["efi_sha256"]:
        raise ValueError("validated fallback EFI does not embed the variant pin")
    config = read("BROOK.CFG").decode("ascii")
    for role, part in (("esp", esp), ("data", data)):
        if config.splitlines().count(f"{role}=partuuid:{part['uuid'].lower()}") != 1:
            raise ValueError("configuration differs from the trusted GPT enumeration")
    if ("[operators]" in config or "\n[slots]\nconfirmed=A\n" not in config or
            re.search(r"(?m)^\s*(trial|previous|trial-id)\s*=", config)):
        raise ValueError("acceptance requires local-only confirmed A")
    journal = read("BROOK/STATE/TRIAL.BIN")
    if journal != bytes(1024):
        raise ValueError("the fresh confirmed install must have two blank trial banks")
    inventory = read("BROOK/INSTALL.INV")
    if digest(inventory) != release["inventory_sha256"]:
        raise ValueError("installed inventory differs from the signed release receipt")
    for directory, role in (("SLOTS/A", NORMAL), ("SLOTS/B", NORMAL), ("RECOVERY", RECOVERY)):
        path = "BROOK/" + directory
        manifest = verify_manifest(read(path + "/PAIR.SIG"), key, role)
        manifest.verify_inventory(inventory if role == NORMAL else None)
        code, capsule = read(path + "/KERNEL.ELF"), read(path + "/INITRD.IMG")
        manifest.verify_payloads(code, capsule)
        if (digest(code) != KERNEL or digest(capsule) != release["initrd_sha256"] or
                not manifest.initrd_is_compressed):
            raise ValueError("different installed payload in " + directory)
        raw = expand(capsule, INITRD, key, INITRD_MAX)
        if digest(raw) != RAW_INITRD:
            raise ValueError("installed capsule differs from the planned default")
        verify_initrd(raw, profile="default")
    lengths = [[int(p["start"]) * sector, int(p["size"]) * sector] for p in (esp, data)]
    return {**disk, "config_sha256": digest(config.encode("ascii")), "trial_sha256": digest(journal),
            "inventory_sha256": digest(inventory), "extents": lengths}


def make_tools(work, key):
    tools = work / "installer-tools"
    paths = ("scripts/install_dell_linux.py", "scripts/dell_install.py", "scripts/dell_linux_install_contract.py",
             "scripts/verify_dell_install_release.py", "scripts/build_dell_generic_initrd.py",
             "scripts/signed_boot_pair.py", "scripts/boot_compression.py", "scripts/pack_ssd_install_source.py",
             "scripts/boot_module_requirements.py", "scripts/bridge_keyless_image.py",
             "scripts/prepare_hardware_store.py", "scripts/ext2_image_export.py",
             "scripts/collect_desktop_entries.py", "scripts/selected_launchers.py",
             "tools/nix-install/stage_launchers.py")
    git = ["git", "-C", str(INSTALLER)]
    modes = {}
    for item in subprocess.check_output(
            [*git, "ls-tree", "-r", "-z", INSTALLER_COMMIT, "--", *paths]).split(b"\0"):
        if not item:
            continue
        metadata, name = item.decode("ascii").split("\t")
        mode, kind, _ = metadata.split()
        if kind != "blob" or mode not in ("100644", "100755") or name in modes:
            raise ValueError("unexpected pinned installer source mode: " + name)
        modes[name] = int(mode[-3:], 8)
    if set(modes) != set(paths) or modes["scripts/verify_dell_install_release.py"] != 0o755:
        raise ValueError("pinned installer source lacks its executable verifier")
    for name in paths:
        path = tools / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(subprocess.check_output([*git, "show", INSTALLER_COMMIT + ":" + name]))
        path.chmod(modes[name])
    checker = OLD_DESKTOP / "scripts/update-elf-check"
    if file_digest(checker) != ELF_CHECK:
        raise ValueError("trusted ELF verifier changed")
    shutil.copyfile(checker, tools / "scripts/update-elf-check")
    (tools / "scripts/update-elf-check").chmod(0o755)
    (tools / "production-release.pub").write_bytes(key)
    (tools / "release-public.sha256").write_text(KEY + "\n")
    shutil.copyfile(HERE / "install-unified.sh", tools / "install-fixture.sh")
    image = work / "tools.ext2"
    with image.open("xb") as file:
        file.truncate(16 * 1024**2)
    subprocess.run(["mkfs.ext2", "-q", "-F", "-L", "BROOKTOOLS", "-d", tools, image], check=True)
    return image


def install(receipt_path, work):
    key = trusted_public()
    check_source()
    release = read_json(receipt_path)
    medium = verify_release_media(release)
    require_kvm(work.parent)
    child_dir(work, "dell-prod-kvm-install-", fresh=True)
    iso = read_regular(ISO.resolve())
    if file_digest(iso) != ISO_SHA:
        raise ValueError("the rescue ISO differs from the rebuilt installer witness")
    fw, _ = firmware_paths()
    image = work / "installed.raw"
    rescue_install(iso, medium, image, fw.parent, work, generic_layout="production",
                   target_bytes=8 * GIB, verify_timeout=1200, copy_timeout=2400,
                   installer_tools=make_tools(work, key), media_format="qcow2")
    subprocess.run(["sfdisk", "--verify", image], check=True)
    state = installed_snapshot(image, release, key)
    verify_release_media(release)
    write_json(work / "receipt.json", {"state": "verified-unified-install", "release": release,
                "install_image": str(image), "installed": state, "fresh_sha256": file_digest(image),
                "release_receipt_sha256": file_digest(receipt_path)})


def checked_install(directory):
    child_dir(directory, "dell-prod-kvm-install-")
    receipt = read_json(directory / "receipt.json")
    image = read_regular(directory / "installed.raw")
    if receipt.get("state") != "verified-unified-install" or receipt.get("install_image") != str(image):
        raise ValueError("expected a verified disposable production install")
    release_schema(receipt["release"])
    if installed_snapshot(image, receipt["release"], trusted_public()) != receipt["installed"]:
        raise ValueError("installed GPT, trust or launch state differs from its receipt")
    return image, receipt

class Qmp:
    def __init__(self, path):
        self.path = path
        self.events = []
        self.sequence = 0

    def __enter__(self):
        stack = contextlib.ExitStack()
        self.socket = stack.enter_context(socket.socket(socket.AF_UNIX))
        try:
            self.socket.settimeout(10)
            self.socket.connect(str(self.path))
            self.stream = stack.enter_context(self.socket.makefile("rwb", buffering=0))
            if "QMP" not in self.read(time.monotonic() + 10):
                raise ValueError("missing QMP greeting")
            self.call("qmp_capabilities")
            self.stack = stack.pop_all()
            return self
        finally:
            stack.close()

    def __exit__(self, *exc):
        self.stack.close()

    def read(self, deadline):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("QMP response deadline reached")
        self.socket.settimeout(remaining)
        line = self.stream.readline(1024**2)
        if not line or not line.endswith(b"\n"):
            raise RuntimeError("QMP stream closed or malformed")
        return json.loads(line)

    def call(self, name, **arguments):
        self.sequence += 1
        request = {"execute": name, "arguments": arguments, "id": self.sequence}
        self.socket.sendall(json.dumps(request).encode() + b"\n")
        deadline = time.monotonic() + 10
        while True:
            reply = self.read(deadline)
            if "event" in reply:
                self.events.append(reply)
            elif reply.get("id") != self.sequence or "return" not in reply:
                raise RuntimeError(f"QMP refused {name}: {reply.get('error', {})}")
            else:
                return reply["return"]

    def key(self, *names):
        self.call("send-key", keys=[{"type": "qcode", "data": name} for name in names],
                  **{"hold-time": 60})

    def relative(self, x, y):
        self.call("input-send-event", events=[
            {"type": "rel", "data": {"axis": axis, "value": value}}
            for axis, value in (("x", x), ("y", y)) if value])

    def left(self, down):
        self.call("input-send-event", events=[{"type": "btn", "data": {"button": "left", "down": down}}])

    def screenshot(self, path):
        self.call("screendump", filename=str(path))
        if path.stat().st_size < 1024:
            raise ValueError("QMP did not save a usable frame")

    def guest_shutdown(self):
        deadline = time.monotonic() + 180
        while True:
            for event in self.events:
                if event.get("event") == "SHUTDOWN":
                    data = event.get("data", {})
                    if data.get("guest") is not True or data.get("reason") != "guest-shutdown":
                        raise RuntimeError("QEMU stopped for a reason other than guest power-off")
                    return event
            self.events.append(self.read(deadline))


def wait_serial(process, path, markers, timeout, after=0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        log = path.read_bytes() if path.exists() else b""
        if b"*** KERNEL PANIC ***" in log or b"CLEARWATER_SHELL_REJECT" in log:
            raise RuntimeError("guest panicked or shell registration was rejected")
        if all(marker in log[after:] for marker in markers):
            return log
        if process.poll() is not None:
            raise RuntimeError(f"guest exited early ({process.returncode})")
        time.sleep(.05)
    raise TimeoutError(f"missing serial markers {markers!r}")


def present_before(log, *markers):
    last = -1
    for marker in markers:
        position = log.find(marker)
        if position <= last:
            raise ValueError(f"missing or misordered serial marker {marker!r}")
        last = position


def normal_result(log, shutdown_start):
    present_before(log, SIGNED_A, CHECK, CHECK_OK, WRITABLE, MACHINE_ID, INIT)
    if SIGNED_RECOVERY in log or b"checked /nix ready read-only" in log:
        raise ValueError("boot did not keep the production normal writable path")
    for marker in (SHELL, FINISHED):
        present_before(log, INIT, marker)
    matches = AUX.findall(log)
    if len(matches) != 1 or matches[0] not in ((b"0", b"3"), (b"3", b"4"), (b"4", b"4")):
        raise ValueError("missing or unexpected PS/2 auxiliary negotiation")
    tail = log[shutdown_start:]
    if log[:shutdown_start].count(LOCAL_CONFIRM) or tail.count(LOCAL_CONFIRM) != 1:
        raise ValueError("missing unique native keyboard confirmation after the tested input")
    phases = PHASE.findall(tail)
    if (len({request for request, _ in phases}) != 1 or
            [phase for _, phase in phases] != [b"cleanup", b"syncing", b"ready", b"committing"] or
            b"phase=failed" in tail or b"forced power off" in tail):
        raise ValueError("checked shutdown stages did not complete on one desktop request")
    present_before(tail, LOCAL_CONFIRM, b" phase=syncing result=0",
                   b"shutdown: final sync vfs=0", b"shutdown: final sync ahci-direct=0",
                   b"shutdown: final sync writable-desktop=0",
                   b"shutdown: final sync generic checked data=0", b" phase=ready result=0",
                   b" phase=committing result=0")
    power = POWER_OFF.findall(tail)
    if len(power) != 1 or tail.index(power[0]) <= tail.index(b" phase=committing result=0"):
        raise ValueError("no final platform serial pre-power-off line")
    return [int(field) for field in matches[0]]


def ps2_mouse(qmp, process, serial, work):
    active = [mouse for mouse in qmp.call("query-mice") if mouse.get("current")]
    if (len(active) != 1 or active[0].get("absolute") is not False or
            "ps/2" not in active[0].get("name", "").lower()):
        raise RuntimeError("QEMU active pointing device is not the relative PS/2 mouse")

    def check_key(action):
        before = serial.stat().st_size
        qmp.key("meta_l")
        wait_serial(process, serial, (b"WM: shortcut Super launcher " + action,), 12, after=before)

    # Establish the app menu is closed and its keyboard state is observable.
    check_key(b"open")
    check_key(b"closed")
    qmp.screenshot(work / "before-ps2.ppm")
    # Walk to the bottom-left using bounded relative packets, then move into
    # the Apps button. No synthetic widget or absolute pointing device.
    for _ in range(48):
        qmp.relative(-112, 112)
        time.sleep(.025)
    qmp.relative(20, -12)
    time.sleep(.25)
    qmp.screenshot(work / "after-ps2-motion.ppm")
    qmp.left(True)
    time.sleep(.075)
    qmp.left(False)
    time.sleep(.35)
    qmp.screenshot(work / "after-ps2-click.ppm")
    # This closes only if the PS/2 click reached the real Apps button.
    check_key(b"closed")


@contextlib.contextmanager
def boot(image, work, *, recovery=False):
    firmware, template = firmware_paths()
    variables, serial = work / "vars.fd", work / "serial.log"
    shutil.copyfile(template, variables)
    if recovery:
        base = image
        image = work / "recovery.qcow2"
        subprocess.run(["qemu-img", "create", "-f", "qcow2", "-F", "raw", "-b", base, image], check=True)
    with tempfile.TemporaryDirectory(prefix="brook-prod-kvm-", dir="/tmp") as temp:
        qmp_path, monitor = Path(temp) / "qmp.sock", Path(temp) / "monitor.sock"
        argv = qemu_command(firmware, variables, image, serial, monitor)
        argv[argv.index("-accel") + 1] = "kvm"
        argv[argv.index("-cpu") + 1] = "host"
        argv[argv.index("-m") + 1] = "4096"
        fmt = "qcow2" if recovery else "raw"
        old_drive = f"if=none,id=disk,format=raw,snapshot=on,file={image}"
        argv[argv.index(old_drive)] = f"if=none,id=disk,format={fmt},file={image}"
        argv.extend(("-qmp", f"unix:{qmp_path},server=on,wait=off"))
        if "-fw_cfg" in argv or argv[argv.index("-nic") + 1] != "none":
            raise ValueError("unexpected override or networking in the production VM")
        write_json(work / "argv.json", argv)
        with (work / "qemu.log").open("xb") as errors:
            process = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=errors)
            try:
                until = time.monotonic() + 10
                while not qmp_path.is_socket():
                    if process.poll() is not None or time.monotonic() >= until:
                        raise RuntimeError("QMP socket did not appear")
                    time.sleep(.02)
                with Qmp(qmp_path) as qmp:
                    yield process, qmp, serial
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=5)


def normal(directory, work):
    image, proof = checked_install(directory)
    if file_digest(image) != proof["fresh_sha256"]:
        raise ValueError("normal boot requires the exact fresh, unbooted disposable install")
    require_kvm(work.parent, min_space=GIB)
    child_dir(work, "dell-prod-kvm-normal-", fresh=True)
    with boot(image, work) as (process, qmp, serial):
        wait_serial(process, serial, (SIGNED_A, CHECK_OK, WRITABLE, MACHINE_ID, INIT, SHELL, FINISHED,
                                      b"MOUSE: PS/2 mouse ready", b"poweroff=acpi-s5"), 300)
        ps2_mouse(qmp, process, serial, work)
        before = serial.stat().st_size
        qmp.key("ctrl", "alt", "delete")
        time.sleep(.7)  # local-only prompt's settle interval is 400 ms
        qmp.screenshot(work / "keyboard-shutdown-prompt.ppm")
        qmp.key("tab")
        time.sleep(.2)
        qmp.screenshot(work / "keyboard-shutdown-confirm.ppm")
        qmp.key("ret")
        event = qmp.guest_shutdown()
        returncode = process.wait(timeout=20)
        log = serial.read_bytes()
        write_json(work / "shutdown-observation.json", {
            "qmp_shutdown": event, "process_exit_code": returncode,
            "serial_sha256": digest(log), "shutdown_start": before,
        })
        if returncode != 0:
            raise RuntimeError("QEMU returned failure following guest power-off")
        protocol, packet = normal_result(log, before)
        bridge = BRIDGE_LOCAL.findall(log)
        if bridge != [(b"0", b"0")] or any(marker in log for marker in PAIRING_ERRORS):
            raise ValueError(f"expected keyless default-off bridge and no pairing worker error: {bridge}")
    checked_install(directory)
    write_json(work / "verdict.json", {"normal": "passed", "kernel_sha256": KERNEL, "image": str(image),
                "variant": PLAN["variant"], "bridge_v3_local_operators": 0, "bridge_v3_local_ready": 0,
                "image_sha256": file_digest(image), "ps2_relative_motion_and_click": True,
                "aux_protocol_id": protocol, "aux_packet_bytes": packet,
                "keyboard_checked_power_off": True, "qmp_shutdown": event["data"]})


def normal_proof(directory, normal_work):
    image, receipt = checked_install(directory)
    child_dir(normal_work, "dell-prod-kvm-normal-")
    proof = read_json(normal_work / "verdict.json")
    if (proof.get("normal") != "passed" or proof.get("kernel_sha256") != KERNEL or
            proof.get("image") != str(image) or proof.get("keyboard_checked_power_off") is not True or
            file_digest(image) != proof.get("image_sha256")):
        raise ValueError("the stopped disk differs from the confirmed normal-power-off proof")
    return image, receipt, proof


def recovery(directory, normal_work, work):
    image, _, prior = normal_proof(directory, normal_work)
    require_kvm(work.parent, min_space=GIB)
    child_dir(work, "dell-prod-kvm-recovery-", fresh=True)
    with boot(image, work, recovery=True) as (process, qmp, serial):
        wait_serial(process, serial, (b"Press F5 for Brook recovery",), 45)
        qmp.key("f5")
        wait_serial(process, serial, (SIGNED_RECOVERY, REC_XHCI, REC_RO, REC_SCHED), 100)
        time.sleep(3)
        log = serial.read_bytes()
        present_before(log, SIGNED_RECOVERY, REC_XHCI, REC_RO, REC_SCHED)
        if any(mark in log for mark in (SIGNED_A, CHECK, WRITABLE, INIT, SHELL)):
            raise ValueError("Recovery attempted normal data or desktop startup")
        stats = [item["stats"] for item in qmp.call("query-blockstats") if item.get("device") == "disk"]
        if len(stats) != 1 or any(type(stats[0].get(k)) is not int or stats[0][k] != 0
                                   for k in ("wr_bytes", "wr_operations")):
            raise ValueError("Recovery performed disk writes or disk statistics were unverified")
        qmp.screenshot(work / "recovery.ppm")
        qmp.call("quit")  # Stop the read-only Recovery observation, never the normal arm.
        if process.wait(timeout=20) != 0:
            raise RuntimeError("Recovery observation did not stop cleanly")
    if file_digest(image) != prior["image_sha256"]:
        raise ValueError("Recovery changed the stopped production disk")
    write_json(work / "verdict.json", {"recovery": "passed", "signed_recovery": True,
                "read_only_publication": True, "block_writes": 0, "image_sha256": prior["image_sha256"]})


def fsck(directory, normal_work, recovery_work, work):
    image, attested, before = normal_proof(directory, normal_work)
    child_dir(recovery_work, "dell-prod-kvm-recovery-")
    recovery_record = read_json(recovery_work / "verdict.json")
    if (recovery_record.get("recovery") != "passed" or recovery_record.get("block_writes") != 0 or
            recovery_record.get("image_sha256") != before["image_sha256"]):
        raise ValueError("no verified read-only Recovery arm for the stopped install")
    child_dir(work, "dell-prod-kvm-fsck-", fresh=True)
    (esp_start, esp_bytes), (data_start, data_bytes) = attested["installed"]["extents"]
    with tempfile.TemporaryDirectory(prefix="checked-extents-", dir=work) as temp:
        esp, data = Path(temp) / "esp.fat", Path(temp) / "data.ext2"
        with image.open("rb") as source, esp.open("xb") as out:
            source.seek(esp_start)
            remaining = esp_bytes
            while remaining:
                block = source.read(min(remaining, 4 * 1024**2))
                if not block:
                    raise ValueError("short stopped EFI extent")
                out.write(block)
                remaining -= len(block)
        with image.open("rb") as source, data.open("xb") as out:
            fcntl.ioctl(out.fileno(), FICLONERANGE, struct.pack("=qQQQ", source.fileno(), data_start, data_bytes, 0))
        if data.stat().st_size != data_bytes:
            raise ValueError("incorrect stopped data extent")
        with data.open("rb") as source:
            source.seek(1024 + 58)
            if source.read(2) != b"\x01\x00":
                raise ValueError("stopped ext2 superblock lacks the clean marker")
        for check, flag, path in (("fsck.fat", "-n", esp), ("e2fsck", "-fn", data)):
            with (work / (check + ".log")).open("xb") as log:
                subprocess.run([check, flag, path], stdout=log, stderr=subprocess.STDOUT, check=True, timeout=900)
    if file_digest(image) != before["image_sha256"]:
        raise ValueError("offline checks changed the stopped disk")
    write_json(work / "verdict.json", {"unified_acceptance": "passed", "variant": PLAN["variant"],
                "image_sha256": before["image_sha256"], "kernel_sha256": KERNEL, "efi_sha256": EFI,
                "release_public_key_sha256": KEY, "installer_commit": INSTALLER_COMMIT,
                "ps2_relative_motion_and_click": True, "checked_guest_power_off": True,
                "signed_recovery_block_writes": 0, "stopped_fat_fsck": 0, "stopped_ext2_forced_fsck": 0})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    operations = parser.add_subparsers(dest="operation", required=True)
    for name, arguments in (
        ("preflight", ("release_receipt",)), ("install", ("release_receipt", "work")),
        ("normal", ("installed", "work")), ("recovery", ("installed", "normal_work", "work")),
        ("fsck", ("installed", "normal_work", "recovery_work", "work")),
    ):
        sub = operations.add_parser(name)
        for arg in arguments:
            sub.add_argument(arg, type=lambda value: Path(value).absolute())
    args = vars(parser.parse_args())
    operation = args.pop("operation")
    check_source()
    if "release_receipt" in args and args["release_receipt"] != RELEASE_RECEIPT:
        parser.error(f"use the variant signed-media receipt {RELEASE_RECEIPT}")
    if operation == "preflight":
        trusted_public()
        print(verify_release_media(read_json(args["release_receipt"])))
        return
    with Path("/tmp/brook-qemu.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        {"install": install, "normal": normal, "recovery": recovery, "fsck": fsck}[operation](*args.values())


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, RuntimeError, subprocess.SubprocessError) as error:
        raise SystemExit(f"Dell unified KVM acceptance stopped: {error}") from None
