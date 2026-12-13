#!/usr/bin/env python3
"""Disposable QEMU proof of the BRKVOL1 P4 lane on a Lexar-shaped USB disk.

One sparse 2 TB raw image reproduces the owner's partition offsets and types
(P1 ESP, P2 BROOK_SYSTEM, P3 Basic Data with a dummy NTFS, P4 Basic Data at
byte 1498652082176). OVMF + swtpm boot the production loader (compiled
descriptor, disposable test signer generated per run) and a disposable kernel
(BROOK_BRKVOL_QEMU_SCRIPT) that runs /etc/brkvol-script from the signed
INITRD through the same handlers as `bridge hardware brkvol ...`.

Every boot uses /etc/usb-system-no-mount, so BROOK_SYSTEM is never opened and
the only writable extent is P4. Stages (one QEMU at a time, flock):

  format    receipt, refusals, format P4 (recovery key), write a file
  recover   no TPM slot yet: prompt, recovery key, loader enrolls TPM-only
  tpm       TPM-only unlock, file intact, delete it, write another
  trim      reboot with /etc/brkvol-trim: discard freed space, TPM-only
  pcr       new loader floor (PCR 4 and 12 change): TPM refuses, recovery
            key unlocks, loader reseals
  resealed  same changed PCRs: TPM-only again

P1 (by file, excluding loader breadcrumbs), P2, P3 and every byte outside
the four partitions are hashed before and after; P4 allocation is tracked to
show discard. The swtpm lockout counter is read from the guest each boot and
from the host at the end.
"""
import argparse
from ctypes import CDLL, create_string_buffer
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zlib

MIB = 1 << 20
SECTOR = 512
DISK_SECTORS = 3_998_701_568
DISK_GUID = uuid.UUID("5e3acb62-3317-5734-bbae-a3bef2951ce3")
BASIC = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
ESP_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
LINUX = "0FC63DAF-8483-4772-8E79-3D69D8477DE4"
PARTS = {  # number: (name, first, sectors, type, unique guid)
    1: ("BROOK_RTX", 2048, 2_750_464, ESP_TYPE, uuid.UUID("b8433432-d25b-5d03-9131-693aca05eb21")),
    2: ("BROOK_SYSTEM", 2_752_512, 998_244_352, LINUX, uuid.UUID("b14da54d-5e8e-57ca-acd7-133d39e536e1")),
    3: ("Basic data partition", 1_002_438_656, 1_924_616_192, BASIC, uuid.UUID("c90a8092-ffb4-5f41-8519-7495bfb94a07")),
    4: ("Basic data partition", 2_927_054_848, 1_071_644_672, BASIC, uuid.UUID("7de73ec7-dbec-5715-a110-d61d6db188d5")),
}
P4_OFFSET = PARTS[4][1] * SECTOR
assert P4_OFFSET == 1_498_652_082_176
FS_UUID = uuid.UUID("3d1c0f4e-8a52-4b7e-9d61-0b9a3c2e5f17")
PROMPT = b"Encrypted volume: P for passphrase"
RECOVERY_PROMPT = b"Recovery key:"
DONE = b'BRKVOL_SCRIPT {"script":"done"}'
STAGES = ("format", "recover", "tpm", "trim", "pcr", "resealed")
# OVMF occasionally fails to enumerate the USB disk under host load; such a
# boot never reached the loader, so a caller may retry it.
NO_BOOT = b"No bootable option or device was found"


class FirmwareNoBoot(RuntimeError):
    pass


def run(*args, **kwargs):
    return subprocess.run(list(map(str, args)), check=True, **kwargs)


def sha_bytes(data):
    return hashlib.sha256(data).hexdigest()


def fat_write(image, name, data):
    run("mcopy", "-o", "-i", image, "-", "::/" + name, input=data)
    if subprocess.check_output(["mtype", "-i", str(image), "::/" + name]) != data:
        raise RuntimeError(f"FAT readback mismatch for {name}")


def data_segments(fd, start, end):
    """Allocated (non-hole) ranges of [start, end)."""
    at = start
    while at < end:
        try:
            data = os.lseek(fd, at, os.SEEK_DATA)
        except OSError:
            return
        if data >= end:
            return
        hole = min(os.lseek(fd, data, os.SEEK_HOLE), end)
        yield data, hole
        at = hole


