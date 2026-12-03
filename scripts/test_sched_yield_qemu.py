#!/usr/bin/env python3
"""QEMU benchmark/check for sched_yield and futex wake latency, toggles on vs off
(src/tests/test_sched_yield_guest, int30p sched-yield-fast / sched-wake-idle).

Run inside nix-shell after building Release, under the QEMU lock. Each arm
boots a disposable RAM-only probe with the production policy marker and a
kept feature journal. The journal selects RR or the image default (EEVDF)
and supplies the yield and wake toggles that startup applies before any
workload runs. The harness checks the resulting boot log and collects the
SCHED_YIELD_RESULT lines from the benchmark.

Workloads (spinners workers): "idle-cpus" leaves idle vCPUs (BG3 on the RTX:
~1.4 busy CPUs of 12); "saturated" has more runnable threads than vCPUs.

Each image also runs src/tests/test_proc_maps_guest (file-backed
/proc/self/maps lines); PROC_MAPS_OK is required in every mode.

Pass (mode "on" only): every run completes, solo yield p99 < 200 us, and with
idle vCPUs yield-to-run p99 < 2 ms, max < 20 ms and wake-to-run p99 < 5 ms.
Mode "off" is the A/B control and is reported, not judged. TCG runs verify
boot selection and workload completion, with timing reported for reference.
"""
import argparse, hashlib, json, os, re, shutil, struct, subprocess, sys, time, uuid, zlib
from pathlib import Path

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / 'scripts'))
from build_rtx_smoke_files import fat_write, loader_config, stick_set

WORKLOADS = {'idle-cpus': (3, 4), 'saturated': (4, 8)}
MODES = {'on': ('on', 'on'), 'off': ('off', 'off'), 'yield-only': ('on', 'off'), 'wake-only': ('off', 'on')}


def run(*args, **kw):
    subprocess.run(list(map(str, args)), check=True, **kw)


def write_feature_overrides(disk, esp, values):
    # Seed a kept local record on a disposable GPT ESP. See feature_flags.h
    # (BRKLOC01) and feature_flag_trial.h (BRKFLJR1).
    table = json.loads(subprocess.check_output(['sfdisk', '--json', disk]))
    guid = uuid.UUID(table['partitiontable']['partitions'][0]['uuid']).bytes_le
    payload = ''.join(f'{key}={value}\n' for key, value in values.items()).encode('ascii')
    record = struct.pack('<8sQ16sI4xQ32s', b'BRKLOC01', 1, guid, len(payload), 1,
                         b'qemu-scheduler-test') + payload
    record += struct.pack('<I', zlib.crc32(record))
    ref = struct.pack('<Q32s', 1, hashlib.sha256(record).digest())
    journal = struct.pack('<8sQ', b'BRKFLJR1', 1) + ref + ref + struct.pack('<QI', 1, 3)
    journal += struct.pack('<I', zlib.crc32(journal))
    fat_write(esp, 'FEATL0.CFG', record)
    fat_write(esp, 'FEATJ0.BIN', journal)


