#!/usr/bin/env python3
"""Boot an RTX set from a USB system disk image in QEMU (headless).

Ported from the 8 Dec inert-fixture tools (usbboot.py, arm.py). The VM is a
q35 + KVM + OVMF guest with the disk on xHCI usb-storage, a USB keyboard, a
usb-net NIC on a private slirp network (guest 10.0.2.15), COM1 to a file and
QMP on a private unix socket. No host display is used; WAYLAND_DISPLAY and
DISPLAY are stripped. The base disk is never written: every run gets a fresh
qcow2 overlay with the set's boot files in p1 (make_disk.esp_overlay).

Library use (WP4 harness):

    from qemu_usb import RtxUsbVm
    with RtxUsbVm(base_disk, set_dir, out_dir) as vm:
        vm.wait(vm.DESKTOP, 300)
        vm.chord('ctrl', 'alt', 'f9')
        vm.screendump(out_dir / 'a.ppm')
        state = vm.probe(1238)          # 'refused', 'open' or 'accepted-closed'

CLI (cold-boot check):

    qemu_usb.py boot --disk DISK.IMG --set SETDIR --out DIR [--probe 1234,1237,1238]

Runs hold /tmp/brook-qemu.lock for the VM lifetime (one VM at a time).
"""
import argparse
import fcntl
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import make_disk  # noqa: E402

OVMF_FV = os.environ.get('OVMF_FV', '/nix/store/6jq9jmkhsg1swfyrnf2shnqzrkmfzlgv-OVMF-202602-fd/FV')
QEMU_LOCK = '/tmp/brook-qemu.lock'
MAX_MEMORY_MIB = 8192
DEFAULT_FORWARDS = (1234, 1237, 1238)


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


