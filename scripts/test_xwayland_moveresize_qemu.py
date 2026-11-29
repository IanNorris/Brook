#!/usr/bin/env python3
"""Client-initiated X11 move/resize (_NET_WM_MOVERESIZE) on a disposable QEMU desktop.

Boots a copied RTX desktop file set as test_xwayland_input_qemu.py does
(optionally with another brook-xwm, --xwm) and runs
scripts/workloads/x11_moveresize_probe (an Electron-style frameless X11
window with a 400x300 minimum size) as uid 1000 on the desktop's Xwayland.
The probe answers a primary press near its bottom-right corner, left edge or
top with _NET_WM_MOVERESIZE (direction 4, 7 or 8, button 0, as Chromium
sends). Through QEMU's USB mouse the harness presses there, drags and
releases, then checks the native window (bridge window list) and the X
geometry the probe saw:

  resize  bottom-right +150,+100: size grows by the drag, origin fixed
  min     left edge +450: width stops at the 400 px minimum, right edge fixed
  move    top -120,+60: origin moves by the drag, size unchanged

Writes verdict.json in --output; exits non-zero on failure. Run in nix-shell.
"""
import argparse
import json
import re
from pathlib import Path
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'scripts'), str(ROOT / 'tools'), str(ROOT / 'tools/vm_bridge')]
import test_usb_system_qemu as fixture  # noqa: E402
from test_xwayland_input_qemu import prepare_files  # noqa: E402
from window_crop import window_rect  # noqa: E402

