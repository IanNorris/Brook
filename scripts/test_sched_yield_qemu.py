#!/usr/bin/env python3
"""QEMU benchmark/check for sched_yield and futex wake latency, toggles on vs off
(src/tests/test_sched_yield_guest, int30p sched-yield-fast / sched-wake-idle).

Run inside nix-shell after building Release, under the QEMU lock. For each mode
it builds a disposable RAM-only probe image whose INIT.RC sets the toggles with
the kernel shell (`sched yield-fast on|off`, `sched wake-idle on|off`) and runs
the guest benchmark for each workload, then boots it headless under KVM and
collects SCHED_YIELD_RESULT lines from the serial log.

Workloads (spinners workers): "idle-cpus" leaves idle vCPUs (BG3 on the RTX:
~1.4 busy CPUs of 12); "saturated" has more runnable threads than vCPUs.

Each image also runs src/tests/test_proc_maps_guest (file-backed
/proc/self/maps lines); PROC_MAPS_OK is required in every mode.

Pass (mode "on" only): every run completes, solo yield p99 < 200 us, and with
idle vCPUs yield-to-run p99 < 2 ms, max < 20 ms and wake-to-run p99 < 5 ms.
Mode "off" is the A/B control and is reported, not judged.
"""
import argparse, json, os, re, shutil, subprocess, sys, time
from pathlib import Path

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / 'scripts'))
from build_rtx_smoke_files import fat_write

WORKLOADS = {'idle-cpus': (3, 4), 'saturated': (4, 8)}
MODES = {'on': ('on', 'on'), 'off': ('off', 'off'), 'yield-only': ('on', 'off'), 'wake-only': ('off', 'on')}


def run(*args, **kw):
    subprocess.run(list(map(str, args)), check=True, **kw)


def boot(args, base, mode, elf, maps):
    yield_fast, wake_idle = MODES[mode]
    out = base / mode
    probe = out / 'probe'
    run(sys.executable, root / 'scripts/make_uefi_probe.py', '--build', args.build, '--output', probe,
        '--driver', 'e1000', '--usb-read-only', '--display-width', '800', '--display-height', '600')
    initrd = out / 'INITRD.IMG'; shutil.copy2(probe / 'payload/INITRD.IMG', initrd)
    fat_write(initrd, 'BOOT/SCHEDYLD.ELF', elf.read_bytes())
    fat_write(initrd, 'BOOT/MAPS.ELF', maps.read_bytes())
    rc = f'set wm\nset vfb none\nkconsole\nsched yield-fast {yield_fast}\nsched wake-idle {wake_idle}\n'
    rc += 'run /boot/MAPS.ELF /boot/SCHEDYLD.ELF\n'
    loads = ' '.join(f'{name}={s}:{w}' for name, (s, w) in WORKLOADS.items())
    rc += f'run /boot/SCHEDYLD.ELF {mode} {args.seconds} {args.work_us} {loads}\n'
    fat_write(initrd, 'BOOT/INIT.RC', rc.encode())
    disk = probe / 'probe.raw'
    run('mcopy', '-o', '-i', str(disk) + '@@1048576', initrd, '::INITRD.IMG')
    vars_fd = out / 'VARS.fd'; shutil.copy2(os.environ['OVMF_VARS'], vars_fd); vars_fd.chmod(0o600)
    serial = out / 'serial.log'
    argv = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'kvm', '-cpu', 'host', '-smp', args.smp,
            '-m', '2048', '-nodefaults', '-display', 'none', '-serial', 'file:' + str(serial), '-no-reboot',
            '-drive', 'if=pflash,format=raw,readonly=on,file=' + os.environ['OVMF_CODE'],
            '-drive', 'if=pflash,format=raw,file=' + str(vars_fd), '-device', 'VGA',
            '-drive', 'if=none,id=stick,format=raw,readonly=on,file=' + str(disk),
            '-device', 'qemu-xhci,id=usbc', '-device', 'usb-storage,bus=usbc.0,drive=stick,bootindex=1',
            '-device', 'pcie-root-port,chassis=1,slot=1,id=nicbus',
            '-device', 'e1000e,bus=nicbus,netdev=lan', '-netdev', 'user,id=lan,restrict=on']
    (out / 'argv.json').write_text(json.dumps(argv, indent=2))
    log = (out / 'qemu.log').open('x'); owner = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
    verdict, results = None, {}
    try:
        deadline = time.monotonic() + args.timeout
        while time.monotonic() < deadline:
            if owner.poll() is not None: verdict = 'QEMU ended early'; break
            text = serial.read_text(errors='replace') if serial.exists() else ''
            if 'PANIC_HEX:' in text or 'KERNEL PANIC' in text: verdict = 'kernel panic'; break
            if 'SCHED_YIELD_FAILED' in text: verdict = 'guest failure'; break
            if 'PROC_MAPS_FAILED' in text: verdict = 'proc maps failure'; break
            if re.search(rf'SCHED_YIELD_DONE {re.escape(mode)}\s', text) and 'PROC_MAPS_OK' in text:
                verdict = 'done'; break
            time.sleep(.5)
        else:
            verdict = 'timeout'
    finally:
        if owner.poll() is None:
            owner.terminate()
            try: owner.wait(timeout=20)
            except subprocess.TimeoutExpired: owner.kill(); owner.wait()
        log.close()
    text = serial.read_text(errors='replace') if serial.exists() else ''
    for m in re.finditer(r'SCHED_YIELD_RESULT (\S+) (\{.*\})', text):
        try: results[m.group(1).split(':', 1)[1]] = json.loads(m.group(2))
        except json.JSONDecodeError: pass
    toggles = [l.strip() for l in text.splitlines() if l.startswith('sched ') or 'SCHED: topology' in l
               or 'SCHED: sched-' in l or 'PROC_MAPS' in l]
    shutil.rmtree(probe, ignore_errors=True); initrd.unlink(missing_ok=True)
    return {'verdict': verdict, 'toggles': toggles, 'results': results}


