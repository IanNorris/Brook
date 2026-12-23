#!/usr/bin/env python3
"""Boot the RTX USB system beside unrelated, broken and cloned USB sticks.

An unrelated stick must never stop the desktop, not even one that once was a
copy of the boot disk. A second disk that carries the boot disk's identity must
always stop it, with a message that says why. Every
decoy is a generated regular file; no real device is opened. One headless VM
at a time (qemu_usb.py holds the QEMU lock).

  test_boot_stick_decoys_qemu.py --disk BASE.IMG --set SET --kernel BROOK.ELF \
      --xorriso PATH --out NEW_DIR [--case NAME ...] [--expect NAME=refuse ...]

SET is a boot file set (BOOTX64.EFI, BROOK.CFG, KERNEL/BROOK.ELF, INITRD.IMG).
A private copy gets --kernel and a usb-system record for BASE.IMG. --expect
overrides one case's expected outcome, to show how an older kernel fails.
"""
import argparse
import json
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE / 'qemu_rtx_usb')]
import make_disk  # noqa: E402
from build_rtx_smoke_files import fat_write, stick_set  # noqa: E402
from qemu_usb import RtxUsbVm  # noqa: E402

SECTOR = 512
MIB = 1 << 20
STICK_BYTES = 64 * MIB
EXT2_UUID_OFFSET = 1024 + 104
GUEST_MEMORY_MIB = 4096
USB_PORTS = 15
FIRST_STORAGE_PORT = 3     # QEMU gives the keyboard and the network adapter ports 1 and 2
BOOT_PORT = 9              # decoys go on lower ports so that Brook meets them first
DESKTOP_TIMEOUT = 240
REFUSAL = r'USB_SYSTEM_MAINTENANCE stage=(\S+) error=(-?\d+)'
SCAN_LINE = r'USB_SYSTEM_BOOT_SCAN disk=(\S+) verdict=(\S+) sectors=(\d+) ms=(\d+)'
# Firmware is done with the disks here, and the kernel's timer self-tests alone
# take 750 ms before it looks at USB: time enough to notice the line.
FIRMWARE_DONE = r'Brook UEFI: leaving firmware'
FIRMWARE_POLL_SECONDS = 0.05
SLOW_READ_SECONDS = 4
# One request a second, two for a whole entry array: each stays within the
# driver's 5 s timeout, and together they exceed the scan's 6 s for one disk.
SLOW_BOOT_DISK = dict(bps=0, bps_rd=0, bps_wr=0, iops=1, iops_rd=0, iops_wr=0, iops_size=8192)
GPT_START_SECTORS = 34     # MBR, header and the standard entry array
# "desktop presented" also appears for the bare screen of a stopped desktop, so
# require the shell and a program from the system disk.
SHELL_STARTED = r"path='/boot/CWSHELL\.ELF'"
STORE_PROGRAM_STARTED = r"path='/nix/profile/bin/Xwayland'"
STATUS_BLOCK = r'==== BROOK STATUS \(boot settled\).*?==== END STATUS ===='


def run(*args, **kwargs):
    return subprocess.run([str(a) for a in args], check=True, **kwargs)


def prepare_set(source, kernel, disk, target):
    """A private boot set whose usb-system record names BASE's own p2."""
    shutil.copytree(source, target)
    shutil.copyfile(kernel, target / 'KERNEL/BROOK.ELF')
    system = make_disk.read_gpt(disk, 1)['parts'][1]
    with open(disk, 'rb') as stream:
        stream.seek(system['first'] * SECTOR + EXT2_UUID_OFFSET)
        filesystem = stream.read(16)
    record = (f"BRKUSB1\n{uuid.UUID(system['guid']).bytes_le.hex()}\n"
              f"{system['first']},{system['sectors']}\n{filesystem.hex()}\n")
    initrd = target / 'INITRD.IMG'
    fat_write(initrd, 'ETC/usb-system', record.encode())
    payload = json.loads((source / 'manifest.json').read_text())['payload_id']
    (target / 'SET.BIN').write_bytes(stick_set((target / 'KERNEL/BROOK.ELF').read_bytes(),
                                               initrd.read_bytes(), payload))
    (target / 'SHA256SUMS').write_text(''.join(
        f'{make_disk.sha(target / name)}  {name}\n' for name in make_disk.FILES))
    return target


# ------------------------------------------------------------------- decoys
def empty_stick(path):
    with open(path, 'xb') as stream:
        stream.truncate(STICK_BYTES)
    return path


def gpt_stick(path):
    """A valid foreign GPT with the same partition names and labels as Brook's own disk."""
    empty_stick(path)
    run('sfdisk', '--no-reread', '--no-tell-kernel', path, text=True, stdout=subprocess.DEVNULL,
        input='label: gpt\nunit: sectors\n\nstart=2048,size=65536,type=U,name="BROOK_RTX"\n'
              'start=67584,size=32768,type=L,name="BROOK_SYSTEM"\n')
    return path