def content_digest(path, start, length, block=64 * 1024):
    """Hash of every nonzero 64 KiB block (offset and bytes) in a range.
    Holes read as zero, so this is equivalent to hashing the whole range."""
    digest = hashlib.sha256()
    nonzero = allocated = 0
    zero = bytes(block)
    with open(path, "rb") as disk:
        fd = disk.fileno()
        for first, last in data_segments(fd, start, start + length):
            allocated += last - first
            at = first - (first - start) % block
            disk.seek(at)
            while at < last:
                chunk = disk.read(min(block, start + length - at))
                if chunk != zero[:len(chunk)]:
                    digest.update(struct.pack("<Q", at - start) + chunk)
                    nonzero += 1
                at += len(chunk)
    return {"sha256": digest.hexdigest(), "nonzero_64k_blocks": nonzero, "allocated_bytes": allocated}


def outside_digest(path):
    """Every byte outside the four partitions: MBR, both GPTs, gaps."""
    ranges, at = [], 0
    for number in sorted(PARTS):
        first, sectors = PARTS[number][1], PARTS[number][2]
        ranges.append((at, first * SECTOR - at))
        at = (first + sectors) * SECTOR
    ranges.append((at, DISK_SECTORS * SECTOR - at))
    digest = hashlib.sha256()
    for start, length in ranges:
        digest.update(json.dumps(content_digest(path, start, length)).encode())
    return digest.hexdigest()


BREADCRUMBS = {"LOADER.TXT", "HALT.TXT"}


def esp_digest(path):
    volume = f"{path}@@{PARTS[1][1] * SECTOR}"
    names = subprocess.check_output(["mdir", "-/", "-b", "-i", volume, "::/"], text=True).split()
    digest, files = hashlib.sha256(), {}
    for name in sorted(names):
        if name.endswith("/") or name.rsplit("/", 1)[-1].upper() in BREADCRUMBS:
            continue
        data = subprocess.check_output(["mtype", "-i", volume, name])
        files[name] = sha_bytes(data)
        digest.update(name.encode() + b"\0" + data)
    return {"sha256": digest.hexdigest(), "files": files}


def snapshot(raw):
    return {
        "p1_files": esp_digest(raw),
        "p2": content_digest(raw, PARTS[2][1] * SECTOR, PARTS[2][2] * SECTOR),
        "p3": content_digest(raw, PARTS[3][1] * SECTOR, PARTS[3][2] * SECTOR),
        "outside_partitions_sha256": outside_digest(raw),
        "p4": content_digest(raw, P4_OFFSET, PARTS[4][2] * SECTOR),
    }


def make_signer(src, out, seed):
    vendor = src / "src/third_party/monocypher"
    library = out / "fixture-monocypher.so"
    run("cc", "-shared", "-fPIC", "-O2", "-o", library, vendor / "monocypher.c", vendor / "monocypher-ed25519.c")
    crypto = CDLL(str(library))
    secret, public = create_string_buffer(64), create_string_buffer(32)
    crypto.crypto_ed25519_key_pair(secret, public, create_string_buffer(seed, 32))

    def sign(prefix):
        signature = create_string_buffer(64)
        crypto.crypto_ed25519_sign(signature, secret, create_string_buffer(prefix), len(prefix))
        return signature.raw

    return public.raw, sign


def copy_sparse_into(source, target, offset):
    with open(source, "rb") as src, open(target, "r+b") as dst:
        size = os.fstat(src.fileno()).st_size
        for first, last in data_segments(src.fileno(), 0, size):
            src.seek(first)
            dst.seek(offset + first)
            remaining = last - first
            while remaining:
                chunk = src.read(min(8 * MIB, remaining))
                dst.write(chunk)
                remaining -= len(chunk)


