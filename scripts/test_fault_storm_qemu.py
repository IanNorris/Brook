#!/usr/bin/env python3
"""QEMU check that a storm of user faults does not stall the machine
(src/tests/test_fault_storm_guest).

A process takes handled SIGSEGVs from three threads for 3.5 s while a fourth
unmaps memory, then 60 processes die of unhandled #PF/#UD/#BP. Passes when the
guest's 1 ms heartbeat never ran more than 100 ms late, the kernel reported no
stall, panic or long TLB wait, the FAULT_SIG records are present and
rate-limited, and (default mode) none of the forensic dump reached the log.
--verbose boots with `set faultdump verbose` and expects the dump instead.

Run inside nix-shell after building Release, one QEMU at a time:
  flock /tmp/brook-qemu.lock python3 scripts/test_fault_storm_qemu.py --output DIR
"""
import argparse, json, math, os, re, shutil, subprocess, sys, time
from pathlib import Path

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / 'scripts'))
from build_rtx_smoke_files import fat_write

VERBOSE_ONLY = ['full register dump', 'USER_RBP_CHAIN', '[SIG] Delivering', 'BRO-194 addr-space map',
                '=== EXCEPTION ===', 'POISON-ORIGIN', 'page table walk']
UNHEALTHY = ['KERNEL FAULT', 'KERNEL PANIC', 'PANIC_HEX:', 'NESTED EXCEPTION', 'stall-watch #', 'TLB_SHOOTDOWN: cpu']
SIGNAL_BURST, FATAL_BURST = 4, 8  # fault_dump_policy.h, per 1000 ms


def run(*args, **kw):
    subprocess.run(list(map(str, args)), check=True, **kw)


def fields(line):
    return dict(part.split('=', 1) for part in line.split()[1:] if '=' in part)


