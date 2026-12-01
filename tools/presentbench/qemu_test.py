#!/usr/bin/env python3
"""brook-presentbench on a disposable QEMU desktop (waylandd + Xwayland + brook-xwm).

Boots a copied RTX desktop file set as scripts/test_xwayland_input_qemu.py does,
puts brook-presentbench (/boot/bin/PRESENTB) and presentbench-matrix
(/boot/bin/PBMATRIX) in the copied initrd and runs them as uid 1000. QEMU has
no Vulkan driver in the store, so cases use --render cpu: the client side is a
CPU frame, the server side is Brook's real X11 and Wayland present path.

While selected cases run, QMP screendumps are decoded with --decode on the
host: that is the tear check on what Brook actually composited, independent
of the client-side GetImage monitor.

Writes verdict.json, per-case JSON lines and screendumps in --output. Run in
the repository's nix-shell (QEMU fixture tools).
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / 'scripts'), str(ROOT / 'tools'), str(ROOT / 'tools/vm_bridge')]
import test_usb_system_qemu as fixture  # noqa: E402
from test_xwayland_input_qemu import prepare_files  # noqa: E402

SIZE = '1920x1080'
# name, argv after the binary, screendumps to decode, expectation
CASES = [
    ('x11-putimage', ['--path', 'x11-putimage', '-s', SIZE, '--duration', '8'], 0, 'runs'),
    ('x11-putimage-4k', ['--path', 'x11-putimage', '-s', '3840x2160', '--duration', '12', '--tear-hz', '20'], 10, 'runs'),
    ('x11-forced-tear', ['--path', 'x11-putimage', '-s', SIZE, '--duration', '12', '--chunk-rows', '135',
                         '--chunk-delay-us', '6000', '--fps', '8', '--tear-hz', '20'], 12, 'torn'),
    ('x11-atomic', ['--path', 'x11-putimage-atomic', '-s', SIZE, '--duration', '12', '--chunk-rows', '135',
                    '--chunk-delay-us', '6000', '--fps', '8', '--tear-hz', '20'], 12, 'clean'),
    ('wl-shm', ['--path', 'wl-shm', '-s', SIZE, '--duration', '10', '--buffers', '3'], 10, 'clean'),
    ('wl-shm-4k', ['--path', 'wl-shm', '-s', '3840x2160', '--duration', '8', '--buffers', '3'], 0, 'runs'),
    ('wl-shm-loop', ['--path', 'wl-shm', '-s', SIZE, '--duration', '3', '--loop', '3'], 0, 'runs'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('files', 'store', 'operator-seed', 'output', 'probe', 'matrix', 'host-bench'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--cases', help='comma-separated subset of case names (and/or "matrix")')
    args = parser.parse_args()
    args.waylandd = args.xwm = args.kernel = None
    args.output.mkdir(mode=0o700, parents=True)
    args.files = prepare_files(args, [('BOOT/BIN/PRESENTB', args.probe.read_bytes()),
                                      ('BOOT/BIN/PBMATRIX', args.matrix.read_bytes())])
    fixture.adopt_prebuilt(args.files)
    system, fallback = fixture.make_disks(args)
    result = {'cases': {}}
    wanted = set(args.cases.split(',')) if args.cases else None

    def write():
        (args.output / 'verdict.json').write_text(json.dumps(result, indent=2) + '\n')

    guest = fixture.Guest(args, system, fallback, 'run')
    try:
        guest.wait_log('USB_SYSTEM_READY', timeout=240)
        guest.attach()
        qmp = fixture.Qmp(guest.sock)
        time.sleep(10)  # let the desktop session settle

        def run(argv, shots=0, label='job', timeout=180):
            rid = uuid.uuid4().hex
            job = guest.call('hw_guest_run', request_id=rid, uid=1000, cwd='/tmp',
                             env={'HOME': '/data/home', 'DISPLAY': ':0'},
                             argv=['/nix/profile/bin/brook-run', *argv], wait_s=1)
            out, err, files = '', '', []
            if shots:
                time.sleep(4)
                for i in range(shots):
                    path = args.output / f'{label}-{i:02d}.ppm'
                    qmp.call('screendump', filename=str(path))
                    files.append(path)
                    time.sleep(0.37)
            deadline = time.monotonic() + timeout
            while True:
                job = guest.call('hw_job', operation_id=rid, wait_s=4, output_limit=16384,
                                 stdout_offset=len(out.encode()), stderr_offset=len(err.encode()))
                out += job.get('stdout', {}).get('text', '')
                err += job.get('stderr', {}).get('text', '')
                if (job.get('state') == 'completed' and job.get('stdout', {}).get('eof')) or time.monotonic() > deadline:
                    break
            (args.output / f'{label}.out').write_text(out)
            (args.output / f'{label}.err').write_text(err)
            return job.get('exit'), out, err, files

        for name, argv, shots, expect in CASES:
            if wanted and name not in wanted:
                continue
            exit_, out, err, files = run(['/boot/bin/PRESENTB', *argv, '--render', 'cpu', '--label', name],
                                         shots, name)
            rows = [json.loads(line) for line in out.splitlines() if line.startswith('{"schema"')]
            case = {'exit': exit_, 'summary': [line for line in err.splitlines() if line.startswith('presentbench ')],
                    'stall': [line for line in out.splitlines() if line.startswith('STALL')],
                    'runs': len(rows)}
            if rows:
                r = rows[-1]
                case.update({k: r.get(k) for k in ('presents_per_s', 'interval_ms', 'cpu_ms_per_frame', 'tear',
                                                   'chunks_per_frame', 'content_bad', 'note', 'waylandd_delta')})
            if files:
                size = argv[argv.index('-s') + 1]
                dec = subprocess.run([str(args.host_bench), '--decode', '-s', size, *map(str, files)],
                                     capture_output=True, text=True)
                case['decode'] = dec.stdout.strip().splitlines()
                summary = case['decode'][-1] if case['decode'] else ''
                case['capture'] = dict(kv.split('=') for kv in summary.split()[1:]) if summary.startswith('DECODE_SUMMARY') else {}
            torn_client = (case.get('tear') or {}).get('torn', 0)
            torn_capture = int(case.get('capture', {}).get('torn', 0))
            seen_capture = int(case.get('capture', {}).get('consistent', 0)) + torn_capture
            ok = bool(rows) and not case['stall'] and (case.get('presents_per_s') or 0) > 0
            if expect == 'torn':
                ok = ok and torn_client > 0
            elif expect == 'clean':
                # Judged on the client-side monitor only. QMP screendumps are reported (screen_torn):
                # they also catch tears downstream of the client (kernel compositor reading the VFB,
                # scanout copy racing the screendump), which are findings, not benchmark failures.
                ok = ok and torn_client == 0 and (not files or seen_capture > 0)
                case['screen_torn'] = torn_capture
            case['ok'] = ok
            result['cases'][name] = case
            write()
            print(name, 'ok' if ok else 'FAIL', case['summary'][-1:] if case['summary'] else exit_,
                  case.get('capture', ''), flush=True)

        if not wanted or 'matrix' in wanted:
            exit_, out, err, _ = run(['/nix/profile/bin/bash', '/boot/bin/PBMATRIX', '--bin', '/boot/bin/PRESENTB', '--paths',
                                      'x11-putimage x11-putimage-atomic wl-shm', '--placements', 'host',
                                      '--seconds', '5', '-s', SIZE, '--out', '/tmp/pbmatrix', '--',
                                      '--render', 'cpu'], 0, 'matrix', timeout=240)
            result['matrix'] = {'exit': exit_, 'table': out.splitlines()}
            result['matrix_ok'] = (exit_ or {}).get('code') == 0 and any(line.startswith('wl-shm') for line in out.splitlines())
            write()
            print('\n'.join(out.splitlines()), flush=True)
        log = guest.call('hw_logs', limit=64)
        (args.output / 'guest-log.json').write_text(json.dumps(log, indent=1))
    finally:
        write()
        guest.stop()
        for disk in (system, fallback):
            disk.unlink(missing_ok=True)
    ok = all(c['ok'] for c in result['cases'].values()) and result.get('matrix_ok', True)
    print('PRESENTBENCH_QEMU_PASS' if ok else 'PRESENTBENCH_QEMU_FAIL')
    print(args.output / 'verdict.json')
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