def boot(args, out, policy, mode, elf, maps):
    yield_fast, wake_idle = MODES[mode]
    probe = out / 'probe'
    run(sys.executable, root / 'scripts/make_uefi_probe.py', '--build', args.build, '--output', probe,
        '--driver', 'e1000', '--driver', 'sched_eevdf', '--usb-read-only', '--display-width', '800', '--display-height', '600')
    initrd = out / 'INITRD.IMG'; shutil.copy2(probe / 'payload/INITRD.IMG', initrd)
    fat_write(initrd, 'BOOT/SCHEDYLD.ELF', elf.read_bytes())
    fat_write(initrd, 'BOOT/MAPS.ELF', maps.read_bytes())
    fat_write(initrd, 'ETC/sched-policy-eevdf', b'1\n')
    rc = 'set wm\nset vfb none\nkconsole\n'
    rc += 'run /boot/MAPS.ELF /boot/SCHEDYLD.ELF\n'
    loads = ' '.join(f'{name}={s}:{w}' for name, (s, w) in WORKLOADS.items())
    rc += f'run /boot/SCHEDYLD.ELF {mode} {args.seconds} {args.work_us} {loads}\n'
    fat_write(initrd, 'BOOT/INIT.RC', rc.encode())
    disk = probe / 'probe.raw'
    esp = str(disk) + '@@1048576'
    run('mcopy', '-o', '-i', esp, initrd, '::INITRD.IMG')
    fat_write(esp, 'BROOK.CFG', loader_config(800, 600))
    fat_write(esp, 'SET.BIN', stick_set((probe / 'payload/KERNEL/BROOK.ELF').read_bytes(),
                                        initrd.read_bytes(), 'brook-scheduler-test'))
    values = {'sched-yield-fast': yield_fast, 'sched-wake-idle': wake_idle}
    if policy == 'rr':
        values['scheduler-policy'] = 'rr'
    write_feature_overrides(disk, esp, values)
    vars_fd = out / 'VARS.fd'; shutil.copy2(os.environ['OVMF_VARS'], vars_fd); vars_fd.chmod(0o600)
    serial = out / 'serial.log'
    argv = ['qemu-system-x86_64', '-machine', 'q35', '-accel', args.accel,
            '-cpu', 'host' if args.accel == 'kvm' else 'max', '-smp', args.smp,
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
            if re.search(rf'SCHED_YIELD_DONE {re.escape(mode)}\s', text):
                verdict = 'done' if 'PROC_MAPS_OK' in text else 'proc maps failure'; break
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
               or 'SCHED: sched-' in l or 'SCHED: boot policy' in l or 'PROC_MAPS' in l
               or "SCHED: registered policy 'eevdf'" in l or 'features: selected=' in l or l.startswith('SCHED_YIELD_SECCOMP_PASS')]
    if verdict == 'done':
        expected = f'SCHED: boot policy requested={policy} active={policy}'
        if expected not in toggles or not any("SCHED: registered policy 'eevdf'" in line for line in toggles):
            verdict = f'{policy}: missing policy selection or module registration'
        elif 'SCHED_YIELD_SECCOMP_PASS' not in toggles:
            verdict = 'native sched_yield seccomp denial was not observed'
        elif 'features: selected=1' not in toggles or any(
                f'SCHED: {flag}={value} (boot override)' not in toggles
                for flag, value in values.items() if flag != 'scheduler-policy'):
            verdict = 'scheduler flags did not match the selected journal'
    shutil.rmtree(probe, ignore_errors=True); initrd.unlink(missing_ok=True)
    return {'verdict': verdict, 'toggles': toggles, 'results': results}


def judge(mode, run_, timing):
    problems = []
    if run_['verdict'] != 'done': problems.append(run_['verdict'])
    for name in WORKLOADS:
        r = run_['results'].get(name)
        if not r: problems.append(f'{name}: no result'); continue
        if mode != 'on' or not timing: continue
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
    parser.add_argument('--policies', default='rr,eevdf')
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--timeout', type=float, default=240)
    args = parser.parse_args()
    policies = args.policies.split(',')
    modes = args.modes.split(',')
    if not set(policies) <= {'rr', 'eevdf'} or not set(modes) <= MODES.keys():
        parser.error('Unknown policy or mode')
    base = args.output.resolve(); base.mkdir(parents=True, exist_ok=False)
    elf = base / 'SCHEDYLD.ELF'
    run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
        root / 'src/tests/test_sched_yield_guest/main.c', '-o', elf, '-lpthread')
    maps = base / 'MAPS.ELF'
    run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
        root / 'src/tests/test_proc_maps_guest/main.c', '-o', maps)
    summary = {'smp': args.smp, 'seconds': args.seconds, 'work_us': args.work_us,
               'accel': args.accel, 'policies': {}}
    failed = False
    for policy in policies:
        summary['policies'][policy] = {}
        for mode in modes:
            out = base / policy / mode
            out.mkdir(parents=True)
            result = boot(args, out, policy, mode, elf, maps)
            result['problems'] = judge(mode, result, timing=args.accel == 'kvm')
            failed |= bool(result['problems'])
            summary['policies'][policy][mode] = result
            for name, r in result['results'].items():
                print(f"{policy:5s} {mode:10s} {name:10s} jobs/s {r['jobs_per_s']:8.1f} | solo yield p50/p99/max "
                      f"{r['solo_yield_us']['p50']}/{r['solo_yield_us']['p99']}/{r['solo_yield_us']['max']} | "
                      f"yield-to-run p50/p99/max {r['yield_us']['p50']}/{r['yield_us']['p99']}/{r['yield_us']['max']} | "
                      f"wake-to-run p50/p99/max {r['wake_to_run_us']['p50']}/{r['wake_to_run_us']['p99']}/"
                      f"{r['wake_to_run_us']['max']} | job p50/p99/max {r['job_us']['p50']}/{r['job_us']['p99']}/"
                      f"{r['job_us']['max']} us", flush=True)
            if result['problems']: print(policy, mode, 'PROBLEMS', result['problems'], flush=True)
    (base / 'result.json').write_text(json.dumps(summary, indent=2) + '\n')
    print('SCHED_YIELD_QEMU', 'FAIL' if failed else 'PASS', flush=True)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
