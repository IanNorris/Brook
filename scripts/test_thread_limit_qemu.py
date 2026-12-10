#!/usr/bin/env python3
"""QEMU reproducer for thread/process creation failures (src/tests/test_thread_limit_guest).

Boots the given Release build with a RAM disk, runs tlprobe as uid 1000 and
prints every TLP_ line plus any [nomem]/[clone-fail] kernel line. The default
"suite" mode drives pthread, raw clone, clone3, a Wine-style thread
(pipe + MAP_NORESERVE reserve + mprotect + clone3) and fork to exhaustion,
then thread churn, then pthread again to show the IDs came back.

Run inside nix-shell, one QEMU at a time:
  flock /tmp/brook-qemu.lock python3 scripts/test_thread_limit_qemu.py --output DIR [--build B]
"""
import argparse, json, os, shutil, subprocess, sys, time
from pathlib import Path

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / 'scripts'))
from build_rtx_smoke_files import fat_write

UNHEALTHY = ['KERNEL FAULT', 'KERNEL PANIC', 'PANIC_HEX:', 'NESTED EXCEPTION', 'stall-watch #']


def run(*args, **kw):
    subprocess.run(list(map(str, args)), check=True, **kw)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='New directory for the disposable image and logs')
    parser.add_argument('--build', type=Path, default=root / 'build/release')
    parser.add_argument('--smp', default='4')
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--scheduler', choices=('eevdf',))
    parser.add_argument('--timeout', type=float, default=180)
    parser.add_argument('--memory', default='4096', help='Guest MiB (kernel stacks are 256 KiB per task)')
    parser.add_argument('--mode', default='suite', help='tlprobe mode and arguments, e.g. "pthread 900"')
    parser.add_argument('--source', type=Path, default=root / 'src/tests/test_thread_limit_guest/main.c',
                        help='Guest probe source; e.g. src/tests/test_compat_errno_guest/main.c with --mode compat')
    args = parser.parse_args()
    base = args.output.resolve(); base.mkdir(parents=True, exist_ok=False)
    elf = base / 'TLPROBE.ELF'
    run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
        args.source.resolve(), '-o', elf, '-lpthread')
    probe = base / 'probe'
    scheduler = ['--driver', 'sched_eevdf'] if args.scheduler else []
    run(sys.executable, root / 'scripts/make_uefi_probe.py', '--build', args.build, '--output', probe,
        '--display-width', '800', '--display-height', '600', *scheduler)
    initrd = base / 'INITRD.IMG'; shutil.copy2(probe / 'payload/INITRD.IMG', initrd)
    fat_write(initrd, 'BOOT/TLPROBE.ELF', elf.read_bytes())
    policy = 'sched eevdf\n' if args.scheduler else ''
    script = 'set wm\nset vfb none\n' + policy + 'kconsole\nrun --console --uid 1000 /boot/TLPROBE.ELF ' + args.mode + '\n'
    fat_write(initrd, 'BOOT/INIT.RC', script.encode())
    disk = probe / 'probe.raw'
    run('mcopy', '-o', '-i', str(disk) + '@@1048576', initrd, '::INITRD.IMG')
    vars_fd = base / 'VARS.fd'; shutil.copy2(os.environ['OVMF_VARS'], vars_fd); vars_fd.chmod(0o600)
    serial = base / 'serial.log'
    cpu = 'host' if args.accel == 'kvm' else 'max'
    argv = ['qemu-system-x86_64', '-machine', 'q35', '-accel', args.accel, '-cpu', cpu, '-smp', args.smp, '-m', args.memory,
            '-nodefaults', '-display', 'none', '-nic', 'none', '-serial', 'file:' + str(serial), '-no-reboot',
            '-drive', 'if=pflash,format=raw,readonly=on,file=' + os.environ['OVMF_CODE'],
            '-drive', 'if=pflash,format=raw,file=' + str(vars_fd), '-device', 'VGA',
            '-drive', 'if=none,id=stick,format=raw,readonly=on,file=' + str(disk),
            '-device', 'qemu-xhci,id=usbc', '-device', 'usb-storage,bus=usbc.0,drive=stick,bootindex=1']
    (base / 'argv.json').write_text(json.dumps(argv, indent=2))
    log = (base / 'qemu.log').open('x'); owner = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
    verdict = 'timeout'
    try:
        deadline = time.monotonic() + args.timeout
        while time.monotonic() < deadline:
            if owner.poll() is not None: verdict = 'QEMU ended early'; break
            text = serial.read_text(errors='replace') if serial.exists() else ''
            if 'PANIC_HEX:' in text or 'KERNEL PANIC' in text or 'KERNEL FAULT' in text: verdict = 'kernel panic'; break
            if 'TLP_DONE mode=' in text: verdict = 'done'; break
            time.sleep(.2)
    finally:
        if owner.poll() is None:
            owner.terminate()
            try: owner.wait(timeout=20)
            except subprocess.TimeoutExpired: owner.kill(); owner.wait()
        log.close()
    text = serial.read_text(errors='replace') if serial.exists() else ''
    result = {'verdict': verdict, 'mode': args.mode, 'build': str(args.build)}
    lines = [l for l in text.splitlines() if l.startswith('TLP_') or '[nomem]' in l or '[clone-fail]' in l]
    for line in lines: print(line)
    result['results'] = [l for l in lines if l.startswith('TLP_RESULT')]
    result['unhealthy'] = [m for m in UNHEALTHY if m in text]
    (base / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result))
    print('THREAD_LIMIT_QEMU', verdict.upper().replace(' ', '_'), flush=True)
    passed = verdict == 'done' and not result['unhealthy']
    if args.mode in ('task-capacity', 'compat'):
        passed &= f'TLP_DONE mode={args.mode} rc=0' in lines
    return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