TITLE = 'xwl-moveresize'
MIN_W, MIN_H = 400, 300
SLACK = 4  # native pointer steps vs. the drag distance


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('files', 'store', 'operator-seed', 'output', 'probe'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--xwm', type=Path, help="brook-xwm to put in the copied set's /boot/bin")
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    args = parser.parse_args()
    args.waylandd = None
    args.kernel = None
    args.output.mkdir(mode=0o700, parents=True)
    args.files = prepare_files(args, [('ETC/xwayland-input-trace', b'1\n')])
    fixture.adopt_prebuilt(args.files)
    system, fallback = fixture.make_disks(args)
    result = {'xwm': str(args.xwm) if args.xwm else 'set'}

    def write():
        (args.output / 'verdict.json').write_text(json.dumps(result, indent=2) + '\n')

    guest = fixture.Guest(args, system, fallback, 'run')
    try:
        guest.wait_log('USB_SYSTEM_READY', timeout=240)
        guest.attach()
        qmp = fixture.Qmp(guest.sock)
        probe_id = uuid.uuid4().hex
        job = guest.call('hw_guest_run', request_id=probe_id, uid=1000, cwd='/tmp',
                         env={'DISPLAY': ':0', 'HOME': '/data/home'},
                         argv=['/boot/bin/XPROBE', '--seconds', '150', '--min-width', str(MIN_W),
                               '--min-height', str(MIN_H)], wait_s=2)
        result['probe_job'] = job.get('state')

        def window():
            rows = [r for r in guest.call('hw_windows')['windows'] if r.get('title') == TITLE]
            return rows[0] if rows else None

        deadline = time.monotonic() + 60
        while not window():
            if time.monotonic() > deadline:
                raise RuntimeError(f'{TITLE} not shown')
            time.sleep(1)
        time.sleep(2)
        qmp.call('device_add', driver='usb-mouse', bus='usb.0', port='4.3', id='xwl-mouse')
        guest.wait_log('0627:0001 mouse (slot', timeout=20)

        def pointer():
            reply = guest.call('hw_command', command='mouse')['reply']
            match = re.fullmatch(r'mouse: avail=1 x=(\d+) y=(\d+) btn=0x[0-9a-f]+', reply.strip())
            assert match, reply
            return int(match[1]), int(match[2])

        def move_to(x, y, step=100):
            for _ in range(400):
                px, py = pointer()
                dx, dy = x - px, y - py
                if not dx and not dy:
                    return
                qmp.call('input-send-event', events=[
                    {'type': 'rel', 'data': {'axis': 'x', 'value': max(-step, min(step, dx))}},
                    {'type': 'rel', 'data': {'axis': 'y', 'value': max(-step, min(step, dy))}}])
                time.sleep(.05)
            raise RuntimeError(f'pointer did not reach {x},{y}')

        def button(down):
            qmp.call('input-send-event', events=[{'type': 'btn', 'data': {'button': 'left', 'down': down}}])

        def drag(name, at, by):
            before = window()
            x, y, w, h = window_rect(before, 'client')
            px, py = x + (at[0] if at[0] >= 0 else w + at[0]), y + (at[1] if at[1] >= 0 else h + at[1])
            move_to(px, py)
            time.sleep(.4)
            button(True)
            time.sleep(.6)  # the client's ButtonPress -> _NET_WM_MOVERESIZE -> native begin
            move_to(px + by[0], py + by[1], step=20)
            time.sleep(.4)
            button(False)
            time.sleep(2)
            after = window()
            step = {'press': [px, py], 'by': list(by), 'before': list(window_rect(before, 'client')),
                    'after': list(window_rect(after, 'client'))}
            result.setdefault('steps', {})[name] = step
            write()
            return step

        resize = drag('resize', (-16, -16), (150, 100))
        bx, by_, bw, bh = resize['before']
        ax, ay, aw, ah = resize['after']
        resize['ok'] = (abs(aw - (bw + 150)) <= SLACK and abs(ah - (bh + 100)) <= SLACK and
                        (ax, ay) == (bx, by_))
        # Left edge, halfway down: drag right past the minimum width.
        before = window()
        x, y, w, h = window_rect(before, 'client')
        minimum = drag('min', (16, h // 2), (450, 0))
        bx, by_, bw, bh = minimum['before']
        ax, ay, aw, ah = minimum['after']
        minimum['expected_width'] = MIN_W if bw - 450 < MIN_W else bw - 450
        minimum['ok'] = (aw == minimum['expected_width'] and abs((ax + aw) - (bx + bw)) <= SLACK and
                         ah == bh and ay == by_)
        move = drag('move', (200, 20), (-120, 60))
        bx, by_, bw, bh = move['before']
        ax, ay, aw, ah = move['after']
        move['ok'] = (abs(ax - (bx - 120)) <= SLACK and abs(ay - (by_ + 60)) <= SLACK and (aw, ah) == (bw, bh))
        write()
        out, err, deadline = '', '', time.monotonic() + 200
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
        result['presses'] = [line for line in out.splitlines() if line.startswith('PRESS ')]
        result['presses_ok'] = [int(line.split()[3]) for line in result['presses']] == [4, 7, 8]
        configs = [line.split() for line in out.splitlines() if line.startswith('CFG ')]
        result['x_last'] = configs[-1][1:] if configs else None
        result['x_min_width_seen'] = min((int(c[3]) for c in configs), default=None)
        write()
    finally:
        write()
        guest.stop()
        for disk in (system, fallback):
            disk.unlink(missing_ok=True)
    serial = (args.output / 'run' / 'serial.log').read_text(errors='replace')
    result['xwm_lines'] = [line for line in serial.splitlines() if 'moveresize' in line or 'resize wm=' in line][:40]
    result['retired'] = [line for line in serial.splitlines() if 'generation retired' in line]
    steps = result.get('steps', {})
    result['ok'] = (all(steps.get(n, {}).get('ok') for n in ('resize', 'min', 'move')) and
                    result.get('presses_ok') and not result['retired'] and
                    (result.get('x_min_width_seen') or 0) >= MIN_W)
    write()
    print(json.dumps({k: result.get(k) for k in ('ok', 'steps', 'presses', 'x_last', 'x_min_width_seen', 'retired')},
                     indent=1))
    if not result['ok']:
        raise SystemExit('XWAYLAND_MOVERESIZE_QEMU_FAIL')
    print('XWAYLAND_MOVERESIZE_QEMU_PASS')
    print(args.output / 'verdict.json')


if __name__ == '__main__':
    main()
