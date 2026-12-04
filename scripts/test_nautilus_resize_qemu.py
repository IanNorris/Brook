#!/usr/bin/env python3
"""Files (Nautilus, GTK4 client-side decorations) edge resize on a disposable QEMU desktop.

Boots a copied RTX desktop file set as test_xwayland_moveresize_qemu.py does,
opens Files twice as uid 1000 (timing each launch until its window is listed),
then drags through QEMU's USB mouse from just outside the visible frame, in
GTK's resize margin (the transparent shadow band of the client surface):

  right   the right edge, halfway down, +160 px
  bottom  the bottom edge, halfway across, +120 px
  corner  the bottom-right corner, +120,+90

Each step records the native window before and after and whether waylandd
saw xdg_toplevel.resize. A screenshot is taken before the drags. Writes
verdict.json in --output; exits non-zero when a drag does not resize.
Run in nix-shell, under the QEMU lock.
"""
import argparse
import asyncio
import contextlib
import hashlib
import json
import os
import re
from pathlib import Path
import secrets
import ssl
import subprocess
import sys
import tempfile
from threading import Thread
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'scripts'), str(ROOT / 'tools'), str(ROOT / 'tools/vm_bridge')]
import test_usb_system_qemu as fixture  # noqa: E402
from test_xwayland_input_qemu import prepare_files  # noqa: E402
from window_crop import window_rect  # noqa: E402

@contextlib.contextmanager
def private_relay(guest_port):
    """An ephemeral Mission Control relay for this disposable guest only (the
    shared relay is never used, and nothing dials the guest directly)."""
    sys.path[:0] = [str(ROOT / 'tools/mission-control')]
    from bridge_relay import Relay
    from server import App, Store
    with tempfile.TemporaryDirectory(prefix='br-relay-') as scratch:
        root = Path(scratch)
        token = secrets.token_urlsafe(32)
        cert, key, bearer = (root / name for name in ('cert', 'key', 'bearer'))
        bearer.touch(mode=0o600)
        bearer.write_text(token)
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
                        '-subj', '/CN=localhost', '-addext', 'subjectAltName=IP:127.0.0.1',
                        '-keyout', str(key), '-out', str(cert)], capture_output=True, check=True)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        key.unlink()
        app = App(Store(root / 'state.json'), secrets.token_urlsafe(32), root / 'page', root / 'media')
        app.relay = Relay({
            'agents': {'fixture': {'display_name': 'Files resize QEMU fixture', 'priority': 0,
                                   'bearer_sha256': hashlib.sha256(token.encode()).hexdigest()}},
            'machines': {'files-fixture': {'command': ['127.0.0.1', guest_port]}},
        })
        loop = asyncio.new_event_loop()
        Thread(target=loop.run_forever, daemon=True).start()

        async def listen():
            return await asyncio.start_server(app.handle, '127.0.0.1', 0, ssl=tls)

        server = asyncio.run_coroutine_threadsafe(listen(), loop).result(5)
        env = {'BROOK_MC_RELAY_URL': f'https://127.0.0.1:{server.sockets[0].getsockname()[1]}',
               'BROOK_MC_RELAY_CA': str(cert), 'BROOK_MC_RELAY_TOKEN_FILE': str(bearer),
               'BROOK_MC_RELAY_REQUIRED': '1', 'BROOK_MC_RELAY_CLASS': 'rwx',
               'MC_MACHINE': 'files-fixture', 'BROOK_MC_RELAY_SESSION': 'Files resize QEMU check'}
        saved = {k: os.environ.get(k) for k in env}
        os.environ.update(env)
        try:
            yield
        finally:
            for k, v in saved.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v
            server.close()
            loop.call_soon_threadsafe(loop.stop)