def flip_byte(path, offset):
    with open(path, 'r+b') as stream:
        stream.seek(offset)
        value = stream.read(1)[0]
        stream.seek(offset)
        stream.write(bytes([value ^ 0xff]))


def damaged_gpt_stick(path):
    """Signature intact, checksum wrong: the kernel cannot validate this table."""
    gpt_stick(path)
    flip_byte(path, SECTOR + 16)
    return path


def fat_stick(path):
    """No partition table: one FAT file system over the whole stick."""
    empty_stick(path)
    run('mkfs.fat', '-F', '32', '-n', 'HOLIDAY', path, stdout=subprocess.DEVNULL)
    return path


def hybrid_iso(work, xorriso):
    """A Linux installer style ISO: MBR and GPT of the image's own size."""
    (work / 'tree').mkdir(parents=True)
    (work / 'tree/README').write_text('decoy\n')
    esp = work / 'efi.img'
    with open(esp, 'xb') as stream:
        stream.truncate(4 * MIB)
    run('mkfs.fat', '-n', 'BROOK_RTX', esp, stdout=subprocess.DEVNULL)
    iso = work / 'hybrid.iso'
    run(xorriso, '-as', 'mkisofs', '-quiet', '-V', 'BROOK_RTX', '-o', iso, '-append_partition', '2', '0xef', esp,
        '-appended_part_as_gpt', '-partition_offset', '16', work / 'tree')
    return iso


def hybrid_iso_stick(path, xorriso):
    """That ISO on a larger stick."""
    iso = hybrid_iso(path.with_suffix('.work'), xorriso)
    empty_stick(path)
    run('dd', f'if={iso}', f'of={path}', 'bs=1M', 'conv=notrunc', 'status=none')
    with open(path, 'rb') as stream:
        stream.seek(SECTOR)
        header = stream.read(92)
    assert header[:8] == b'EFI PART', 'the ISO carries no GPT'
    assert struct.unpack_from('<Q', header, 32)[0] != STICK_BYTES // SECTOR - 1, 'the backup is at the stick end'
    return path


def mbr_start(work, disk_bytes):
    """The first sectors of a disk of this size after sfdisk gave it an ordinary MBR."""
    work.mkdir()
    disk = work / 'mbr.img'
    with open(disk, 'xb') as stream:
        stream.truncate(disk_bytes)
    # The partition starts where the copy holds no file system: Brook would mount one.
    run('sfdisk', '--no-reread', '--no-tell-kernel', disk, text=True, stdout=subprocess.DEVNULL,
        input=f'label: dos\nunit: sectors\n\nstart={disk_bytes // SECTOR // 2},type=c\n')
    start = work / 'start.img'
    with open(disk, 'rb') as stream:
        start.write_bytes(stream.read(GPT_START_SECTORS * SECTOR))
    disk.unlink()
    return start


def endless_table():
    """A GPT header that claims the largest entry array Brook reads (1 MiB)."""
    header = bytearray(SECTOR)
    header[:8] = b'EFI PART'
    struct.pack_into('<QII', header, 72, 2, 128, 8192)
    return bytes(SECTOR) + bytes(header)


class StallingDisk:
    """A read-only NBD export QEMU presents as a USB stick.

    It serves normally while the firmware runs. After fail() every read waits
    `delay` seconds first; None means it never answers again. The disk holds
    `start` and then zeros.
    """
    MAGIC_INIT, MAGIC_OPTION, MAGIC_REPLY = 0x4e42444d41474943, 0x49484156454f5054, 0x3e889045565a9
    OPTION_EXPORT_NAME, OPTION_ABORT = 1, 2
    REPLY_UNSUPPORTED = (1 << 31) | 1
    COMMAND_READ, COMMAND_DISCONNECT = 0, 2
    REQUEST_MAGIC, RESPONSE_MAGIC = 0x25609513, 0x67446698

    def __init__(self, sock_path, size, delay=None, start=b''):
        self.size, self.delay, self.start = size, delay, start
        self.failing, self.released = threading.Event(), threading.Event()
        self.held_reads = 0
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(str(sock_path))
        self.listener.listen(4)
        threading.Thread(target=self.accept, daemon=True).start()

    def fail(self):
        self.failing.set()

    def close(self):
        self.released.set()
        self.listener.close()

    def accept(self):
        while True:
            try:
                connection, _ = self.listener.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(connection,), daemon=True).start()

    @staticmethod
    def take(connection, count):
        data = b''
        while len(data) < count:
            part = connection.recv(count - len(data))
            if not part:
                raise ConnectionError
            data += part
        return data

    def serve(self, connection):
        try:
            connection.sendall(struct.pack('>QQH', self.MAGIC_INIT, self.MAGIC_OPTION, 1))  # fixed newstyle
            self.take(connection, 4)
            while True:
                _, option, length = struct.unpack('>QII', self.take(connection, 16))
                self.take(connection, length)
                if option == self.OPTION_EXPORT_NAME:
                    break
                connection.sendall(struct.pack('>QIII', self.MAGIC_REPLY, option, self.REPLY_UNSUPPORTED, 0))
                if option == self.OPTION_ABORT:
                    return
            connection.sendall(struct.pack('>QH', self.size, 1 | 2) + bytes(124))  # has flags, read-only
            while True:
                magic, _, command, handle, offset, length = struct.unpack('>IHHQQI', self.take(connection, 28))
                assert magic == self.REQUEST_MAGIC
                if command == self.COMMAND_DISCONNECT:
                    return
                if self.failing.is_set() and command == self.COMMAND_READ:
                    self.held_reads += 1
                    self.released.wait(self.delay)
                body = self.start[offset:offset + length].ljust(length, b'\0') if command == self.COMMAND_READ else b''
                connection.sendall(struct.pack('>IIQ', self.RESPONSE_MAGIC, 0, handle) + body)
        except (ConnectionError, OSError):
            pass


