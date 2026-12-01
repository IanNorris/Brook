#!/usr/bin/env python3
"""QEMU check that SIGKILL, exit_group and a thread's fatal signal end every
blocking wait (src/tests/test_fatal_wake_guest).

Run inside nix-shell after building Release. Builds the guest test, a
disposable RAM-only probe image (e1000e NIC on restricted QEMU user
networking; the test itself uses loopback) and boots it headless under KVM.
Waits for FATAL_WAKE_OK, a failure, a panic or a timeout. A Linux run of the
same guest binary is the oracle.
"""
import argparse, json, os, re, shutil, subprocess, sys, time
from pathlib import Path

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / 'scripts'))
from build_rtx_smoke_files import fat_write


def run(*args, **kw):
    subprocess.run(list(map(str, args)), check=True, **kw)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='New directory for the disposable image and logs')
    parser.add_argument('--build', type=Path, default=root / 'build/release')
    parser.add_argument('--smp', default='4')
    parser.add_argument('--timeout', type=float, default=180)
    args = parser.parse_args()
    base = args.output.resolve(); base.mkdir(parents=True, exist_ok=False)
    elf = base / 'FATALWK.ELF'
    run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
        root / 'src/tests/test_fatal_wake_guest/main.c', '-o', elf, '-lpthread')
    probe = base / 'probe'
    run(sys.executable, root / 'scripts/make_uefi_probe.py', '--build', args.build, '--output', probe,
        '--driver', 'e1000', '--usb-read-only', '--display-width', '800', '--display-height', '600')
    initrd = base / 'INITRD.IMG'; shutil.copy2(probe / 'payload/INITRD.IMG', initrd)
    fat_write(initrd, 'BOOT/FATALWK.ELF', elf.read_bytes())
    fat_write(initrd, 'BOOT/INIT.RC', b'set wm\nset vfb none\nkconsole\nrun /boot/FATALWK.ELF\n')
    disk = probe / 'probe.raw'
    run('mcopy', '-o', '-i', str(disk) + '@@1048576', initrd, '::INITRD.IMG')
    vars_fd = base / 'VARS.fd'; shutil.copy2(os.environ['OVMF_VARS'], vars_fd); vars_fd.chmod(0o600)
    serial = base / 'serial.log'
    argv = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'kvm', '-cpu', 'host', '-smp', args.smp, '-m', '2048',
            '-nodefaults', '-display', 'none', '-serial', 'file:' + str(serial), '-no-reboot',
            '-drive', 'if=pflash,format=raw,readonly=on,file=' + os.environ['OVMF_CODE'],
            '-drive', 'if=pflash,format=raw,file=' + str(vars_fd), '-device', 'VGA',
            '-drive', 'if=none,id=stick,format=raw,readonly=on,file=' + str(disk),
            '-device', 'qemu-xhci,id=usbc', '-device', 'usb-storage,bus=usbc.0,drive=stick,bootindex=1',
            '-device', 'pcie-root-port,chassis=1,slot=1,id=nicbus',
            '-device', 'e1000e,bus=nicbus,netdev=lan', '-netdev', 'user,id=lan,restrict=on']
    (base / 'argv.json').write_text(json.dumps(argv, indent=2))
    log = (base / 'qemu.log').open('x'); owner = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
    verdict = None
    try:
        deadline = time.monotonic() + args.timeout
        while time.monotonic() < deadline:
            if owner.poll() is not None: verdict = 'QEMU ended early'; break
            text = serial.read_text(errors='replace') if serial.exists() else ''
            if 'PANIC_HEX:' in text or 'KERNEL PANIC' in text: verdict = 'kernel panic'; break
            final = re.search(r'FATAL_WAKE_(OK|FAILED) \(', text)
            if final: verdict = 'pass' if final.group(1) == 'OK' else 'guest failure'; break
            time.sleep(.2)
        else:
            verdict = 'timeout'
    finally:
        if owner.poll() is None:
            owner.terminate()
            try: owner.wait(timeout=20)
            except subprocess.TimeoutExpired: owner.kill(); owner.wait()
        log.close()
    text = serial.read_text(errors='replace') if serial.exists() else ''
    if verdict == 'pass' and 'FATAL_WAKE_FAILED' in text: verdict = 'guest failure'
    lines = [l for l in text.splitlines() if 'FATAL_WAKE' in l or 'PANIC' in l][-60:]
    result = {'verdict': verdict, 'lines': lines}
    (base / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    for line in lines: print(line)
    print('FATAL_WAKE_QEMU', verdict.upper().replace(' ', '_'), flush=True)
    return 0 if verdict == 'pass' else 1


if __name__ == '__main__':
    sys.exit(main())