class RtxUsbVm:
    DESKTOP = r'BOOT: desktop presented in \d+ ms'
    USB_READY = r'USB_SYSTEM_READY disk=\d+ lba=\d+ sectors=\d+'
    BRIDGE_ID = r'BRIDGE_V3_LOCAL build=\S+ boot_id=[0-9a-f]{32}'

    def __init__(self, base_disk, set_dir, out_dir, *, memory=6144, smp=4, forwards=DEFAULT_FORWARDS,
                 name='usb', overlay=None, extra_args=(), boot_port=None, xhci_ports=None):
        if memory > MAX_MEMORY_MIB:
            raise ValueError('guests are limited to 8 GiB')
        self.base = Path(base_disk).resolve(strict=True)
        self.set_dir = Path(set_dir) if set_dir else None
        self.out = Path(out_dir)
        self.memory, self.smp, self.name = memory, smp, name
        self.forwards = {port: free_port() for port in forwards}
        self.overlay = Path(overlay) if overlay else self.out / f'{name}-overlay.qcow2'
        self.serial = self.out / f'{name}-com1.log'
        self.vars = self.out / f'{name}-vars.fd'
        self.extra_args = list(extra_args)
        # Root port numbers decide the kernel's usbN order; None leaves QEMU's defaults.
        self.controller = 'qemu-xhci,id=xhci' + (f',p2={xhci_ports},p3={xhci_ports}' if xhci_ports else '')
        self.boot_device = 'usb-storage,bus=xhci.0,drive=u0,bootindex=0' + (f',port={boot_port}' if boot_port else '')
        self.proc = None
        self._lock = None
        self._qmp = None
        self._qmp_dir = None

    # ------------------------------------------------------------ lifecycle
    def __enter__(self):
        self.start()
        return self

    def __exit__(self, *exc):
        self.stop()

    def start(self, reuse_overlay=False):
        self.out.mkdir(parents=True, exist_ok=True)
        self._lock = open(QEMU_LOCK, 'w')
        fcntl.flock(self._lock, fcntl.LOCK_EX)
        if not reuse_overlay:
            for p in (self.serial, self.overlay):
                if p.exists():
                    p.unlink()
            if self.set_dir:
                self.esp_files = make_disk.esp_overlay(self.base, self.overlay, self.set_dir)
            else:
                subprocess.run(['qemu-img', 'create', '-q', '-f', 'qcow2', '-F', 'raw', '-b', str(self.base),
                                str(self.overlay)], check=True)
            shutil.copyfile(f'{OVMF_FV}/OVMF_VARS.fd', self.vars)
            os.chmod(self.vars, 0o600)
        self._qmp_dir = Path(tempfile.mkdtemp(prefix='rtxusb-'))  # AF_UNIX path length limit
        qmp_path = self._qmp_dir / 'qmp.sock'
        fwd = ''.join(f',hostfwd=tcp:127.0.0.1:{host}-:{guest}' for guest, host in self.forwards.items())
        self.argv = [
            'qemu-system-x86_64', '-machine', 'q35,accel=kvm', '-cpu', 'host', '-smp', str(self.smp),
            '-m', str(self.memory),
            '-drive', f'if=pflash,format=raw,readonly=on,file={OVMF_FV}/OVMF_CODE.fd',
            '-drive', f'if=pflash,format=raw,file={self.vars}',
            '-device', self.controller,
            '-drive', f'file={self.overlay},format=qcow2,if=none,id=u0',
            '-device', self.boot_device,
            '-device', 'usb-kbd,bus=xhci.0',
            '-netdev', f'user,id=net0,restrict=on{fwd}', '-device', 'usb-net,bus=xhci.0,netdev=net0',
            '-display', 'none', '-vga', 'std', '-serial', f'file:{self.serial}',
            '-qmp', f'unix:{qmp_path},server=on,wait=off', *self.extra_args,
        ]
        env = {k: v for k, v in os.environ.items() if k not in ('WAYLAND_DISPLAY', 'DISPLAY')}
        (self.out / f'{self.name}-argv.json').write_text(json.dumps(self.argv, indent=1) + '\n')
        self.proc = subprocess.Popen(self.argv, env=env, stdout=open(self.out / f'{self.name}-qemu.log', 'w'),
                                     stderr=subprocess.STDOUT)
        for _ in range(50):
            try:
                s = socket.socket(socket.AF_UNIX)
                s.connect(str(qmp_path))
                break
            except OSError:
                if self.proc.poll() is not None:
                    raise RuntimeError('QEMU exited at start; see ' + str(self.out / f'{self.name}-qemu.log'))
                time.sleep(0.2)
        else:
            raise RuntimeError('QMP socket did not appear')
        self._qmp = s.makefile('rw')
        self._qmp.readline()
        self.qmp('qmp_capabilities')
        return self

    def stop(self):
        try:
            if self.proc and self.proc.poll() is None:
                try:
                    self.qmp('quit')
                except Exception:
                    self.proc.terminate()
                try:
                    self.proc.wait(30)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait()
        finally:
            if self._qmp_dir:
                shutil.rmtree(self._qmp_dir, ignore_errors=True)
            if self._lock:
                self._lock.close()
                self._lock = None

    # ------------------------------------------------------------ observation
    def log(self):
        try:
            return self.serial.read_text(errors='replace')
        except FileNotFoundError:
            return ''

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def wait(self, pattern, timeout, start=0, poll=1):
        """Wait for a COM1 regex (searched from byte offset start); returns the match or None."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            m = re.search(pattern, self.log()[start:])
            if m:
                return m
            if not self.alive():
                return None
            time.sleep(poll)
        return None

    def probe(self, guest_port, timeout=4.0):
        """Classify a guest TCP port through the slirp forward.

        Returns 'refused' when the guest kernel logs `tcp: no socket for
        ...→PORT` for this connection (nothing listening), 'open' when the
        connection stays up or returns data, and 'accepted-closed' when a guest
        listener accepted and closed it (e.g. a bridge with no operators).
        slirp always accepts on the host side first, so the host-side result
        alone cannot tell a refusal from an accept-and-close; COM1 decides.
        """
        host = self.forwards[guest_port]
        mark = len(self.log())
        state = 'closed'
        try:
            with socket.create_connection(('127.0.0.1', host), timeout=timeout) as s:
                s.settimeout(timeout)
                try:
                    state = 'open' if s.recv(1) else 'closed'
                except socket.timeout:
                    state = 'open'
                except ConnectionResetError:
                    state = 'closed'
        except (ConnectionRefusedError, ConnectionResetError):
            state = 'closed'
        # Only a SYN (flags=0x02) without a socket is a refusal; a late FIN to an
        # accepted-then-closed socket logs the same text with other flags.
        refused = re.compile(r'tcp: no socket for \S+\u2192%d \(flags=0x02\)' % guest_port)
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if refused.search(self.log()[mark:]):
                return 'refused'
            time.sleep(0.2)
        return 'open' if state == 'open' else 'accepted-closed'

    # ------------------------------------------------------------ control
    def qmp(self, command, **arguments):
        msg = {'execute': command, **({'arguments': arguments} if arguments else {})}
        self._qmp.write(json.dumps(msg) + '\n')
        self._qmp.flush()
        while True:
            reply = json.loads(self._qmp.readline())
            if 'return' in reply or 'error' in reply:
                return reply

    def key(self, qcode, down):
        return self.qmp('input-send-event',
                        events=[{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': qcode}}}])

    def chord(self, *qcodes, gap=0.08):
        """Press qcodes in order and release in reverse (e.g. chord('ctrl','alt','f9'))."""
        for k in qcodes:
            self.key(k, True)
            time.sleep(gap)
        for k in reversed(qcodes):
            self.key(k, False)
            time.sleep(gap)

    def tap(self, qcode):
        self.chord(qcode)

    def screendump(self, path):
        return self.qmp('screendump', filename=str(Path(path).absolute()))


def cold_boot(args):
    out = Path(args.out)
    probes = [int(p) for p in args.probe.split(',') if p]
    result = {'disk': str(Path(args.disk).resolve()), 'set': str(args.set)}
    t0 = time.monotonic()
    with RtxUsbVm(args.disk, args.set, out, memory=args.memory, smp=args.smp,
                  forwards=sorted(set(DEFAULT_FORWARDS) | set(probes)), name=args.name) as vm:
        result['bridge_identity'] = bool(vm.wait(vm.BRIDGE_ID, args.timeout))
        result['usb_system_ready'] = bool(vm.wait(vm.USB_READY, args.timeout))
        desktop = vm.wait(vm.DESKTOP, args.timeout)
        result['desktop'] = desktop.group(0) if desktop else None
        time.sleep(args.settle)
        result['ports'] = {str(p): vm.probe(p) for p in probes}
        if args.screendump:
            vm.screendump(out / f'{args.name}-desktop.ppm')
        result['alive'] = vm.alive()
        result['secs'] = int(time.monotonic() - t0)
    text = vm.log()
    pat = (r'BRIDGE_V3_LOCAL|USB_SYSTEM|usb-system|RTX_PAIRING|RTX_INERT|BRKPAIR|pairing|PANIC|panic|'
           r'no verified set|desktop presented|ELF HASH: /boot/(?!bin/)')
    result['markers'] = [line for line in text.splitlines() if re.search(pat, line)][:80]
    result['worker_exec'] = [line for line in text.splitlines() if 'BRKPAIR' in line.upper()]
    result['panic'] = 'PANIC' in text
    result['com1'] = str(vm.serial)
    print(json.dumps(result, indent=1))
    (out / f'{args.name}-result.json').write_text(json.dumps(result, indent=1) + '\n')
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='cmd', required=True)
    b = sub.add_parser('boot', help='cold boot to the desktop, probe forwarded ports, stop')
    b.add_argument('--disk', required=True, help='base raw USB disk image (opened read-only via overlay)')
    b.add_argument('--set', required=True, help='set directory with SHA256SUMS and the five boot files')
    b.add_argument('--out', required=True)
    b.add_argument('--name', default='usb')
    b.add_argument('--memory', type=int, default=6144)
    b.add_argument('--smp', type=int, default=4)
    b.add_argument('--timeout', type=int, default=300)
    b.add_argument('--settle', type=int, default=30, help='seconds after desktop before probing')
    b.add_argument('--probe', default='1234,1237,1238')
    b.add_argument('--screendump', action='store_true')
    args = p.parse_args()
    if args.cmd == 'boot':
        cold_boot(args)


if __name__ == '__main__':
    main()