def prepare_disk(args, out):
    raw = out / "lexar.raw"
    with raw.open("xb") as disk:
        disk.truncate(DISK_SECTORS * SECTOR)
    layout = [f"label: gpt\nlabel-id: {DISK_GUID}\nunit: sectors\nfirst-lba: 34\n"]
    for number in sorted(PARTS):
        name, first, sectors, kind, guid = PARTS[number]
        layout.append(f'start={first},size={sectors},type={kind},uuid={guid},name="{name}"\n')
    run("sfdisk", "--no-reread", "--no-tell-kernel", raw, input="".join(layout), text=True,
        stdout=subprocess.DEVNULL)
    esp = f"{raw}@@{PARTS[1][1] * SECTOR}"
    run("mformat", "-F", "-T", PARTS[1][2], "-v", "BROOK_RTX", "-i", esp, "::")
    run("mmd", "-i", esp, "::/EFI", "::/EFI/BOOT", "::/KERNEL")
    # P2: never opened in a no-mount boot. Random sentinels at both ends and
    # the middle make any write visible in the content digest.
    # P3: a real (fast) NTFS of the full extent plus random sentinels.
    sentinels = {}
    with raw.open("r+b") as disk:
        for number in (2, 3, 4):
            first, sectors = PARTS[number][1], PARTS[number][2]
            if number == 4:
                # The receipt must see "other", as a RAW partition may hold
                # stale bytes; keep it to one 4 KiB block at the start.
                points = [0]
                size = 4096
            else:
                points = [MIB, sectors * SECTOR // 2, sectors * SECTOR - MIB]
                size = MIB
            for point in points:
                data = os.urandom(size)
                disk.seek(first * SECTOR + point)
                disk.write(data)
                sentinels[f"p{number}+{point}"] = sha_bytes(data)
    ntfs = out / "p3-ntfs.img"
    with ntfs.open("xb") as image:
        image.truncate(PARTS[3][2] * SECTOR)
    run(args.mkntfs, "-q", "-f", "-F", "-s", 512, "-p", PARTS[3][1], "-H", 255, "-S", 63, "-L", "P3TEST", ntfs)
    copy_sparse_into(ntfs, raw, PARTS[3][1] * SECTOR)
    ntfs.unlink()
    with raw.open("rb") as disk:
        disk.seek(PARTS[3][1] * SECTOR + 3)
        assert disk.read(8) == b"NTFS    "
    return raw, sentinels


def build_loader(args, out, name, public, floor, volume_uuid):
    descriptor = (DISK_GUID.bytes_le + PARTS[4][4].bytes_le + volume_uuid.bytes_le +
                  struct.pack("<IQQ", 4, PARTS[4][1], PARTS[4][2]))
    directory = out / name
    run(args.lbuild, directory, public.hex(), floor, descriptor.hex(), stdout=subprocess.DEVNULL)
    return (directory / "BOOTX64.efi").read_bytes(), descriptor.hex()


def base_initrd(args, out):
    initrd = out / "initrd-base.img"
    with initrd.open("xb") as image:
        image.truncate(16 * MIB)
    run("mkfs.fat", "-F", 16, "-n", "INITRD", initrd, stdout=subprocess.DEVNULL)
    for name in ("BOOT", "ETC", "DRIVERS", "NIX", "DATA", "MNT", "MNT/CRYPT", "DEV", "DEV/SHM", "DEV/DRI",
                 "USR", "SYS", "SYS/DEV", "SYS/DEV/CHAR", "SYS/DEVICES", "SYS/DEVICES/SYSTEM",
                 "SYS/DEVICES/SYSTEM/CPU", "tmp"):
        run("mmd", "-i", initrd, "::/" + name)
    fat_write(initrd, "SYS/DEVICES/SYSTEM/CPU/ONLINE", b"0-1\n")
    fat_write(initrd, "ETC/MACHINE-ID", b"0123456789abcdef0123456789abcdef\n")
    fat_write(initrd, "DRIVERS/XHCI.MOD", args.xhci.read_bytes())
    fat_write(initrd, "BOOT/INIT.RC", b"set wm\nset vfb none\nkconsole\n")
    record = (f"BRKUSB1\n{PARTS[2][4].bytes_le.hex()}\n{PARTS[2][1]},{PARTS[2][2]}\n"
              f"{FS_UUID.bytes.hex()}\n")
    fat_write(initrd, "ETC/usb-system", record.encode())
    fat_write(initrd, "ETC/usb-system-no-mount", b"1\n")
    fat_write(initrd, "ETC/usb-system-no-fsck", b"1\n")
    return initrd


def crc_appended(data):
    return data + struct.pack("<I", zlib.crc32(data))


def stage_set(state, raw, stage_dir, loader, script, trim, floor):
    initrd = stage_dir / "INITRD.IMG"
    shutil.copyfile(state["initrd"], initrd)
    fat_write(initrd, "ETC/brkvol-script", script.encode())
    if trim:
        fat_write(initrd, "ETC/brkvol-trim", (trim + "\n").encode())
    initrd_bytes = initrd.read_bytes()
    kernel_bytes = state["kernel"].read_bytes()
    prefix_path = stage_dir / "encboot.prefix"
    run(sys.executable, state["src"] / "scripts/boot_encryption_signing_bytes.py",
        state["kernel"], initrd, floor, prefix_path)
    prefix = prefix_path.read_bytes()
    proof = prefix + state["sign"](prefix)
    assert len(proof) == 156
    esp = f"{raw}@@{PARTS[1][1] * SECTOR}"
    fat_write(esp, "EFI/BOOT/BOOTX64.EFI", loader)
    fat_write(esp, "KERNEL/BROOK.ELF", kernel_bytes)
    fat_write(esp, "INITRD.IMG", initrd_bytes)
    fat_write(esp, "BROOK.CFG", b"TARGET=KERNEL\\BROOK.ELF\nDEBUG_TEXT=1\n"
              b"LOG_MEMORY=0\nUPDATE_SLOTS=0\nRECOVERY_MENU=0\nSTICK_SETS=1\n")
    record = struct.pack("<8sQQ", b"BRKSET01", len(kernel_bytes), len(initrd_bytes))
    record += hashlib.sha256(kernel_bytes).digest() + hashlib.sha256(initrd_bytes).digest()
    fat_write(esp, "SET.BIN", crc_appended(record + b"brkvol-lexar-fixture".ljust(48, b"\0")))
    fat_write(esp, "ENCBOOT.BIN", proof)
    return {"initrd_sha256": sha_bytes(initrd_bytes), "proof_sha256": sha_bytes(proof),
            "loader_sha256": sha_bytes(loader), "security_version": floor}


class Qmp:
    def __init__(self, path):
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.settimeout(10)
        self.socket.connect(str(path))
        self.stream = self.socket.makefile("rwb")
        json.loads(self.stream.readline())
        self.call("qmp_capabilities")

    def call(self, name, **arguments):
        self.stream.write(json.dumps({"execute": name, "arguments": arguments}).encode() + b"\n")
        self.stream.flush()
        while True:
            item = json.loads(self.stream.readline() or b"{}")
            if "error" in item:
                raise RuntimeError(item["error"])
            if "return" in item:
                return item["return"]

    def key(self, qcode):
        self.call("send-key", keys=[{"type": "qcode", "data": qcode}], **{"hold-time": 40})
        time.sleep(0.1)

    def type_text(self, text):
        for ch in text:
            self.key("minus" if ch == "-" else ch.lower())
        self.key("ret")

    def close(self):
        try:
            self.stream.close()
            self.socket.close()
        except OSError:
            pass


def until(process, deadline, predicate, description):
    while time.monotonic() < deadline:
        answer = predicate()
        if answer:
            return answer
        if process.poll() is not None:
            break
        time.sleep(0.2)
    answer = predicate()
    if answer:
        return answer
    raise RuntimeError(f"missing {description}; qemu exit={process.poll()}")


def stop(process):
    if process is not None and process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def boot(args, state, raw, stage_dir, recovery=None, expect_prompt=False):
    """One cold boot (fresh swtpm process = TPM power cycle, same NV state)."""
    serial = stage_dir / "serial.log"
    vars_image = stage_dir / "OVMF_VARS.fd"
    shutil.copyfile(args.ovmf_vars, vars_image)
    guest = tpm = monitor = None
    events = {}
    with tempfile.TemporaryDirectory(prefix="brkvol-lexar-") as temp:
        temp = Path(temp)
        qmp_path, tpm_path = temp / "qmp", temp / "tpm"
        try:
            tpm = subprocess.Popen([str(args.swtpm), "socket", "--tpm2", "--tpmstate", f"dir={state['tpm_state']}",
                                    "--ctrl", f"type=unixio,path={tpm_path}", "--flags", "not-need-init",
                                    "--log", f"file={stage_dir / 'swtpm.log'},level=1"])
            until(tpm, time.monotonic() + 10, tpm_path.exists, "swtpm socket")
            time.sleep(1)  # let swtpm finish loading its state before firmware probes it
            qemu = [args.qemu, "-machine", "q35", "-accel", "kvm" if args.kvm else "tcg", "-cpu",
                    "host" if args.kvm else "max", "-smp", "2", "-m", "2048",
                    "-nodefaults", "-no-reboot", "-display", "none", "-net", "none", "-monitor", "none",
                    "-serial", f"file:{serial}", "-qmp", f"unix:{qmp_path},server=on,wait=off",
                    "-drive", f"if=pflash,format=raw,readonly=on,file={args.ovmf_code}",
                    "-drive", f"if=pflash,format=raw,file={vars_image}",
                    "-device", "VGA", "-device", "qemu-xhci,id=usb",
                    "-drive", f"if=none,format=raw,id=media,file={raw},cache=writeback,discard=unmap",
                    "-device", "usb-storage,bus=usb.0,port=2,drive=media,bootindex=1",
                    "-device", "usb-kbd,bus=usb.0,port=3",
                    "-chardev", f"socket,id=chrtpm,path={tpm_path}", "-tpmdev",
                    "emulator,id=tpm0,chardev=chrtpm", "-device", "tpm-crb,tpmdev=tpm0"]
            with (stage_dir / "qemu.log").open("wb") as stdout:
                guest = subprocess.Popen(qemu, stdout=stdout, stderr=subprocess.STDOUT)
            deadline = time.monotonic() + args.timeout
            until(guest, deadline, qmp_path.exists, "QMP socket")
            monitor = Qmp(qmp_path)
            log = lambda: serial.read_bytes() if serial.exists() else b""
            if recovery:
                until(guest, deadline, lambda: PROMPT in log() or NO_BOOT in log(), "credential prompt")
                if PROMPT not in log():
                    raise FirmwareNoBoot("firmware found no bootable device")
                events["prompted"] = True
                monitor.key("r")
                until(guest, deadline, lambda: RECOVERY_PROMPT in log(), "recovery key entry")
                monitor.type_text(recovery)
            until(guest, deadline, lambda: DONE in log() or b"KERNEL PANIC" in log() or NO_BOOT in log(),
                  "script completion")
            if b"KERNEL PANIC" in log():
                raise RuntimeError("kernel panic")
            if NO_BOOT in log():
                raise FirmwareNoBoot("firmware found no bootable device")
        finally:
            if monitor:
                try:
                    monitor.call("quit")
                except (OSError, RuntimeError, ValueError):
                    pass
                monitor.close()
            if guest:
                try:
                    guest.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    stop(guest)
            stop(tpm)
    text = serial.read_bytes().decode("utf-8", "replace")
    events["prompted"] = PROMPT.decode() in text
    events["loader"] = [line.strip() for line in text.splitlines() if "Brook boot encryption" in line]
    events["kernel"] = [line.strip() for line in text.splitlines()
                        if line.startswith(("cryptvol:", "BRKVOL_TRIM", "usb-system: encrypted", "xhci: ")) and
                        ("crypt" in line or "BRKVOL" in line or "encrypted" in line)]
    events["script"] = []
    for line in text.splitlines():
        if line.startswith("BRKVOL_SCRIPT "):
            body = line[len("BRKVOL_SCRIPT "):]
            try:
                item = json.loads(body)
            except ValueError:
                item = {"raw": body}
            if "recovery_key" in item:
                state["recovery"] = item["recovery_key"]
                item["recovery_key"] = "<captured, withheld from evidence>"
            if "recovery_key_lines" in item:
                item["recovery_key_lines"] = ["<withheld>"] * 3
            events["script"].append(item)
    if expect_prompt != events["prompted"]:
        raise RuntimeError(f"prompt expected={expect_prompt} seen={events['prompted']}")
    # The recovery key appears on the disposable guest's serial log; scrub it.
    if state.get("recovery"):
        scrubbed = text.replace(state["recovery"], "<recovery key withheld>")
        # The kernel also prints the key on three display lines (5 + 5 + 4
        # groups; v2's trailing check on the last, v3 has none); scrub each line.
        groups = state["recovery"].split("-")
        for part in (groups[0:5], groups[5:10], groups[10:]):
            if part:
                scrubbed = scrubbed.replace("-".join(part), "<recovery key line withheld>")
        serial.write_text(scrubbed)
    return events


def script_lines(*lines):
    return "\n".join(lines) + "\n"


def host_lockout(args, state, out):
    """Read the TPM's lockout counter from the host after all guest boots."""
    port = 21000 + os.getpid() % 1000
    tpm = subprocess.Popen([str(args.swtpm), "socket", "--tpm2", "--tpmstate", f"dir={state['tpm_state']}",
                            "--server", f"type=tcp,port={port},bindaddr=127.0.0.1",
                            "--ctrl", f"type=tcp,port={port + 1},bindaddr=127.0.0.1",
                            "--flags", "not-need-init,startup-clear"])
    try:
        time.sleep(1)
        text = subprocess.check_output(["tpm2_getcap", "-T", f"swtpm:host=127.0.0.1,port={port}",
                                        "properties-variable"], text=True)
    finally:
        stop(tpm)
    (out / "host-tpm-properties-variable.txt").write_text(text)
    fields = {}
    for line in text.splitlines():
        name, _, value = line.partition(":")
        if name.startswith("TPM2_PT_") and value.strip().startswith("0x"):
            fields[name] = int(value.strip(), 16)
    return {k: fields.get(k) for k in ("TPM2_PT_LOCKOUT_COUNTER", "TPM2_PT_MAX_AUTH_FAIL", "TPM2_PT_HR_PERSISTENT",
                                       "TPM2_PT_HR_NV_INDEX", "TPM2_PT_NV_COUNTERS")}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for arg in ("src", "kernel", "xhci", "lbuild", "ovmf-code", "ovmf-vars", "swtpm", "mkntfs", "output"):
        p.add_argument("--" + arg, required=True, type=lambda value: Path(value).absolute())
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--kvm", action="store_true")
    p.add_argument("--timeout", type=int, default=900)
    p.add_argument("--stage", action="append", choices=STAGES)
    args = p.parse_args()
    out = args.output
    out.mkdir(mode=0o700, exist_ok=True)
    state_file = out / "state.json"
    verdict_file = out / "verdict.json"
    verdict = json.loads(verdict_file.read_text()) if verdict_file.exists() else {}
    if not state_file.exists():
        volume_uuid = uuid.uuid4()
        raw, sentinels = prepare_disk(args, out)
        # Disposable Ed25519 test signer for this fixture only (never a real key).
        (out / "signer.seed").write_bytes(os.urandom(32))
        persisted = {"volume_uuid": str(volume_uuid), "sentinels": sentinels}
        state_file.write_text(json.dumps(persisted, indent=2) + "\n")
        verdict["before"] = snapshot(raw)
        verdict_file.write_text(json.dumps(verdict, indent=2) + "\n")
    persisted = json.loads(state_file.read_text())
    raw = out / "lexar.raw"
    volume_uuid = uuid.UUID(persisted["volume_uuid"])
    # The fixture's disposable signer is stable across invocations: its key
    # is part of the PCR 12 authority event the TPM-only slot is sealed to.
    public, sign = make_signer(args.src, out, (out / "signer.seed").read_bytes())
    loaders = {}
    with open("/tmp/brook-build.lock", "a") as build_lock:
        fcntl.flock(build_lock, fcntl.LOCK_EX)
        loaders[5], descriptor = build_loader(args, out, "loader-floor5", public, 5, volume_uuid)
        loaders[6], _ = build_loader(args, out, "loader-floor6", public, 6, volume_uuid)
    tpm_state = out / "swtpm-state"
    tpm_state.mkdir(exist_ok=True)
    state = {"src": args.src, "kernel": args.kernel, "sign": sign, "tpm_state": tpm_state,
             "initrd": out / "initrd-base.img", "recovery": persisted.get("recovery")}
    if not state["initrd"].exists():
        base_initrd(args, out)
    verdict["inputs"] = {"kernel_sha256": sha_bytes(args.kernel.read_bytes()),
                         "xhci_sha256": sha_bytes(args.xhci.read_bytes()),
                         "descriptor_hex": descriptor, "volume_uuid": str(volume_uuid),
                         "test_signer_public_key": public.hex(),
                         "p4": {"entry": 4, "unique_guid": str(PARTS[4][4]), "first_lba": PARTS[4][1],
                                "sectors": PARTS[4][2], "byte_offset": P4_OFFSET}}
    g4, g3 = str(PARTS[4][4]), str(PARTS[3][4])
    first4, n4, first3, n3 = PARTS[4][1], PARTS[4][2], PARTS[3][1], PARTS[3][2]
    plans = {
        "format": dict(floor=5, script=script_lines(
            "tpm", "brkvol receipt",
            f"brkvol admit 3 {g3} {first3} {n3}",                       # NTFS P3: refused
            f"brkvol format 4 {g3} {first4} {n4} {volume_uuid}",        # wrong GUID
            f"brkvol format 4 {g4} {first4 + 8} {n4 - 8} {volume_uuid}",  # wrong extent
            f"brkvol format 2 {PARTS[2][4]} {PARTS[2][1]} {PARTS[2][2]} {volume_uuid}",  # P2
            f"brkvol format 4 {g4} {first4} {n4} {volume_uuid}",
            "write /mnt/crypt/first.bin 64 1", "read /mnt/crypt/first.bin",
            "unmount", "tpm"), trim=None, recovery=False, prompt=False),
        "recover": dict(floor=5, script=script_lines(
            "tpm", "read /mnt/crypt/first.bin", "unmount", "tpm"), trim=None, recovery=True, prompt=True),
        "tpm": dict(floor=5, script=script_lines(
            "tpm", "read /mnt/crypt/first.bin", "delete /mnt/crypt/first.bin",
            "write /mnt/crypt/second.bin 16 2", "unmount", "tpm"), trim=None, recovery=False, prompt=False),
        "trim": dict(floor=5, script=script_lines(
            "tpm", "read /mnt/crypt/second.bin", "unmount", "tpm"), trim="run 1 524288",
            recovery=False, prompt=False),
        "pcr": dict(floor=6, script=script_lines(
            "tpm", "read /mnt/crypt/second.bin", "unmount", "tpm"), trim=None, recovery=True, prompt=True),
        "resealed": dict(floor=6, script=script_lines(
            "tpm", "read /mnt/crypt/second.bin", "unmount", "tpm"), trim=None, recovery=False, prompt=False),
    }
    with open("/tmp/brook-qemu.lock", "a") as lock:
        for stage in args.stage or STAGES:
            plan = plans[stage]
            stage_dir = out / stage
            if stage_dir.exists():
                shutil.rmtree(stage_dir)
            stage_dir.mkdir()
            fcntl.flock(lock, fcntl.LOCK_EX)
            try:
                staged = stage_set(state, raw, stage_dir, loaders[plan["floor"]], plan["script"], plan["trim"],
                                   plan["floor"])
                before = snapshot(raw)
                if plan["recovery"] and not state.get("recovery"):
                    raise RuntimeError("no recovery key captured from the format stage")
                events = boot(args, state, raw, stage_dir,
                              recovery=state["recovery"] if plan["recovery"] else None,
                              expect_prompt=plan["prompt"])
                after = snapshot(raw)
                result = {"staged": staged, "events": events, "before": before, "after": after,
                          "p2_unchanged": before["p2"] == after["p2"],
                          "p3_unchanged": before["p3"] == after["p3"],
                          "outside_unchanged": before["outside_partitions_sha256"] == after["outside_partitions_sha256"],
                          "p1_files_unchanged": before["p1_files"]["sha256"] == after["p1_files"]["sha256"],
                          "p4_allocated_delta": after["p4"]["allocated_bytes"] - before["p4"]["allocated_bytes"]}
            except (OSError, RuntimeError, subprocess.SubprocessError) as error:
                result = {"error": str(error)}
                print(f"{stage}: {error}", file=sys.stderr, flush=True)
            finally:
                fcntl.flock(lock, fcntl.LOCK_UN)
            if state.get("recovery") and not persisted.get("recovery"):
                # Disposable fixture key: kept beside the image only.
                (out / "recovery-key.txt").write_text(state["recovery"] + "\n")
                persisted["recovery"] = state["recovery"]
                state_file.write_text(json.dumps(persisted, indent=2) + "\n")
            verdict[stage] = result
            verdict_file.write_text(json.dumps(verdict, indent=2) + "\n")
            if "error" in result:
                return 1
    verdict["after"] = snapshot(raw)
    verdict["host_tpm"] = host_lockout(args, state, out)
    verdict_file.write_text(json.dumps(verdict, indent=2) + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
