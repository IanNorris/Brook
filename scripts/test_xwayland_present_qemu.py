#!/usr/bin/env python3
"""Check Xwayland software pixmap completion and reuse in a local QEMU guest.

Build scripts/workloads/x11_present_probe.c against the guest profile's libxcb
and libxcb-present, then pass the executable as --probe. Supply a desktop
USB-system file set and its matching store image. This copies both inputs.
"""
import argparse
import json
from pathlib import Path
import time
import uuid

from test_xwayland_input_qemu import fixture, prepare_files


def run_probe(guest, mode):
    argv = ['/boot/bin/XPROBE']
    if mode == 'poll':
        argv.append('--poll')
    job = guest.call('hw_guest_run', request_id=uuid.uuid4().hex, uid=1000, cwd='/tmp',
                     env={'DISPLAY': ':0', 'HOME': '/data/home'}, argv=argv, wait_s=2)
    deadline = time.monotonic() + 40
    while True:
        job = guest.call('hw_job', operation_id=job['operation_id'], wait_s=2,
                         output_limit=16384)
        if (job['state'] in ('completed', 'failed', 'rejected', 'lost')
                or time.monotonic() >= deadline):
            break
    return job


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('files', 'store', 'operator-seed', 'output', 'probe'):
        parser.add_argument('--' + name, type=Path, required=True)
    for name in ('waylandd', 'xwm', 'kernel', 'venus'):
        parser.add_argument('--' + name, type=Path)
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--qemu', default='qemu-system-x86_64')
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(mode=0o700, parents=True)
    args.files = prepare_files(args)
    fixture.adopt_prebuilt(args.files)
    system, fallback = fixture.make_disks(args)
    try:
        guest = fixture.Guest(args, system, fallback, 'present')
        try:
            guest.wait_log('USB_SYSTEM_READY', timeout=240)
            guest.wait_log('BOOT: desktop presented', timeout=120)
            guest.attach()
            for mode in ('special', 'poll'):
                job = run_probe(guest, mode)
                evidence = args.output / f'{mode}.json'
                evidence.write_text(json.dumps(job, indent=2) + '\n')
                stdout = job.get('stdout', {}).get('text', '')
                verdict = next((line for line in stdout.splitlines()
                                if line.startswith('X11_PRESENT_PASS ')), '')
                if job['state'] != 'completed' or job.get('exit', {}).get('code') != 0 or not verdict:
                    raise RuntimeError(f'{mode} Present probe failed; see {evidence}')
                print(f'{mode}: {verdict}', flush=True)
        finally:
            guest.stop()
    finally:
        system.unlink()
        fallback.unlink()


if __name__ == '__main__':
    main()