def verify(text, verbose):
    lines = text.splitlines()
    for marker in UNHEALTHY:
        assert marker not in text, f'kernel reported: {marker}'
    beat = fields(next(l for l in lines if l.startswith('STORM_HEARTBEAT ')))
    result = {'heartbeat': beat, 'serial_bytes': len(text)}
    if verbose:
        # The dump is lossy by design here: it is produced far faster than the
        # 64 KiB tail drains, and raw exception bytes interleave with other
        # lines. Only its presence is checked.
        for marker in ['full register dump', 'USER_RBP_CHAIN', '=== EXCEPTION ===', 'page table walk',
                       '=== KILLING PROCESS ===']:
            assert marker in text, f'verbose dump missing: {marker}'
        return result
    for marker in VERBOSE_ONLY:
        assert marker not in text, f'forensic dump in default mode: {marker}'
    handled = fields(next(l for l in lines if l.startswith('STORM_HANDLED ')))
    fatal = fields(next(l for l in lines if l.startswith('STORM_FATAL ')))
    children = {int(fields(l)['pid']): int(fields(l)['sig']) for l in lines if l.startswith('STORM_FATAL_CHILD ')}
    assert len(children) == int(fatal['children']), children
    pid = int(handled['pid'])
    signals = [fields(l) for l in lines if l.startswith('FAULT_SIG ')]
    mine = [s for s in signals if int(s['pid']) == pid]
    windows = math.ceil(int(handled['elapsed_ms']) / 1000) + 1
    # Handled faults: logged, attributed, and capped per window with a count.
    assert SIGNAL_BURST <= len(mine) <= SIGNAL_BURST * windows, (len(mine), windows)
    assert all(s['sig'] == '11' and s['handler'] == '1' and s['via'] == 'fault' for s in mine), mine
    suppressed = sum(int(fields(l)['count']) for l in lines
                     if l.startswith('FAULT_SIG_SUPPRESSED ') and int(fields(l)['pid']) == pid)
    assert 0 < suppressed <= int(handled['faults']) - SIGNAL_BURST, (suppressed, handled)
    # Fatal faults: every child has its FAULT_SIG record unless the queue said it dropped some.
    lost = sum(int(fields(l)['queue']) for l in lines if l.startswith('FAULT_SIG_LOST '))
    recorded = {int(s['pid']) for s in signals if s['handler'] == '0'} & set(children)
    assert len(recorded) + lost >= len(children), (len(recorded), lost)
    for s in signals:
        if int(s['pid']) in children:
            assert int(s['sig']) == children[int(s['pid'])], s
    summaries = [l for l in lines if '[FAULT] User fault vec=' in l]
    fatal_windows = math.ceil(int(fatal['elapsed_ms']) / 1000) + 1
    assert 1 <= len(summaries) <= FATAL_BURST * fatal_windows, (len(summaries), fatal_windows)
    assert all(re.search(r'vec=(14|6|3) err=0x[0-9a-f]+ rip=0x[0-9a-f]+ pid=\d+ ', l) for l in summaries), summaries
    killed = [l for l in lines if '=== KILLING PROCESS ===' in l]
    assert len(killed) == len(summaries), (len(killed), len(summaries))
    hidden = sum(int(m.group(1)) for m in re.finditer(r'User fault summaries suppressed=(\d+)', text))
    assert len(summaries) + hidden <= len(children)
    result.update({'handled': handled, 'fatal': fatal, 'fault_sig_handled': len(mine),
                   'fault_sig_suppressed': suppressed, 'fault_sig_fatal_pids': len(recorded),
                   'fault_sig_lost': lost, 'fatal_summaries': len(summaries),
                   'fatal_summaries_suppressed': hidden})
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='New directory for the disposable image and logs')
    parser.add_argument('--build', type=Path, default=root / 'build/release')
    parser.add_argument('--smp', default='4')
    parser.add_argument('--timeout', type=float, default=180)
    parser.add_argument('--verbose', action='store_true', help='Boot with the forensic dumps switched on')
    parser.add_argument('--no-content-check', action='store_true',
                        help='Only require STORM_PASS and a healthy kernel (for kernels without the default-off dump)')
    args = parser.parse_args()
    base = args.output.resolve(); base.mkdir(parents=True, exist_ok=False)
    elf = base / 'FSTORM.ELF'
    run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
        root / 'src/tests/test_fault_storm_guest/main.c', '-o', elf, '-lpthread')
    probe = base / 'probe'
    run(sys.executable, root / 'scripts/make_uefi_probe.py', '--build', args.build, '--output', probe,
        '--display-width', '800', '--display-height', '600')
    initrd = base / 'INITRD.IMG'; shutil.copy2(probe / 'payload/INITRD.IMG', initrd)
    fat_write(initrd, 'BOOT/FSTORM.ELF', elf.read_bytes())
    script = 'set wm\nset vfb none\n' + ('set faultdump verbose\n' if args.verbose else '') + \
        'kconsole\nrun --console --uid 1000 /boot/FSTORM.ELF\n'
    fat_write(initrd, 'BOOT/INIT.RC', script.encode())
    disk = probe / 'probe.raw'
    run('mcopy', '-o', '-i', str(disk) + '@@1048576', initrd, '::INITRD.IMG')
    vars_fd = base / 'VARS.fd'; shutil.copy2(os.environ['OVMF_VARS'], vars_fd); vars_fd.chmod(0o600)
    serial = base / 'serial.log'
    argv = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'kvm', '-cpu', 'host', '-smp', args.smp, '-m', '2048',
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
            if 'STORM_FAIL ' in text: verdict = 'guest failure'; break
            if '\nSTORM_PASS' in text: verdict = 'pass'; break
            time.sleep(.2)
    finally:
        if owner.poll() is None:
            owner.terminate()
            try: owner.wait(timeout=20)
            except subprocess.TimeoutExpired: owner.kill(); owner.wait()
        log.close()
    text = serial.read_text(errors='replace') if serial.exists() else ''
    result = {'verdict': verdict, 'verbose': args.verbose}
    for line in text.splitlines():
        if line.startswith(('STORM_HANDLED', 'STORM_FATAL ', 'STORM_HEARTBEAT', 'STORM_FAIL', 'STORM_PASS')): print(line)
    if verdict == 'pass' and not args.no_content_check:
        try:
            result.update(verify(text, args.verbose))
        except (AssertionError, StopIteration, KeyError, ValueError) as error:
            result['verdict'] = verdict = 'log check failed'; result['error'] = repr(error)
    (base / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result))
    print('FAULT_STORM_QEMU', verdict.upper().replace(' ', '_'), flush=True)
    return 0 if verdict == 'pass' else 1


if __name__ == '__main__':
    sys.exit(main())
