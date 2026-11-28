#!/usr/bin/env python3
"""Headless, offline rejection gate for the NVIDIA source peer AUTH syscall."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]


def run(*args):
    subprocess.run([str(a) for a in args], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--allow-concurrent-qemu', action='store_true',
                        help='allow this bounded 1 GiB gate beside another QEMU after checking resources')
    args = parser.parse_args()
    for name in ('MUSL_CC', 'OVMF_CODE', 'OVMF_VARS'):
        if not os.environ.get(name):
            parser.error('run in nix-shell')
    active = subprocess.run(['pgrep', '-af', '^([^ ]*/)?(qemu-system-x86_64|vmware-vmx)( |$)'], capture_output=True, text=True)
    if active.returncode == 0 and (not args.allow_concurrent_qemu or 'vmware-vmx' in active.stdout):
        parser.error('another guest is active\n' + active.stdout)
    if active.returncode == 0:
        print('Concurrent QEMU recorded for this 1 GiB gate:\n' + active.stdout, file=sys.stderr)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    binary = out / 'NVAUTH.ELF'
    run(os.environ['MUSL_CC'], '-static', '-O2', '-Wall', '-Wextra', '-Werror',
        '-I', ROOT / 'src/shared', ROOT / 'scripts/workloads/nv_source_auth_probe.c', '-o', binary)
    run('python3', ROOT / 'scripts/make_uefi_probe.py', '--build', args.build.resolve(),
        '--output', out / 'probe', '--display-width', '800', '--display-height', '600')
    initrd = out / 'probe/payload/INITRD.IMG'
    run('mcopy', '-i', initrd, binary, '::BOOT/NVAUTH.ELF')
    startup = out / 'INIT.RC'
    startup.write_text('set wm\nset vfb none\nkconsole\nrun --console --uid 1000 /boot/NVAUTH.ELF\n')
    run('mcopy', '-o', '-i', initrd, startup, '::BOOT/INIT.RC')
    disk = out / 'probe/probe.raw'
    run('mcopy', '-o', '-i', str(disk) + '@@1048576', initrd, '::INITRD.IMG')
    variables = out / 'VARS.fd'
    shutil.copyfile(os.environ['OVMF_VARS'], variables)
    serial = out / 'serial.log'
    command = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'kvm', '-cpu', 'host',
               '-smp', '4', '-m', '1024', '-nodefaults', '-display', 'none',
               '-serial', f'file:{serial}', '-monitor', 'none', '-nic', 'none', '-no-reboot',
               '-device', 'VGA', '-drive', 'if=pflash,format=raw,readonly=on,file=' + os.environ['OVMF_CODE'],
               '-drive', f'if=pflash,format=raw,file={variables}',
               '-drive', f'if=none,id=boot,format=raw,snapshot=on,file={disk}',
               '-device', 'ide-hd,bus=ide.0,drive=boot,bootindex=1']
    (out / 'argv.json').write_text(json.dumps(command, indent=2) + '\n')
    text = ''
    with (out / 'qemu.log').open('w') as log:
        guest = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 60
            while time.monotonic() < deadline and guest.poll() is None:
                text = serial.read_text(errors='replace') if serial.exists() else ''
                if any(marker in text for marker in ('NV_SOURCE_AUTH_PASS', 'NV_SOURCE_AUTH_FAIL', 'KERNEL PANIC', 'PANIC_HEX:')):
                    break
                time.sleep(0.2)
        finally:
            if guest.poll() is None:
                guest.terminate()
                try:
                    guest.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    guest.kill()
                    guest.wait()
    passed = 'NV_SOURCE_AUTH_PASS' in text and not any(m in text for m in ('NV_SOURCE_AUTH_FAIL', 'KERNEL PANIC', 'PANIC_HEX:'))
    result = dict(passed=passed, kernel_sha256=hashlib.sha256((args.build / 'kernel/BROOK.elf').read_bytes()).hexdigest(),
                  probe_sha256=hashlib.sha256(binary.read_bytes()).hexdigest(), network=False, bridge=False,
                  concurrent_guests=active.stdout.splitlines(),
                  lines=[line for line in text.splitlines() if 'NV_SOURCE_AUTH_' in line])
    (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result, indent=2))
    return not passed


if __name__ == '__main__':
    raise SystemExit(main())