# -------------------------------------------------------------------- cases
class Case:
    """One boot. expect is 'desktop' or the refusal stage."""
    def __init__(self, expect, build, message=None, boot_port=BOOT_PORT, slow_boot_disk=False):
        self.expect, self.build, self.message, self.boot_port = expect, build, message, boot_port
        self.slow_boot_disk = slow_boot_disk


def cases(args):
    def files(*makers):
        def build(folder, _):
            return [('raw', maker(folder / f'decoy{i}.img')) for i, maker in enumerate(makers)], []
        return build

    def iso(path):
        return hybrid_iso_stick(path, args.xorriso)

    def clone(damage=False, new_start=None):
        def build(folder, boot_set):
            copy = folder / 'clone.qcow2'
            make_disk.esp_overlay(args.disk, copy, boot_set)
            if damage:
                run('qemu-io', '-f', 'qcow2', '-c', f'write -P 0xa5 {SECTOR + 16} 4', copy, stdout=subprocess.DEVNULL)
            if new_start:
                start = new_start(folder / 'start')
                run('qemu-io', '-f', 'qcow2', '-c', f'write -s {start} 0 {start.stat().st_size}', copy,
                    stdout=subprocess.DEVNULL)
            return [('qcow2', copy)], []
        return build

    def stalling(size, delay=None, others=(), start=b''):
        def build(folder, boot_set):
            sock = Path(args.sockets) / f'{folder.name}.sock'
            disk = StallingDisk(sock, size, delay, start)
            made = files(*others)(folder, boot_set)[0]
            return made + [('nbd', sock)], [disk]
        return build

    boot_bytes = Path(args.disk).stat().st_size
    copy_message = 'copy of the boot disk'
    return {
        'control': Case('desktop', files()),
        'no-table': Case('desktop', files(empty_stick, fat_stick)),
        'damaged-gpt': Case('desktop', files(damaged_gpt_stick)),
        'hybrid-iso': Case('desktop', files(iso)),
        'same-labels': Case('desktop', files(gpt_stick)),
        'silent': Case('desktop', stalling(STICK_BYTES)),
        'slow': Case('desktop', stalling(STICK_BYTES, delay=SLOW_READ_SECONDS)),
        # Reformatted or overwritten copies: the old backup GPT is still at the end.
        'former-clone-mbr': Case('desktop', clone(new_start=lambda work: mbr_start(work, boot_bytes))),
        'former-clone-iso': Case('desktop', clone(new_start=lambda work: hybrid_iso(work, args.xorriso))),
        'several': Case('desktop', stalling(STICK_BYTES, others=(damaged_gpt_stick, empty_stick, iso))),
        'clone-first': Case('boot-volume-ambiguous', clone(), copy_message),
        'clone-last': Case('boot-volume-ambiguous', clone(), copy_message, boot_port=FIRST_STORAGE_PORT),
        'damaged-clone': Case('boot-volume-ambiguous', clone(damage=True), copy_message),
        'silent-large': Case('boot-volume-scan', stalling(boot_bytes), 'does not answer'),
        'slow-large': Case('boot-volume-scan', stalling(boot_bytes, delay=SLOW_READ_SECONDS, start=endless_table()),
                           'answers too slowly'),
        'slow-boot-disk': Case('boot-volume-slow', files(), 'answers too slowly to be checked', slow_boot_disk=True),
    }


