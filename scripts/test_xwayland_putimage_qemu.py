#!/usr/bin/env python3
"""Large X11 PutImage timing on the desktop's rootless Xwayland in QEMU.

Boots a desktop file set (copied, never modified in place; --kernel swaps
KERNEL/BROOK.ELF) on a disposable BROOK_SYSTEM fixture, the same way as
test_xwayland_input_qemu.py, then runs tools/xcb-putimage-probe-pkg as
uid 1000 on :0: 3840x2160x32 PutImage frames (split at the server's maximum
request length, as Mesa's X11 software WSI does) into a pixmap and into a
window, each followed by a round trip. That is the BG3 frame path: one
~33 MB request over the X11 unix socket per frame. Writes verdict.json and
probe.out in --output. Run in nix-shell; compare kernels with --kernel.
"""
import argparse
import json
from pathlib import Path
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'scripts'), str(ROOT / 'tools'), str(ROOT / 'tools/vm_bridge')]
import test_usb_system_qemu as fixture  # noqa: E402
from test_xwayland_input_qemu import prepare_files  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('files', 'store', 'operator-seed', 'output', 'probe'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--waylandd', type=Path)
    parser.add_argument('--xwm', type=Path)
    parser.add_argument('--kernel', type=Path)
    parser.add_argument('--frames', type=int, default=30)
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    args = parser.parse_args()
    args.trace = False
    args.output.mkdir(mode=0o700, parents=True)
    args.files = prepare_files(args)
    fixture.adopt_prebuilt(args.files)
    system, fallback = fixture.make_disks(args)
    result = {k: str(getattr(args, k) or 'set') for k in ('kernel', 'waylandd', 'xwm')}

    def write():
        (args.output / 'verdict.json').write_text(json.dumps(result, indent=2) + '\n')

    guest = fixture.Guest(args, system, fallback, 'run')
    try:
        guest.wait_log('USB_SYSTEM_READY', timeout=240)
        guest.attach()
        # Xwayland starts with the desktop session; give it time to listen.
        time.sleep(20)
        probe_id = uuid.uuid4().hex
        job = guest.call('hw_guest_run', request_id=probe_id, uid=1000, cwd='/tmp',
                         env={'DISPLAY': ':0', 'HOME': '/data/home'},
                         argv=['/boot/bin/XPROBE', str(args.frames)], wait_s=2)
        out, err, deadline = '', '', time.monotonic() + 600
        while True:
            job = guest.call('hw_job', operation_id=probe_id, wait_s=4, output_limit=16384,
                             stdout_offset=len(out.encode()), stderr_offset=len(err.encode()))
            out += job.get('stdout', {}).get('text', '')
            err += job.get('stderr', {}).get('text', '')
            if (job.get('state') == 'completed' and job.get('stdout', {}).get('eof')) or time.monotonic() > deadline:
                break
        (args.output / 'probe.out').write_text(out)
        (args.output / 'probe.err').write_text(err)
        result['probe_exit'] = job.get('exit')
        result['phases'] = {}
        for line in out.splitlines():
            if line.startswith('PUTIMAGE phase='):
                fields = dict(item.split('=', 1) for item in line.split()[1:])
                result['phases'][fields.pop('phase')] = fields
        result['ok'] = 'PUTIMAGE_DONE' in out and len(result['phases']) == 3
        write()
    finally:
        write()
        guest.stop()
        for disk in (system, fallback):
            disk.unlink(missing_ok=True)
    print(json.dumps(result.get('phases'), indent=1))
    if not result.get('ok'):
        raise SystemExit('XWAYLAND_PUTIMAGE_QEMU_FAIL')
    print('XWAYLAND_PUTIMAGE_QEMU_PASS')


if __name__ == '__main__':
    main()
