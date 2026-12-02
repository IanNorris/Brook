#!/usr/bin/env python3
"""A Wine-shaped native Wayland window on a disposable QEMU desktop.

Boots a copied RTX desktop file set as test_xwayland_input_qemu.py does and
runs scripts/workloads/wayland_wine_probe (--probe) as uid 1000: an SHM
xdg_toplevel with a viewport, plus a desynchronised subsurface with its own
viewport that alone is committed once per frame, as winewayland.drv presents a
game. The probe checks frame callbacks, buffer releases and the fullscreen
configure itself; this harness checks the composed pixels in a screendump at
the probe's two holds:

  windowed    the 64x48 child scaled to 320x240 at 40,30 inside the client
              area, the parent colour around it
  fullscreen  the child covering the screen centre

Writes verdict.json in --output; exits non-zero on failure. Run in nix-shell.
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
from test_xwayland_input_qemu import ppm_pixel, prepare_files  # noqa: E402
from window_crop import window_rect  # noqa: E402

TITLE = 'wine-probe'
PARENT, CHILD = 0x203040, 0x00c000


def near(pixel, want):
    return all(abs((pixel >> s & 255) - (want >> s & 255)) <= 6 for s in (16, 8, 0))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('files', 'store', 'operator-seed', 'output', 'probe'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    args = parser.parse_args()
    args.waylandd = args.xwm = args.kernel = None
    args.output.mkdir(mode=0o700, parents=True)
    args.files = prepare_files(args, [])
    fixture.adopt_prebuilt(args.files)
    system, fallback = fixture.make_disks(args)
    result = {}

    def write():
        (args.output / 'verdict.json').write_text(json.dumps(result, indent=2) + '\n')

    guest = fixture.Guest(args, system, fallback, 'run')
    try:
        guest.wait_log('USB_SYSTEM_READY', timeout=240)
        guest.attach()
        qmp = fixture.Qmp(guest.sock)
        probe_id = uuid.uuid4().hex
        job = guest.call('hw_guest_run', request_id=probe_id, uid=1000, cwd='/tmp',
                         env={'HOME': '/data/home'},
                         argv=['/nix/profile/bin/brook-run', '/boot/bin/XPROBE'], wait_s=2)
        result['probe_job'] = job.get('state')
        out, err = '', ''

        def pump(wait_s=2):
            nonlocal out, err, job
            job = guest.call('hw_job', operation_id=probe_id, wait_s=wait_s, output_limit=16384,
                             stdout_offset=len(out.encode()), stderr_offset=len(err.encode()))
            out += job.get('stdout', {}).get('text', '')
            err += job.get('stderr', {}).get('text', '')
            (args.output / 'probe.out').write_text(out)
            (args.output / 'probe.err').write_text(err)

        def wait_line(prefix, timeout):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                pump()
                for line in out.splitlines():
                    if line.startswith(prefix):
                        return line
                if 'WINE_PROBE FAIL' in out or job.get('state') == 'completed':
                    break
            raise RuntimeError(f'no "{prefix}" from the probe: {out[-400:]!r} {err[-400:]!r}')

        def shot(name):
            path = args.output / f'{name}.ppm'
            qmp.call('screendump', filename=str(path))
            time.sleep(.5)
            return path

        result['hold_windowed'] = wait_line('WINE_PROBE HOLD windowed', 90)
        seen = time.monotonic()
        time.sleep(1.5)
        rows = [r for r in guest.call('hw_windows')['windows'] if r.get('title') == TITLE]
        assert rows, 'the probe window is not in the window list'
        x, y, w, h = window_rect(rows[0], 'client')
        result['client_rect'] = [x, y, w, h]
        image = shot('windowed')
        # The probe holds the windowed picture for 7 s from its HOLD line. Under host load the
        # line can reach the harness late enough that the window list and screendump already
        # show the fullscreen phase (client rect 0,0 = the output, child colour everywhere):
        # a harness timing miss, not a geometry change. Record it so the two can be told apart.
        result['windowed_shot_after_s'] = round(time.monotonic() - seen, 2)
        result['windowed_missed_hold'] = bool(rows[0].get('fullscreen'))
        samples = {
            'parent_corner': (ppm_pixel(image, x + 10, y + 10), PARENT),
            'parent_below_child': (ppm_pixel(image, x + 200, y + 30 + 240 + 20), PARENT),
            'child_centre': (ppm_pixel(image, x + 40 + 160, y + 30 + 120), CHILD),
            'child_near_far_corner': (ppm_pixel(image, x + 40 + 310, y + 30 + 230), CHILD),
            'child_origin': (ppm_pixel(image, x + 40 + 4, y + 30 + 4), CHILD),
            'just_left_of_child': (ppm_pixel(image, x + 40 - 6, y + 30 + 120), PARENT),
        }
        result['windowed'] = {k: {'pixel': f'{p:06x}', 'want': f'{want:06x}', 'ok': near(p, want)}
                              for k, (p, want) in samples.items()}
        write()
        result['hold_fullscreen'] = wait_line('WINE_PROBE HOLD fullscreen', 60)
        time.sleep(1.5)
        fw, fh = (int(v) for v in result['hold_fullscreen'].split()[3].split('x'))
        rows = [r for r in guest.call('hw_windows')['windows'] if r.get('title') == TITLE]
        result['fullscreen_window'] = {k: rows[0].get(k) for k in ('x', 'y', 'width', 'height', 'fullscreen')} if rows else None
        image = shot('fullscreen')
        samples = {'centre': (ppm_pixel(image, fw // 2, fh // 2), CHILD),
                   'near_origin': (ppm_pixel(image, 24, 24), CHILD),
                   'near_far_corner': (ppm_pixel(image, fw - 24, fh - 24), CHILD)}
        result['fullscreen'] = {k: {'pixel': f'{p:06x}', 'want': f'{want:06x}', 'ok': near(p, want)}
                                for k, (p, want) in samples.items()}
        write()
        deadline = time.monotonic() + 60
        while not (job.get('state') == 'completed' and job.get('stdout', {}).get('eof')) and time.monotonic() < deadline:
            pump(4)
        result['probe_exit'] = job.get('exit')
        result['probe_lines'] = [line for line in out.splitlines() if line.startswith('WINE_PROBE')]
        result['probe_pass'] = any(line.startswith('WINE_PROBE PASS') for line in result['probe_lines'])
        result['pixels_ok'] = all(v['ok'] for part in ('windowed', 'fullscreen') for v in result[part].values())
        write()
    finally:
        write()
        guest.stop()
    ok = result.get('probe_pass') and result.get('pixels_ok')
    if not ok and result.get('windowed_missed_hold'):
        print('WAYLAND_WINE_QEMU_NOTE windowed screendump taken after the probe went fullscreen (harness timing)')
    print('WAYLAND_WINE_QEMU_PASS' if ok else 'WAYLAND_WINE_QEMU_FAIL')
    print(args.output / 'verdict.json')
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