def boot(args, name, case, boot_set):
    folder = args.out / name
    folder.mkdir()
    decoys, servers = case.build(folder, boot_set)
    extra = []
    first_port = FIRST_STORAGE_PORT + (case.boot_port == FIRST_STORAGE_PORT)
    for index, (kind, path) in enumerate(decoys):
        source = f'driver=nbd,server.type=unix,server.path={path},read-only=on' if kind == 'nbd' else \
                 f'driver={kind},file.driver=file,file.filename={path}'
        extra += ['-blockdev', f'{source},node-name=decoy{index}',
                  '-device', f'usb-storage,bus=xhci.0,port={first_port + index},drive=decoy{index}']
    before = {str(path): make_disk.sha(path) for kind, path in decoys if kind != 'nbd'}
    vm = RtxUsbVm(args.disk, boot_set, folder, memory=GUEST_MEMORY_MIB, name='vm', extra_args=extra,
                  boot_port=case.boot_port, xhci_ports=USB_PORTS)
    try:
        vm.start()
        if vm.wait(FIRMWARE_DONE, DESKTOP_TIMEOUT, poll=FIRMWARE_POLL_SECONDS):
            for server in servers:
                server.fail()
            if case.slow_boot_disk:
                reply = vm.qmp('block_set_io_throttle', device='u0', **SLOW_BOOT_DISK)
                assert 'return' in reply, reply
        presented = vm.wait(vm.DESKTOP, DESKTOP_TIMEOUT)
        if presented and not re.search(REFUSAL, vm.log()):
            vm.wait(STORE_PROGRAM_STARTED, DESKTOP_TIMEOUT)
        vm.wait(r'==== END STATUS ====', DESKTOP_TIMEOUT)
        # Long enough for the volume manager's own scan, and for a wrong late start.
        time.sleep(args.settle)
        vm.screendump(folder / 'screen.ppm')
        log = vm.log()
    finally:
        for server in servers:
            server.close()
        vm.stop()
    refusal = re.search(REFUSAL, log)
    desktop = presented and all(re.search(mark, log) for mark in (vm.USB_READY, SHELL_STARTED, STORE_PROGRAM_STARTED))
    # What is left on the console once booting settles.
    status = re.search(STATUS_BLOCK, log, re.S)
    status = status.group(0) if status else ''
    outcome = refusal.group(1) if refusal else 'desktop' if desktop else 'timeout'
    result = {'outcome': outcome, 'expected': case.expect,
              'usb_system_ready': bool(re.search(vm.USB_READY, log)),
              'desktop': bool(desktop),
              'desktop_ms': int(re.search(r'\d+', presented.group(0)).group(0)) if presented else None,
              'scan': [list(m) for m in re.findall(SCAN_LINE, log)],
              'screen_text': [line for line in log.splitlines() if 'usb-system:' in line][:12],
              'held_reads': [server.held_reads for server in servers],
              'decoys_unchanged': all(make_disk.sha(path) == digest for path, digest in before.items())}
    message_shown = not case.message or case.expect == 'desktop' or case.message in status
    # A disk that only stalled after the boot scan would prove nothing.
    longest_scan_ms = max((int(milliseconds) for *_, milliseconds in result['scan']), default=0)
    stalled = not (servers or case.slow_boot_disk) or (all(server.held_reads for server in servers) and
                              longest_scan_ms >= SLOW_READ_SECONDS * 1000)
    allowed_writes = name == 'no-table'  # a plain FAT stick is mounted read-write by design
    result['pass'] = (outcome == case.expect and message_shown and stalled and 'PANIC' not in log and
                      (result['decoys_unchanged'] or allowed_writes) and
                      result['desktop'] == result['usb_system_ready'] == (case.expect == 'desktop'))
    for path in folder.glob('*.qcow2'):
        path.unlink()
    print(json.dumps({name: result}, indent=1), flush=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--set', type=Path, required=True)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--xorriso', required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--case', action='append', help='run only this case (repeatable)')
    parser.add_argument('--expect', action='append', default=[], metavar='CASE=OUTCOME')
    parser.add_argument('--settle', type=int, default=15, help='seconds to watch after the outcome')
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True)
    table = cases(args)
    for item in args.expect:
        name, outcome = item.split('=', 1)
        table[name].expect = outcome
        table[name].message = None
    boot_set = prepare_set(args.set, args.kernel, args.disk, args.out / 'set')
    with tempfile.TemporaryDirectory(prefix='brook-decoy-') as sockets:
        args.sockets = sockets
        results = {name: boot(args, name, table[name], boot_set) for name in args.case or table}
    summary = {'kernel_sha256': make_disk.sha(args.kernel), 'cases': results}
    (args.out / 'verdict.json').write_text(json.dumps(summary, indent=1) + '\n')
    failed = [name for name, result in results.items() if not result['pass']]
    print(f'{len(results) - len(failed)}/{len(results)} passed' + (f'; FAILED: {", ".join(failed)}' if failed else ''))
    sys.exit(bool(failed))


if __name__ == '__main__':
    main()