def judge(mode, run_):
    problems = []
    if run_['verdict'] != 'done': problems.append(run_['verdict'])
    if mode != 'on': return problems
    for name in WORKLOADS:
        r = run_['results'].get(name)
        if not r: problems.append(f'{name}: no result'); continue
        if r['solo_yield_us']['p99'] >= 200: problems.append(f'{name}: solo yield p99 {r["solo_yield_us"]["p99"]}')
        if name == 'idle-cpus':
            if r['yield_us']['p99'] >= 2000: problems.append(f'{name}: yield p99 {r["yield_us"]["p99"]}')
            if r['yield_us']['max'] >= 20000: problems.append(f'{name}: yield max {r["yield_us"]["max"]}')
            if r['wake_to_run_us']['p99'] >= 5000: problems.append(f'{name}: wake p99 {r["wake_to_run_us"]["p99"]}')
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='New directory for images and logs')
    parser.add_argument('--build', type=Path, default=root / 'build/release')
    parser.add_argument('--smp', default='8,sockets=1,cores=4,threads=2')
    parser.add_argument('--seconds', type=int, default=4)
    parser.add_argument('--work-us', type=int, default=200)
    parser.add_argument('--modes', default='on,off')
    parser.add_argument('--timeout', type=float, default=240)
    args = parser.parse_args()
    base = args.output.resolve(); base.mkdir(parents=True, exist_ok=False)
    elf = base / 'SCHEDYLD.ELF'
    run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
        root / 'src/tests/test_sched_yield_guest/main.c', '-o', elf, '-lpthread')
    maps = base / 'MAPS.ELF'
    run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
        root / 'src/tests/test_proc_maps_guest/main.c', '-o', maps)
    summary, failed = {'smp': args.smp, 'seconds': args.seconds, 'work_us': args.work_us, 'modes': {}}, False
    for mode in args.modes.split(','):
        (base / mode).mkdir()
        result = boot(args, base, mode, elf, maps)
        result['problems'] = judge(mode, result)
        failed |= bool(result['problems'])
        summary['modes'][mode] = result
        for name, r in result['results'].items():
            print(f"{mode:10s} {name:10s} jobs/s {r['jobs_per_s']:8.1f} | solo yield p50/p99/max "
                  f"{r['solo_yield_us']['p50']}/{r['solo_yield_us']['p99']}/{r['solo_yield_us']['max']} | "
                  f"yield-to-run p50/p99/max {r['yield_us']['p50']}/{r['yield_us']['p99']}/{r['yield_us']['max']} | "
                  f"wake-to-run p50/p99/max {r['wake_to_run_us']['p50']}/{r['wake_to_run_us']['p99']}/"
                  f"{r['wake_to_run_us']['max']} | job p50/p99/max {r['job_us']['p50']}/{r['job_us']['p99']}/"
                  f"{r['job_us']['max']} us", flush=True)
        if result['problems']: print(mode, 'PROBLEMS', result['problems'], flush=True)
    (base / 'result.json').write_text(json.dumps(summary, indent=2) + '\n')
    print('SCHED_YIELD_QEMU', 'FAIL' if failed else 'PASS', flush=True)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
