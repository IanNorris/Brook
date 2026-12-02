#!/usr/bin/env python3
"""Boot required-module failure cases on disposable RTX-style GPT USB images."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

from boot_module_requirements import validate_initrd
from build_rtx_smoke_files import fat_write, loader_config, stick_set

ROOT = Path(__file__).resolve().parents[1]
FAILURE = 'Required scheduler policy eevdf unavailable'


def run(*command):
    subprocess.run([str(arg) for arg in command], check=True)


def prepare(args, output, case):
    probe = output / 'probe'
    run(sys.executable, ROOT / 'scripts/make_uefi_probe.py', '--build', args.build, '--output', probe,
        '--driver', 'xhci', '--driver', 'sched_eevdf', '--usb-read-only')
    good = probe / 'payload/INITRD.IMG'
    kernel = probe / 'payload/KERNEL/BROOK.ELF'
    broken = output / 'INITRD.IMG'
    fat_write(good, 'ETC/boot-stick-update', b'1\n')
    fat_write(good, 'ETC/hardware-payload-id', b'module-known-good\n')
    fat_write(good, 'ETC/sched-policy-eevdf', b'1\n')
    validate_initrd(good)
    shutil.copyfile(good, broken)
    run('mdel', '-i', broken, '::DRIVERS/SCHED_EEVDF.MOD')
    bad_id = 'module-trial' if case == 'trial' else 'module-known-good'
    fat_write(broken, 'ETC/hardware-payload-id', (bad_id + '\n').encode())
    if case != 'trial':
        run('mdel', '-i', broken, '::ETC/sched-policy-eevdf')
        directive = 'sched eevdf' + (' --optional' if case == 'optional' else '')
        if case == 'optional':
            directive += '\nmodload /drivers/missing.mod --optional'
        fat_write(broken, 'BOOT/INIT.RC', f'{directive}\nset wm\nset vfb none\nkconsole\n'.encode())

    if case == 'optional':
        validate_initrd(broken)
    else:
        try:
            validate_initrd(broken)
        except ValueError as error:
            if 'required module missing' not in str(error) or 'sched_eevdf.mod' not in str(error):
                raise
            print(f'BUILDER_REJECTED {case}: {error}', flush=True)
        else:
            raise AssertionError('builder accepted the missing required policy')

    disk = probe / 'probe.raw'
    esp = str(disk) + '@@1048576'
    run('mlabel', '-i', esp, '::BROOK_RTX')
    fat_write(esp, 'BROOK.CFG', loader_config(800, 600))
    fat_write(esp, 'SET.BIN', stick_set(kernel.read_bytes(), broken.read_bytes(), bad_id))
    run('mcopy', '-o', '-i', esp, broken, '::INITRD.IMG')
    if case == 'trial':
        run('mmd', '-i', esp, '::PREV', '::PREV/KERNEL')
        run('mcopy', '-i', esp, kernel, '::PREV/KERNEL/BROOK.ELF')
        run('mcopy', '-i', esp, good, '::PREV/INITRD.IMG')
        fat_write(esp, 'PREV/SET.BIN', stick_set(kernel.read_bytes(), good.read_bytes(), 'module-known-good'))
        fat_write(esp, 'TRIAL.BIN', bad_id.encode())
    return disk, esp


def boot(args, output, case):
    output.mkdir()
    disk, esp = prepare(args, output, case)
    serial = output / 'serial.log'
    variables = output / 'VARS.fd'
    shutil.copyfile(os.environ['OVMF_VARS'], variables)
    argv = [
        'qemu-system-x86_64', '-machine', 'q35', '-accel', 'kvm', '-cpu', 'host',
        '-smp', '4', '-m', '2048', '-nodefaults', '-display', 'none', '-device', 'VGA',
        '-serial', f'file:{serial}', '-fw_cfg', 'name=opt/brook/power,string=q35-reset',
        '-drive', f'if=pflash,format=raw,readonly=on,file={os.environ["OVMF_CODE"]}',
        '-drive', f'if=pflash,format=raw,file={variables}',
        '-drive', f'if=none,id=stick,format=raw,file={disk}',
        '-device', 'qemu-xhci,id=xhci', '-device', 'usb-storage,bus=xhci.0,drive=stick,bootindex=1',
    ]
    with (output / 'qemu.log').open('wb') as log:
        vm = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + args.timeout
            settled_at = None
            while vm.poll() is None and time.monotonic() < deadline:
                text = serial.read_text(errors='replace') if serial.exists() else ''
                assert 'KERNEL PANIC' not in text, f'kernel panic: {serial}'
                if case == 'trial':
                    recovered = f'BOOT_MODULE_PREVIOUS_FAILURE {FAILURE}'
                    if ('BOOT_MODULE_TRIAL_REJECTED fallback=module-known-good persist=0' in text and
                            recovered in text and 'set=prev' in text.lower()):
                        fallback_log = text.split(recovered, 1)[1]
                        if ('SCHED: boot policy requested=eevdf active=eevdf' in fallback_log and
                                'BOOT: desktop presented' in fallback_log):
                            break
                elif 'BOOT: desktop presented' in text:
                    if case == 'optional':
                        assert 'BOOT_MODULE_FAILURE' not in text and 'Failed to switch' in text
                        assert "Failed to load '/drivers/missing.mod'" in text
                    else:
                        assert f'BOOT_MODULE_FAILURE {FAILURE}' in text and 'BOOT_MODULE_DEGRADED' in text
                    assert text.count('BOOT: desktop presented') == 1 and 'BOOT_MODULE_TRIAL_REJECTED' not in text
                    if settled_at is None:
                        settled_at = time.monotonic()
                    elif time.monotonic() >= settled_at + 4:
                        break
                time.sleep(.25)
            else:
                raise AssertionError(f'{case} did not settle: {serial}')
        finally:
            if vm.poll() is None:
                vm.terminate()
                vm.wait(timeout=10)
    if case == 'trial':
        record = subprocess.check_output(['mtype', '-i', esp, '::BOOTFAIL.BIN'])
        assert record.split(b'\0', 1)[0] == FAILURE.encode(), record
    print(f'BOOT_REQUIRED_MODULES_PASS {case}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, default=ROOT / 'build/release')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cases', default='trial,known-good,optional')
    parser.add_argument('--timeout', type=float, default=90)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    for case in args.cases.split(','):
        if case not in {'trial', 'known-good', 'optional'}:
            parser.error(f'unknown case: {case}')
        boot(args, args.output / case, case)


if __name__ == '__main__':
    main()
