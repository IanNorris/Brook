#!/usr/bin/env python3
"""QEMU check of MSG_PEEK / MSG_TRUNC / MSG_WAITALL receive semantics.

Run inside nix-shell after building Release. Builds the guest test
(src/tests/test_msg_peek_guest), a disposable RAM-only probe image with an
e1000 NIC on QEMU user networking (restrict=on, forwards only), and boots it
headless under KVM. The guest runs its loopback TCP/UDP checks, then listens
on a forwarded port; this script connects from the host and streams a 1 MiB
body in irregular writes, so the NIC receive path is checked by the same
peek/peek/recv loop. Waits for MSG_PEEK_OK, a failure, a panic or a timeout.

A Linux run of the same guest binary (`main.c` built natively without the
`nic` argument) is the oracle for every expectation.
"""
import argparse, json, os, random, shutil, socket, subprocess, sys, time
from pathlib import Path

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / 'scripts'))
from build_rtx_smoke_files import fat_write

GUEST_PORT = 4212
BODY = bytes((i * 17 + i // 4093 + 3) % 251 for i in range(1 << 20))


def run(*args, **kw):
    subprocess.run(list(map(str, args)), check=True, **kw)


def unused_port():
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        return listener.getsockname()[1]


def stream_body(port):
    """Host half of the NIC session: wait for 'G', send the body, await '+'."""
    with socket.create_connection(('127.0.0.1', port), timeout=60) as conn:
        go = conn.recv(1)
        if go != b'G':
            raise RuntimeError(f'guest handshake {go!r}')
        rng = random.Random(29)
        sent = 0
        while sent < len(BODY):
            chunk = rng.choice((1, 3, 100, 1460, 1461, 4096, 9000, 32768, 65536))
            conn.sendall(BODY[sent:sent + chunk])
            sent += chunk
            if rng.random() < .05:
                time.sleep(.002)
        conn.shutdown(socket.SHUT_WR)
        return conn.recv(1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='New directory for the disposable image and logs')
    parser.add_argument('--build', type=Path, default=root / 'build/release')
    parser.add_argument('--smp', default='4')
    parser.add_argument('--timeout', type=float, default=240)
    args = parser.parse_args()
    base = args.output.resolve(); base.mkdir(parents=True, exist_ok=False)
    elf = base / 'MSGPEEK.ELF'
    run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
        root / 'src/tests/test_msg_peek_guest/main.c', '-o', elf, '-lpthread')
    probe = base / 'probe'
    run(sys.executable, root / 'scripts/make_uefi_probe.py', '--build', args.build, '--output', probe,
        '--driver', 'e1000', '--usb-read-only', '--display-width', '800', '--display-height', '600')
    initrd = base / 'INITRD.IMG'; shutil.copy2(probe / 'payload/INITRD.IMG', initrd)
    fat_write(initrd, 'BOOT/MSGPEEK.ELF', elf.read_bytes())
    fat_write(initrd, 'BOOT/INIT.RC', b'set wm\nset vfb none\nkconsole\nrun /boot/MSGPEEK.ELF nic\n')
    disk = probe / 'probe.raw'
    run('mcopy', '-o', '-i', str(disk) + '@@1048576', initrd, '::INITRD.IMG')
    vars_fd = base / 'VARS.fd'; shutil.copy2(os.environ['OVMF_VARS'], vars_fd); vars_fd.chmod(0o600)
    serial = base / 'serial.log'
    port = unused_port()
    argv = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'kvm', '-cpu', 'host', '-smp', args.smp, '-m', '2048',
            '-nodefaults', '-display', 'none', '-serial', 'file:' + str(serial), '-no-reboot',
            '-drive', 'if=pflash,format=raw,readonly=on,file=' + os.environ['OVMF_CODE'],
            '-drive', 'if=pflash,format=raw,file=' + str(vars_fd), '-device', 'VGA',
            '-drive', 'if=none,id=stick,format=raw,readonly=on,file=' + str(disk),
            '-device', 'qemu-xhci,id=usbc', '-device', 'usb-storage,bus=usbc.0,drive=stick,bootindex=1',
            '-device', 'pcie-root-port,chassis=1,slot=1,id=nicbus',
            '-device', 'e1000e,bus=nicbus,netdev=lan',
            '-netdev', f'user,id=lan,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:{GUEST_PORT}']
    (base / 'argv.json').write_text(json.dumps(argv, indent=2))
    log = (base / 'qemu.log').open('x'); owner = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
    verdict, nic = None, None
    try:
        deadline = time.monotonic() + args.timeout
        while time.monotonic() < deadline:
            if owner.poll() is not None: verdict = 'QEMU ended early'; break
            text = serial.read_text(errors='replace') if serial.exists() else ''
            if 'PANIC_HEX:' in text or 'KERNEL PANIC' in text: verdict = 'kernel panic'; break
            if 'MSG_PEEK_FAILED' in text: verdict = 'guest failure'; break
            if 'MSG_PEEK_OK' in text: verdict = 'pass'; break
            if nic is None and f'MSG_PEEK_LISTEN {GUEST_PORT}' in text:
                try:
                    nic = stream_body(port).decode(errors='replace')
                except Exception as error:  # the guest verdict decides; keep the cause
                    nic = f'error: {error}'
            time.sleep(.2)
        else:
            verdict = 'timeout'
        if verdict == 'pass' and nic != '+': verdict = f'nic session {nic!r}'
    finally:
        if owner.poll() is None:
            owner.terminate()
            try: owner.wait(timeout=20)
            except subprocess.TimeoutExpired: owner.kill(); owner.wait()
        log.close()
    text = serial.read_text(errors='replace') if serial.exists() else ''
    lines = [l for l in text.splitlines() if 'MSG_PEEK' in l or 'PANIC' in l][-60:]
    result = {'verdict': verdict, 'nic': nic, 'lines': lines}
    (base / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    for line in lines: print(line)
    print('MSG_PEEK_QEMU', verdict.upper().replace(' ', '_'), flush=True)
    return 0 if verdict == 'pass' else 1


if __name__ == '__main__':
    sys.exit(main())
