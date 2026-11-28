#!/usr/bin/env python3
"""Verify fatal-signal diagnostics in a disposable offline q35 guest."""
import argparse
from collections import defaultdict
import json
import os
from pathlib import Path
import shutil
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]


def run(*argv, **kwargs):
    return subprocess.run(argv, check=True, **kwargs)


def verify(serial):
    children, images = {}, {}
    events = defaultdict(list)
    for line in serial.splitlines():
        if line.startswith('FAULT_TEST_CHILD '):
            _, name, pid = line.split()
            children[name] = int(pid)
        elif line.startswith(('FAULT_SIG ', 'FAULT_SIG_IMAGE ')):
            entries = dict(field.split('=', 1) for field in line.split()[1:])
            if line.startswith('FAULT_SIG '):
                events[int(entries['pid'])].append(entries)
            else:
                images[entries['id']] = entries
    expected = {
        'caught-segv': (11, 1, 1, 1, 'fault', 1),
        'caught-bus': (7, 2, 1, 1, 'fault', 1),
        'caught-ill': (4, 128, 1, 1, 'fault', 1),
        'caught-abrt': (6, -6, 1, 1, 'return', 1),
        'default-abrt': (6, -6, 0, 0, 'default', 1),
        'fault-trap': (5, 128, 0, 0, 'legacy', 1),
        'fault-fpe': (8, 128, 0, 0, 'legacy', 1),
        'fault-rate': (6, -6, 1, 1, 'return', 4),
        'sent-segv': (11, -6, 1, 1, 'return', 0),
    }
    assert set(children) == set(expected), children
    for name, (signal, code, handler, alt, via, count) in expected.items():
        records = events[children[name]]
        assert len(records) == count, (name, records)
        for event in records:
            assert tuple(int(event[k]) for k in ('sig', 'code', 'handler', 'altstack')) == (signal, code, handler, alt), event
            assert event['via'] == via and int(event['rip'], 16), event
            image = images[event['id']]
            assert image['comm'] == 'FAULT.ELF_0_child', image
    segv = events[children['caught-segv']][0]
    assert int(segv['addr'], 16) == 0x12345000, segv
    ill = events[children['caught-ill']][0]
    assert ill['rip'] == ill['addr'], ill
    assert images[ill['id']]['module'].upper() == 'FAULT.IP', images[ill['id']]
    assert images[ill['id']]['offset'] == '0x1000', images[ill['id']]
    return {name: events[pid] for name, pid in children.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, default=ROOT / 'build/release')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--timeout', type=int, default=80)
    args = parser.parse_args()
    if subprocess.run(['pgrep', '-f', '^([^ ]*/)?(qemu-system-x86_64|vmware-vmx)( |$)'],
                      stdout=subprocess.DEVNULL).returncode == 0:
        parser.error('Another QEMU or VMware guest is active')
    output = args.output.resolve()
    output.mkdir(parents=True)
    guest = output / 'FAULT.ELF'
    run(os.environ['MUSL_CC'], '-static', '-O2', '-Wall', '-Wextra', '-Werror',
        ROOT / 'src/tests/test_fault_signal_guest/main.c', '-o', guest)
    module = output / 'FAULT.IP'
    module.write_bytes(bytes(4096) + b'\x0f\x0b' + bytes(4094))
    boot = output / 'probe'
    run('python3', ROOT / 'scripts/make_uefi_probe.py', '--build', args.build, '--output', boot,
        '--display-width', '800', '--display-height', '600',
        env=dict(os.environ, BROOK_INITRD_KIB='8192'))
    script = output / 'INIT.RC'
    script.write_text('set wm\nset vfb none\nkconsole\nrun --console --uid 1000 /boot/FAULT.ELF\n')
    initrd = boot / 'payload/INITRD.IMG'
    for path in (script, guest, module):
        run('mcopy', '-o', '-i', initrd, path, f'::BOOT/{path.name}')
    disk = boot / 'probe.raw'
    run('mcopy', '-o', '-i', f'{disk}@@1048576', initrd, '::INITRD.IMG')
    vars_file = output / 'VARS.fd'
    shutil.copyfile(os.environ['OVMF_VARS'], vars_file)
    serial = output / 'serial.log'
    kvm = os.access('/dev/kvm', os.R_OK | os.W_OK)
    command = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'kvm' if kvm else 'tcg',
            # The old raw exception UART printer can interleave characters
            # with a worker on another CPU. Use one CPU for a serial oracle.
            '-cpu', 'host' if kvm else 'max', '-smp', '1', '-m', '1024', '-nodefaults', '-display', 'none',
            '-nic', 'none', '-no-reboot', '-device', 'VGA', '-device', 'qemu-xhci,id=usb',
            '-drive', f'if=pflash,format=raw,readonly=on,file={os.environ["OVMF_CODE"]}',
            '-drive', f'if=pflash,format=raw,file={vars_file}',
            '-drive', f'if=none,id=boot,format=raw,readonly=on,file={disk}',
            '-device', 'usb-storage,bus=usb.0,drive=boot,bootindex=1', '-serial', f'file:{serial}']
    (output / 'argv.json').write_text(json.dumps(command, indent=2) + '\n')
    with (output / 'qemu.log').open('wb') as log:
        vm = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + args.timeout
            while vm.poll() is None and time.monotonic() < deadline:
                text = serial.read_text(errors='replace') if serial.exists() else ''
                if '\nFAULT_TEST_PASS\n' in text:
                    proof = verify(text)
                    (output / 'verdict.json').write_text(json.dumps(proof, indent=2) + '\n')
                    print('FAULT_TEST_PASS all nine cases and attribution checks')
                    return
                if 'FAULT_TEST_FAIL ' in text or '=== KERNEL FAULT ===' in text:
                    break
                time.sleep(.15)
            raise RuntimeError(f'Guest test unsuccessful: {serial}')
        finally:
            vm.terminate()
            try:
                vm.wait(timeout=5)
            except subprocess.TimeoutExpired:
                vm.kill()
                vm.wait()


if __name__ == '__main__':
    main()