TITLE_HINTS = ('Files', 'Home', 'Nautilus')
SLACK = 6


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('files', 'store', 'operator-seed', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--waylandd', type=Path, help="waylandd to put in the copied set's /boot/bin")
    parser.add_argument('--kernel', type=Path, help='kernel to put in the copied set')
    parser.add_argument('--margin', type=int, default=6, help='press this far outside the visible frame')
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    args = parser.parse_args()
    args.xwm = None
    args.output.mkdir(mode=0o700, parents=True)
    args.probe = args.output / 'probe-unused'
    args.probe.write_bytes(b'#!/bin/sh\n')
    args.files = prepare_files(args)
    fixture.adopt_prebuilt(args.files)
    system, fallback = fixture.make_disks(args)
    result = {'margin': args.margin}

    def write():
        (args.output / 'verdict.json').write_text(json.dumps(result, indent=2) + '\n')

    guest = fixture.Guest(args, system, fallback, 'run')
    relay = private_relay(guest.port)
    relay.__enter__()
    try:
        guest.wait_log('USB_SYSTEM_READY', timeout=240)
        guest.attach()
        qmp = fixture.Qmp(guest.sock)

        def files_windows():
            rows = guest.call('hw_windows')['windows']
            return [r for r in rows if any(h in (r.get('title') or '') for h in TITLE_HINTS)]

        def launch(tag):
            known = {r.get('window_id') for r in files_windows()}
            start = time.monotonic()
            job = guest.call('hw_guest_run', request_id=uuid.uuid4().hex, uid=1000, cwd='/data/home',
                             env={'HOME': '/data/home'},
                             argv=['/nix/profile/bin/brook-nautilus', '--new-window', '/data/home'], wait_s=1)
            deadline = start + 120
            while time.monotonic() < deadline:
                fresh = [r for r in files_windows() if r.get('window_id') not in known]
                if fresh:
                    result.setdefault('launch_s', {})[tag] = round(time.monotonic() - start, 2)
                    write()
                    return fresh[0]
                time.sleep(.25)
            result.setdefault('launch_s', {})[tag] = None
            result['launch_job'] = job
            write()
            raise RuntimeError(f'Files window ({tag}) not shown')

        launch('first')
        time.sleep(3)
        window_row = launch('second')  # another window of the running instance
        wid = window_row['window_id']
        time.sleep(4)
        result['window'] = window_row
        qmp.call('device_add', driver='usb-mouse', bus='usb.0', port='4.3', id='files-mouse')
        guest.wait_log('0627:0001 mouse (slot', timeout=20)

        def window():
            rows = [r for r in guest.call('hw_windows')['windows'] if r.get('window_id') == wid]
            return rows[0] if rows else None

        def rect(row):
            return list(window_rect(row, 'client'))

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

        result['geometry_log'] = []

        def drag(name, at, by):
            before = window()
            result['geometry_log'].append(before)
            x, y, w, h = rect(before)
            px, py = at(x, y, w, h)
            move_to(px, py)
            time.sleep(.5)
            button(True)
            time.sleep(.6)
            move_to(px + by[0], py + by[1], step=20)
            time.sleep(.5)
            button(False)
            time.sleep(2)
            after = window()
            step = {'press': [px, py], 'by': list(by), 'before': rect(before), 'after': rect(after)}
            bw, bh, aw, ah = step['before'][2], step['before'][3], step['after'][2], step['after'][3]
            step['ok'] = (abs(aw - (bw + by[0])) <= SLACK and abs(ah - (bh + by[1])) <= SLACK)
            result.setdefault('steps', {})[name] = step
            write()
            return step

        # The surface's right/bottom edges include GTK's transparent shadow
        # margin; press inside that margin, a few px in from the surface edge.
        m = args.margin
        drag('right', lambda x, y, w, h: (x + w - m, y + h // 2), (160, 0))
        drag('bottom', lambda x, y, w, h: (x + w // 2, y + h - m), (0, 120))
        drag('corner', lambda x, y, w, h: (x + w - m, y + h - m), (120, 90))
        write()

        def geometry_shadow():
            """Shadow margins: the surface minus the last configured window geometry."""
            serial = (args.output / 'run' / 'serial.log').read_text(errors='replace')
            sizes = re.findall(rf'WM_EVT_RESIZED wm={wid} configure (\d+)x(\d+) max=0', serial)
            x, y, w, h = rect(window())
            cw, ch = (int(v) for v in sizes[-1])
            return (w - cw) // 2, (h - ch) // 2

        def click(px, py):
            move_to(px, py)
            time.sleep(.5)
            button(True); time.sleep(.08); button(False)
            time.sleep(3)

        def maximize_button():
            # libadwaita header: [min][max][close] at the right, 24 px buttons
            # 6 px apart inside a 6 px inset, vertically centred in 46 px.
            sx, sy = geometry_shadow()
            x, y, w, h = rect(window())
            qmp.call('screendump', filename=str(args.output / 'before-maximize.ppm'))
            return x + w - sx - 6 - 12 - 30, y + sy + 23

        # Maximise and restore with GTK's own button (xdg set/unset_maximized),
        # then through the WM, and check the edge still resizes after each restore.
        cycle = result.setdefault('maximize', {})
        cycle['button'] = list(maximize_button())
        click(*cycle['button'])
        cycle['gtk_maximized'] = bool(window().get('maximized'))
        qmp.call('screendump', filename=str(args.output / 'after-maximize.ppm'))
        if cycle['gtk_maximized']:
            x, y, w, h = rect(window())
            click(x + w - 6 - 12 - 30, y + 23)   # no shadow while maximised
        cycle['gtk_restored'] = not window().get('maximized')
        write()
        drag('right_after_gtk_restore', lambda x, y, w, h: (x + w - m, y + h // 2), (-100, 0))
        guest.call('hw_window', window=window_row['reference'], action='maximize',
                   request_id=uuid.uuid4().hex, wait_s=5)
        time.sleep(2.5)
        cycle['wm_maximized'] = bool(window().get('maximized'))
        guest.call('hw_window', window=window_row['reference'], action='restore', restore_target='normal',
                   request_id=uuid.uuid4().hex, wait_s=5)
        time.sleep(2.5)
        cycle['wm_restored'] = not window().get('maximized')
        write()
        drag('right_after_wm_restore', lambda x, y, w, h: (x + w - m, y + h // 2), (-100, 0))
        write()
    finally:
        write()
        guest.stop()
        relay.__exit__(None, None, None)
        for disk in (system, fallback):
            disk.unlink(missing_ok=True)
    serial = (args.output / 'run' / 'serial.log').read_text(errors='replace')
    result['waylandd_lines'] = [line for line in serial.splitlines()
                                if 'xdg_toplevel.resize' in line or 'set_window_geometry' in line
                                or 'decoration wm=' in line or 'maximized wm=' in line or 'btn wm=' in line
                                or 'WM_EVT_RESIZED' in line][:80]
    steps = result.get('steps', {})
    cycle = result.get('maximize', {})
    result['ok'] = (all(steps.get(n, {}).get('ok') for n in ('right', 'bottom', 'corner', 'right_after_gtk_restore',
                                                          'right_after_wm_restore')) and
                    all(cycle.get(k) for k in ('gtk_maximized', 'gtk_restored', 'wm_maximized', 'wm_restored')))
    write()
    print(json.dumps({k: result.get(k) for k in ('ok', 'launch_s', 'maximize', 'steps')}, indent=1))
    if not result['ok']:
        raise SystemExit('NAUTILUS_RESIZE_QEMU_FAIL')
    print('NAUTILUS_RESIZE_QEMU_PASS')


if __name__ == '__main__':
    main()
