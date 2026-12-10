#!/usr/bin/env python3
"""QEMU-only adapter for the paired RTX receiver acceptance
(tools/mission-control/PAIRED-RTX-RECEIVER-QA.md in the MC checkout).

Combines the WP4 QEMU pairing harness (scripts/test_rtx_pairing_qemu.py:
disposable overlay, QMP local keys, screendump + QR decode) with the private
TLS broker of scripts/relay_qemu_qa.py. The guest's Command 1234, Update 1235,
Bulk 1236 and PAKE 1238 are forwarded to loopback ports only
(hostfwd=tcp:127.0.0.1:..., restrict=on). A private in-process Mission Control
(App + Relay + DevicePairing from --mc-root) owns the machine slot `rtx` with
command/update/bulk routes to the guest address 10.0.2.15; its relay target is
mapped onto the loopback forwards, so clients reach the guest only through the
private broker. The on-screen QR is paired through that private
DevicePairing, as on the real board.

Arms (one fresh overlay each):
  main   before pairing (Command attach + update/upload/fetch/frame refused),
         local consent + QR pairing, paired Command, update push A->B
         (unconfirmed, no --restart/--confirm), put/getz, framez, local
         Disable, the same operations again with the original attachment,
         stop, stopped-ESP readback.
  main also runs, before the push, wrong pin / unenrolled operator / wrong
         signature / wrong boot / wrong transaction update attempts; after it,
         dismisses the restart offer with a local click; after Disable, the
         local chord again (re-enable) and records what the device requires.
  dispatched  paired, update streamed to staged, ACTIVATE sent, then local
         Disable at once; the stopped ESP must be A, or B (trial) with PREV=A.
  held   paired, then a held update (staged, before ACTIVATE), a held bulk
         put (staged, before FINALIZE) and, if --prepared, a prepared but
         unconnected bulk/frame receiver; local Disable; then ACTIVATE,
         FINALIZE and the prepared connections, which must not succeed.

Private material (operator seed, broker token, TLS key, raw screendumps,
QR text) stays in --private and is deleted at exit unless --keep-private.
--out receives COM1, redacted screendumps, receipts and result.json.
"""
import argparse
import asyncio
import contextlib
import fcntl
import hashlib
from importlib.util import module_from_spec, spec_from_file_location
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import ssl
import subprocess
import sys
import threading
import time
import traceback
import uuid

ROOT = Path(__file__).resolve().parents[2]
GUEST = '10.0.2.15'
COMMAND, UPDATE, BULK, PAKE = 1234, 1235, 1236, 1238
SECTOR, ESP_FIRST, ESP_SECTORS = 512, 2048, 524288
SET_NAMES = ('EFI/BOOT/BOOTX64.EFI', 'KERNEL/BROOK.ELF', 'INITRD.IMG', 'BROOK.CFG', 'README.TXT', 'manifest.json', 'SET.BIN')
R = 'RTX_PAIRING_SOFT_RUNTIME '
NEGATIVE_VARIANTS = ('wrong_pin', 'second_operator', 'wrong_signature', 'wrong_boot_stream',
                     'wrong_boot_launch', 'wrong_tx_stream', 'wrong_tx_launch')


def load_wp4():
    spec = spec_from_file_location('wp4_harness', ROOT / 'scripts/test_rtx_pairing_qemu.py')
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


wp4 = load_wp4()
check = wp4.check
Failure = wp4.Failure


def sha(data):
    return hashlib.sha256(data).hexdigest()


def file_sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def mt_env():
    return dict(os.environ, MTOOLS_SKIP_CHECK='1')


# ------------------------------------------------------------------ disk ----

def prepare_overlay(base, set_dir, work):
    """Fresh FAT32 BROOK_RTX ESP with set A's seven root files, written into a
    qcow2 overlay over the base disk. The base is opened read-only by QEMU."""
    esp = work / 'esp.raw'
    with open(esp, 'wb') as f:
        f.truncate(ESP_SECTORS * SECTOR)
    subprocess.run(['mkfs.fat', '-F', '32', '-n', 'BROOK_RTX', str(esp)], check=True, capture_output=True)
    for d in ('EFI', 'EFI/BOOT', 'KERNEL'):
        subprocess.run(['mmd', '-i', f'{esp}@@0', '::' + d], check=True, env=mt_env())
    for name in SET_NAMES:
        subprocess.run(['mcopy', '-i', f'{esp}@@0', str(set_dir / name), '::' + name], check=True, env=mt_env())
        got = subprocess.check_output(['mtype', '-i', f'{esp}@@0', '::' + name], env=mt_env())
        check(got == (set_dir / name).read_bytes(), f'ESP readback mismatch {name}')
    overlay = work / 'overlay.qcow2'
    subprocess.run(['qemu-img', 'create', '-q', '-f', 'qcow2', '-F', 'raw', '-b', str(base), str(overlay)], check=True)
    subprocess.run(['qemu-io', '-f', 'qcow2', '-c', f'write -s {esp} {ESP_FIRST * SECTOR} {ESP_SECTORS * SECTOR}',
                    str(overlay)], check=True, stdout=subprocess.DEVNULL)
    esp.unlink()
    return overlay, file_sha(overlay)


def esp_readback(overlay, work):
    """Stopped-disk readback of the ESP inside the overlay (no host mount)."""
    esp = work / 'esp-readback.raw'
    esp.unlink(missing_ok=True)
    subprocess.run(['qemu-img', 'dd', '-f', 'qcow2', '-O', 'raw', 'bs=512', f'skip={ESP_FIRST}',
                    f'count={ESP_SECTORS}', f'if={overlay}', f'of={esp}'], check=True)
    listing = subprocess.check_output(['mdir', '-/', '-b', '-i', str(esp), '::'], env=mt_env(), text=True)

    def payload(path):
        try:
            raw = subprocess.check_output(['mtype', '-i', str(esp), '::' + path], env=mt_env(), stderr=subprocess.DEVNULL)
        except subprocess.CalledProcessError:
            return None
        return raw[88:136].rstrip(b'\0').decode(errors='replace') if len(raw) >= 136 else 'invalid'

    def digest(path):
        try:
            return sha(subprocess.check_output(['mtype', '-i', str(esp), '::' + path], env=mt_env(),
                                               stderr=subprocess.DEVNULL))
        except subprocess.CalledProcessError:
            return None

    files = sorted(line.strip() for line in listing.splitlines() if line.strip())
    result = {'root_payload': payload('SET.BIN'), 'prev_payload': payload('PREV/SET.BIN'),
              'files': files, 'trial_markers': [f for f in files if 'TRIAL' in f.upper() or 'TRY' in f.upper()],
              'root_sha256': {n: digest(n) for n in SET_NAMES},
              'prev_sha256': {n: digest('PREV/' + n.rsplit('/', 1)[-1]) for n in SET_NAMES}}
    esp.unlink()
    return result


def esp_consistency(esp, set_a, set_b):
    """A stopped stick is consistent when it is exactly A (no trial), or
    exactly B at the root with PREV exactly A and a pending trial marker."""
    def which(hashes):
        for label, d in (('A', set_a), ('B', set_b)):
            if all(hashes.get(n) == file_sha(Path(d) / n) for n in SET_NAMES):
                return label
        return 'none' if not any(hashes.values()) else 'mixed'

    root, prev = which(esp.get('root_sha256', {})), which(esp.get('prev_sha256', {}))
    trial = '::/TRIAL.BIN' in esp.get('files', [])
    if root == 'A' and not trial:
        verdict = 'A'
    elif root == 'B' and prev == 'A' and trial:
        verdict = 'B_trial_prev_A'
    else:
        verdict = 'inconsistent'
    return {'root': root, 'prev': prev, 'trial_pending': trial, 'verdict': verdict}


class TabletVm(wp4.Vm):
    """The WP4 VM plus a boot-protocol usb-mouse (the xHCI driver binds boot
    keyboards and mice only, src/drivers/xhci/xhci_mod.cpp:4247), so a local
    pointer click can be sent. Positions are relative: home to a corner first."""

    def start(self):
        real = wp4.subprocess.Popen

        def popen(argv, *a, **k):
            if argv and argv[0] == 'qemu-system-x86_64' and 'usb-kbd,bus=xhci.0' in argv:
                i = argv.index('usb-kbd,bus=xhci.0')
                argv = argv[:i + 1] + ['-device', 'usb-mouse,bus=xhci.0'] + argv[i + 1:]
            return real(argv, *a, **k)

        wp4.subprocess.Popen = popen
        try:
            super().start()
        finally:
            wp4.subprocess.Popen = real

    def move(self, dx, dy, step=5):
        while dx or dy:
            sx = max(-step, min(step, dx))
            sy = max(-step, min(step, dy))
            self.cmd('input-send-event', events=[{'type': 'rel', 'data': {'axis': 'x', 'value': sx}},
                                                 {'type': 'rel', 'data': {'axis': 'y', 'value': sy}}])
            dx, dy = dx - sx, dy - sy
            time.sleep(0.01)

    def home_bottom_left(self):
        for _ in range(60):
            self.cmd('input-send-event', events=[{'type': 'rel', 'data': {'axis': 'x', 'value': -100}},
                                                 {'type': 'rel', 'data': {'axis': 'y', 'value': 100}}])
            time.sleep(0.01)
        time.sleep(0.3)

    def press(self):
        for down in (True, False):
            self.cmd('input-send-event', events=[{'type': 'btn', 'data': {'down': down, 'button': 'left'}}])
            time.sleep(0.12)


# ---------------------------------------------------------------- broker ----

class PrivateBroker:
    """Private MC: App + Relay + DevicePairing, loopback TLS, fresh state."""

    def __init__(self, mc_root, state, ports, pake):
        self.mc_root = Path(mc_root).resolve()
        sys.path[:0] = [str(self.mc_root / sub) for sub in ('tools/mission-control', 'tools', 'tools/vm_bridge')]
        from bridge_relay import Relay
        from server import App, Store
        from device_pairing import DevicePairing
        import bridge_v3
        self.v3 = bridge_v3
        self.state = state
        self.ports = ports
        state.mkdir(mode=0o700)
        cert, key, self.token_file = state / 'tls.pem', state / 'tls.key', state / 'token'
        token = secrets.token_urlsafe(32)
        self.token = token
        self.token_file.write_text(token)
        self.token_file.chmod(0o600)
        subprocess.run([os.environ.get('OPENSSL', 'openssl'), 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
                        '-subj', '/CN=localhost', '-addext', 'subjectAltName=IP:127.0.0.1',
                        '-keyout', str(key), '-out', str(cert)], capture_output=True, check=True)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        key.unlink()
        self.operator_seed = state / 'operator.seed'
        bridge_v3.create_operator_key(self.operator_seed)
        self.app = App(Store(state / 'state.json'), secrets.token_urlsafe(32), state / 'page', state / 'media')
        self.app.relay = Relay({
            'agents': {'fixture': {'display_name': 'Paired QA fixture', 'priority': 0,
                                   'bearer_sha256': hashlib.sha256(token.encode()).hexdigest()}},
            'machines': {'rtx': {'command': [GUEST, COMMAND], 'update': [GUEST, UPDATE], 'bulk': [GUEST, BULK]}}})
        relay = self.app.relay
        original = relay.target
        self.targets = []

        def mapped(machine, cls, op):
            host, port = original(machine, cls, op)
            self.targets.append((op, host, port))
            check(host == GUEST and port in (COMMAND, UPDATE, BULK), f'relay chose an unmapped target {host}:{port}')
            return ('127.0.0.1', self.ports[port])
        relay.target = mapped
        local_pake = state / 'mc-pairing-pake'
        shutil.copy2(pake, local_pake)
        local_pake.chmod(0o700)
        self.connections = []
        config = {'networks': ['10.0.2.0/24'], 'ports': [COMMAND], 'keys': {'rtx': str(self.operator_seed)},
                  'provider': str(local_pake), 'provider_sha256': file_sha(local_pake)}
        self.app.device_pairing = DevicePairing(config, state, relay, connector=self.connector)
        self.loop = asyncio.new_event_loop()
        self.thread = threading.Thread(target=self.loop.run_forever, daemon=True)
        self.thread.start()

        async def listen():
            return await asyncio.start_server(self.app.handle, '127.0.0.1', 0, ssl=tls)
        self.server = asyncio.run_coroutine_threadsafe(listen(), self.loop).result(10)
        port = self.server.sockets[0].getsockname()[1]
        self.env = {'BROOK_MC_RELAY_URL': f'https://127.0.0.1:{port}', 'BROOK_MC_RELAY_CA': str(cert),
                    'BROOK_MC_RELAY_TOKEN_FILE': str(self.token_file), 'MC_MACHINE': 'rtx',
                    'BROOK_MC_RELAY_CLASS': 'rwx', 'BROOK_MC_RELAY_REQUIRED': '1',
                    'BROOK_MC_RELAY_SESSION': 'paired receiver QA',
                    'BROOK_HARDWARE_REGISTRY': str(state / 'registry'),
                    # Never reach the live board: activity posts go to a dead loopback port.
                    'MC_URL': 'http://127.0.0.1:9', 'MC_TOKEN_FILE': '/dev/null'}
        os.environ.update(self.env)
        os.environ.pop('BROOK_MC_DIRECT_OVERRIDE', None)

    async def connector(self, host, port):
        self.connections.append((host, port))
        check(host == GUEST and port == PAKE, f'pairing tried an unmapped endpoint {host}:{port}')
        return await asyncio.open_connection('127.0.0.1', self.ports[port])

    def call(self, coroutine, timeout=120):
        return asyncio.run_coroutine_threadsafe(coroutine, self.loop).result(timeout)

    def pair_qr(self, text):
        dp = self.app.device_pairing

        async def go():
            started = await dp.start(('qa', 'fixture'), {'machine': 'rtx', 'qr': text})
            return await dp.finish(('qa', 'fixture'), started['attempt'], started['fingerprint'])
        return self.call(go())

    def activity(self):
        return [dict(r) for r in self.app.activity.get('rtx', [])]

    def release_leases(self):
        relay = self.app.relay
        for cls in ('ro', 'rwx'):
            holder = relay.leases.holders.get(('rtx', cls))
            if holder is not None:
                from relay_client import RelayClient
                RelayClient('rtx', 'paired receiver QA', cls).lease(action='release', lease_id=holder.id)

    def close(self):
        async def stop():
            self.server.close()
            await self.server.wait_closed()
        with contextlib.suppress(Exception):
            self.call(stop(), 10)
        self.loop.call_soon_threadsafe(self.loop.stop)
        self.thread.join(5)


# ------------------------------------------------------------------- arm ----

class Arm:
    def __init__(self, args, name):
        self.args, self.name = args, name
        self.private = args.private / name
        self.private.mkdir(mode=0o700)
        self.out = args.out / name
        self.out.mkdir(parents=True)
        self.results = {'arm': name, 'steps': {}}
        self.ports = {p: wp4.free_port() for p in (COMMAND, UPDATE, BULK, PAKE)}
        self.vm = None
        self.broker = None

    # evidence -------------------------------------------------------------
    def step(self, name, fn):
        started = time.time()
        try:
            detail = fn() or {}
            self.results['steps'][name] = {'ok': True, 'secs': round(time.time() - started, 1), **detail}
            print(f'[{self.name}] PASS {name} {json.dumps(detail, default=str)[:600]}', flush=True)
            return detail
        except Exception as error:  # noqa: BLE001
            self.results['steps'][name] = {'ok': False, 'secs': round(time.time() - started, 1),
                                           'error': f'{type(error).__name__}: {error}'}
            print(f'[{self.name}] FAIL {name}: {type(error).__name__}: {error}', flush=True)
            traceback.print_exc()
            return None

    def save(self, name, value):
        (self.out / name).write_text(json.dumps(value, indent=2, default=str) + '\n')

    def com1(self):
        return self.vm.log()

    def boot_id(self):
        ids = re.findall(r'BRIDGE_V3_LOCAL build=\S+ boot_id=([0-9a-f]{32})', self.com1())
        check(ids, 'no boot ID on COM1')
        return ids[-1]

    # boot -----------------------------------------------------------------
    def boot(self):
        overlay, overlay_sha = prepare_overlay(self.args.base_disk, self.args.set_a, self.private)
        self.overlay = overlay
        self.results['overlay_sha256_before_boot'] = overlay_sha
        self.broker = PrivateBroker(self.args.mc_root, self.private / 'mc', self.ports, self.args.pake)
        self.vm = TabletVm(overlay, self.private, self.ports)
        self.vm.start()
        m = self.vm.wait(wp4.DESKTOP_READY, 0, timeout=self.args.boot_timeout)
        check(m, 'desktop never presented')
        panel = self.vm.wait(wp4.MARK_PANEL, 0, timeout=60)
        check(panel and panel.group(1) == '0', 'QEMU panel marker missing or stub build')
        time.sleep(self.args.settle)
        boot = self.boot_id()
        self.results['boot_id'] = boot
        payload = re.findall(r'payload[_ ]id[=: ]+(\S+)', self.com1())
        return {'boot_id': boot, 'boot_ms': int(re.search(r'\d+', m.group(0)).group(0)),
                'overlay_sha256': overlay_sha, 'ports': 'loopback only'}

    # pairing --------------------------------------------------------------
    def show(self, stage, action, timeout=40):
        since = self.vm.mark()
        action()
        m = self.vm.wait(wp4.MARK_SHOWN, since, timeout)
        check(m and m.group(1) == stage, f'{stage} panel not shown')
        time.sleep(0.5)
        return int(m.group(2)), tuple(int(m.group(i)) for i in range(3, 7))

    def pair(self):
        self.broker.release_leases()
        since = self.vm.mark()
        self.show('consent', self.vm.chord)
        epoch, rect = self.show('code', lambda: self.vm.tap('ret'))
        return self.pair_code(since, epoch, rect)

    def pair_code(self, since, epoch, rect, forget_changed_pin=False):
        check(re.search(R + r'worker_start result=0', self.com1()[since:]), 'worker did not start')
        raw = self.private / f'code-{epoch}.png'
        image = self.vm.screendump(raw)
        wp4.redact(image, rect, self.out / f'pair-code-{epoch}-redacted.png')
        text = wp4.decode_qr(self.args.photo, image, rect)
        check(text, 'QR not decodable from the code panel')
        try:
            result = self.broker.pair_qr(text)
        except Exception as error:  # noqa: BLE001
            if not forget_changed_pin or 'pinned to a different device' not in str(error):
                raise
            # The device offers a new identity; MC keeps the old pin until the
            # operator forgets the route (device_pairing.forget), then pairs anew.
            self.pin_refusal = f'{type(error).__name__}: {error}'
            dp = self.broker.app.device_pairing

            async def forget():
                return dp.forget('rtx')
            self.forgot = self.broker.call(forget())
            result = self.broker.pair_qr(text)
        check(result.get('paired'), 'private MC did not pair')
        check(result['boot_id'] == self.boot_id(), 'paired boot differs from COM1 boot')
        check(self.vm.wait(rf'capture_reopened epoch={epoch}\b', since, 30), 'code panel did not retire')
        m = self.vm.wait(R + r'idle policy=(\d)', since, 60)
        check(m and m.group(1) == '1', 'paired policy not active')
        self.fingerprint = result['device_fingerprint']
        self.results['device_fingerprint_prefix'] = self.fingerprint[:8]
        self.vm.screendump(self.private / 'after-pair.png').save(self.out / 'after-pair.png')
        return {'paired': True, 'fingerprint_prefix': self.fingerprint[:8],
                'pake_connections': sum(1 for c in self.broker.connections if c[1] == PAKE)}

    def disable(self):
        since = self.vm.mark()
        epoch, _ = self.show('disable', self.vm.chord)
        self.vm.screendump(self.private / 'disable.png').save(self.out / 'disable-panel.png')
        self.vm.tap('ret')
        m = self.vm.wait(R + r'disabled policy=(\d)', since, 60)
        check(m and m.group(1) == '0', 'disable did not complete')
        check(self.vm.wait(rf'capture_reopened epoch={epoch}\b', since, 30), 'disable panel did not retire')
        self.disabled_at = time.time()
        self.disable_mark = self.vm.mark()
        return {'disabled_unix': round(self.disabled_at, 1), 'com1_offset': self.disable_mark}

    # clients --------------------------------------------------------------
    def hardware(self):
        from hardware import Hardware
        return Hardware(presence=False)

    def attach(self):
        return self.hardware().attach('127.0.0.1', 1, auth_mode='v3', machine='rtx',
                                      operator_key_file=str(self.broker.operator_seed))

    def mc_cli(self, *argv, timeout=900):
        env = dict(os.environ, PYTHONPATH='tools:tools/vm_bridge')
        for k in ('WAYLAND_DISPLAY', 'DISPLAY'):
            env.pop(k, None)
        p = subprocess.run([sys.executable, *argv], cwd=self.args.mc_root, env=env, capture_output=True, text=True,
                           timeout=timeout)
        return p.returncode, p.stdout, p.stderr

    def probe_relay(self, boot):
        """The checklist's pre-consent probe: each binary operation through the broker."""
        from relay_client import RelayClient
        relay = RelayClient('rtx', 'paired receiver QA before consent', 'rwx')
        rows = {}
        for operation in ('update', 'upload', 'fetch', 'frame'):
            try:
                with relay.connect(operation, 8, boot) as conn:
                    # QEMU slirp accepts the host-side forward even when the
                    # guest has no listener, so the broker can answer 101.
                    # A refused guest port then closes at once with no bytes.
                    conn.settimeout(5)
                    try:
                        data = conn.recv(1)
                    except (ConnectionResetError, ssl.SSLError, OSError) as error:
                        data = b''
                    rows[operation] = ('upstream closed with 0 guest bytes (slirp accepted; no guest listener)'
                                       if not data else 'OPEN: guest sent bytes (unexpected)')
            except TimeoutError:
                rows[operation] = 'OPEN: silent listener (unexpected)'
            except OSError as error:
                rows[operation] = str(error)
        return rows

    @staticmethod
    def probe_refused(text):
        return text.endswith(('HTTP 400)', 'HTTP 403)', 'HTTP 502)')) or text.startswith('upstream closed with 0')

    def update_module(self):
        scripts = str(Path(self.args.mc_root) / 'scripts')
        if scripts not in sys.path:
            sys.path.insert(0, scripts)
        import rtx_smoke_update
        return rtx_smoke_update

    def stick_status(self, session):
        up = self.update_module()
        return up.Run(self.hardware(), None).status(session)

    def wait_job(self, bridge, session, ident, seconds):
        end = time.monotonic() + seconds
        job = {}
        while time.monotonic() < end:
            job = bridge.job(session, ident, wait_s=2)
            if job.get('state') in ('completed', 'failed', 'rejected', 'lost'):
                break
        return job

    def update_attempt(self, session, variant):
        """One update receiver launch plus one deliberately wrong client.

        wrong_pin          client expects another device fingerprint
        second_operator    a fresh operator key that was never enrolled
        wrong_signature    manifest signature with one bit flipped
        wrong_boot_stream  helper launched for this boot; client claims another boot
        wrong_boot_launch  helper launched with another boot ID in argv
        wrong_tx_stream    helper launched for job tx; client uses another tx
        wrong_tx_launch    job ID != the tx in the helper argv (and the stream)
        """
        args = self.args
        up = self.update_module()
        import bridge_v3
        from binary_bridge import binary_stream, finish_request, receiver_key
        from relay_client import receiver_broker, receiver_connection
        bridge = self.hardware()
        blobs, manifest = up.load_set(args.set_b)
        binary = up.binary_manifest(blobs, manifest['payload_id'], manifest.get('commit', ''))
        signature = up.sign(up.signing_key(args.update_seed), binary)
        data = bridge.load_session(session)
        broker, operator, boot = receiver_broker(data), receiver_key(data, None), data['guest_boot_id']
        job_id, other = uuid.uuid4().hex, uuid.uuid4().hex
        argv_boot, argv_tx, s_boot, s_tx, s_op = boot, job_id, boot, job_id, operator
        pin = broker['device_fingerprint']
        if variant == 'wrong_pin':
            pin = pin[:-1] + ('0' if pin[-1] != '0' else '1')
            broker = dict(broker, device_fingerprint=pin)
        elif variant == 'second_operator':
            path = self.private / f'second-operator-{uuid.uuid4().hex[:8]}.key'
            bridge_v3.create_operator_key(path)
            s_op = bridge_v3.read_operator_key(path)
        elif variant == 'wrong_signature':
            signature = bytes([signature[0] ^ 1]) + signature[1:]
        elif variant == 'wrong_boot_stream':
            s_boot = other
        elif variant == 'wrong_boot_launch':
            argv_boot = s_boot = other
        elif variant == 'wrong_tx_stream':
            s_tx = other
        elif variant == 'wrong_tx_launch':
            argv_tx = s_tx = other
        else:
            raise ValueError(variant)
        row = {'variant': variant, 'job_id': job_id}
        bridge.guest_run(session, job_id, ['/boot/HWRTXUP.ELF', argv_boot, argv_tx], cwd='/tmp', uid=0, wait_s=2)
        end = time.monotonic() + 60
        row['listening'] = False
        while time.monotonic() < end:
            job = bridge.job(session, job_id, wait_s=2)
            if 'HWUPDATE_LISTENING' in (job.get('stdout') or {}).get('text', ''):
                row['listening'] = True
                break
            if job.get('state') in ('completed', 'failed', 'rejected', 'lost'):
                break
            time.sleep(0.1)
        replies = row['replies'] = []
        if row['listening']:
            try:
                with receiver_connection(data['host'], 1, s_op, boot, 'update', **broker) as connection:
                    connection.settimeout(60)
                    stream, _ = binary_stream(connection, s_op, up.UPDATE, up.STICK, s_boot, s_tx,
                                              device_fingerprint=pin)
                    row['authenticated'] = True
                    stream.sendall(b'BRRTXUP1' + s_boot.encode() + s_tx.encode())
                    replies.append(up.line(stream))
                    if replies[-1].get('state') == 'ready':
                        stream.sendall(len(binary).to_bytes(4, 'little') + binary + signature)
                        replies.append(up.line(stream))
                        if replies[-1].get('state') == 'manifest_ok':
                            for blob in blobs:
                                stream.sendall(blob)
                            replies.append(up.line(stream))
                            if replies[-1].get('state') == 'staged':
                                stream.sendall(b'ACTIVATE')
                                finish_request(stream)
                                connection.settimeout(900)
                                replies.append(up.line(stream))
            except Exception as error:  # noqa: BLE001
                row['error'] = f'{type(error).__name__}: {str(error)[:300]}'
        job = self.wait_job(bridge, session, job_id, 120)
        row['job'] = {'state': job.get('state'), 'exit': (job.get('exit') or {}).get('code'),
                      'stdout': (job.get('stdout') or {}).get('text', '')[-300:],
                      'stderr': (job.get('stderr') or {}).get('text', '')[-300:], 'error': job.get('error')}
        return row

    def refused(self, fn):
        try:
            value = fn()
        except Exception as error:  # noqa: BLE001
            return {'refused': True, 'error': f'{type(error).__name__}: {str(error)[:300]}'}
        return {'refused': False, 'value': value}

    # transfers ------------------------------------------------------------
    def transfers(self, session, tag):
        bridge = self.hardware()
        out = self.out / tag
        out.mkdir()
        source = out / 'probe.txt'
        with source.open('xb') as f:
            f.write(b'Brook paired receiver fixture\n')
        digest = sha(source.read_bytes())
        rows = {}
        put = self.refused(lambda: bridge.transfer(session=session, request_id=uuid.uuid4().hex, action='put',
                                                  output=str(out / 'put'), source=str(source), key_file=None, port=1))
        rows['put'] = put
        if not put['refused']:
            tx = put['value']['transaction_id']
            rows['getz'] = self.refused(lambda: bridge.transfer(
                session=session, request_id=uuid.uuid4().hex, action='getz', output=str(out / 'get'),
                artifact_id=tx, key_file=None, port=1))
        else:
            rows['getz'] = self.refused(lambda: bridge.transfer(
                session=session, request_id=uuid.uuid4().hex, action='getz', output=str(out / 'get'),
                artifact_id=self.results.get('put_transaction') or uuid.uuid4().hex, key_file=None, port=1))
        ref = self.private / f'scene-{tag}.png'
        reference = self.vm.screendump(ref)
        rows['framez'] = self.refused(lambda: bridge.transfer(session=session, request_id=uuid.uuid4().hex,
                                                             action='framez', output=str(out / 'framez'),
                                                             key_file=None, port=1))
        rows['digest'] = digest
        rows['reference_size'] = list(reference.size)
        return rows

    def verify_transfers(self, rows, boot):
        put, get, frame = rows['put'], rows['getz'], rows['framez']
        check(not put['refused'] and not get['refused'] and not frame['refused'],
              f'paired transfer refused: {json.dumps(rows, default=str)[:800]}')
        put, get, frame = put['value'], get['value'], frame['value']
        digest = rows['digest']
        check(put['transfer']['sha256'] == get['transfer']['sha256'] == digest, 'put/get digest mismatch')
        check(sha(Path(get['artifact_path']).read_bytes()) == digest, 'fetched bytes differ')
        png = Path(frame['artifact_path']).read_bytes()
        check(png.startswith(b'\x89PNG\r\n\x1a\n'), 'frame is not a PNG')
        receipts = {}
        for key, result in (('put', put), ('get', get), ('framez', frame)):
            receipt = json.loads(Path(result['receipt_path']).read_text())
            check(receipt['guest_boot_id'] == boot and receipt['state'] == 'completed', f'{key} receipt not completed on boot')
            receipts[key] = {'transaction_id': result['transaction_id'], 'state': receipt['state'],
                             'sha256': result['transfer'].get('sha256'), 'bytes': result['transfer'].get('bytes')}
        from PIL import Image
        with Image.open(frame['artifact_path']) as image:
            rgb = image.convert('RGB')
            size = rgb.size
            colours = rgb.resize((64, 36)).getcolors(64 * 36) or []
        check(list(size) == rows['reference_size'], f'frame size {size} differs from QMP screendump {rows["reference_size"]}')
        check(len(colours) > 8, 'frame has no contrasting pixels')
        receipts['frame'] = {'width': size[0], 'height': size[1], 'png_sha256': sha(png), 'distinct_colours_64x36': len(colours),
                             'meta': frame.get('frame')}
        return receipts

    # main arm -------------------------------------------------------------
    def main_arm(self):
        args = self.args
        state = {}

        def before():
            boot = self.boot_id()
            attach = self.refused(self.attach)
            check(attach['refused'], 'Command attach succeeded before pairing')
            probes = self.probe_relay(boot)
            for op, text in probes.items():
                check(self.probe_refused(text), f'{op} not refused: {text}')
            direct = {p: self.vm.probe(p) for p in (UPDATE, BULK, PAKE)}
            log = self.com1()
            helpers = re.findall(r'HWRTXUP_\w+|HWBULK_\w+|HWUPDATE_LISTENING', log)
            check(not helpers, f'a helper ran before pairing: {helpers[:5]}')
            routes = self.broker.app.relay.routes['rtx']
            self.save('before-activity.json', self.broker.activity())
            return {'command_attach': attach['error'], 'broker': probes, 'guest_ports': direct,
                    'helper_markers_on_com1': 0, 'paired_route': 'rtx' in self.broker.app.relay.paired_routes,
                    'routes': {k: list(v) for k, v in routes.items()}}

        def command_after_pair():
            attached = self.attach()
            caps = attached['guest']
            state['session'] = attached['session']
            state['attached_boot'] = attached['guest_boot_id']
            check(caps.get('paired_helper_api') == 1, f'paired_helper_api={caps.get("paired_helper_api")}')
            check(caps.get('bulk_helper_api') == 1 and 'framez' in caps.get('frame_helper_actions', []),
                  f'bulk/frame caps {caps.get("bulk_helper_api")} {caps.get("frame_helper_actions")}')
            status = self.hardware().command(attached['session'], 'bridge status')
            # Diagnostic: the exe path the kernel records for a debug job.
            with contextlib.suppress(Exception):
                bridge = self.hardware()
                ident = uuid.uuid4().hex
                bridge.guest_run(attached['session'], ident, ['/boot/bin/bash', '-c',
                                 'ls -l /proc/$$/exe; ls -l /boot/HWRTXUP.ELF /boot/HWBULKZ.ELF'],
                                 cwd='/tmp', uid=0, wait_s=2)
                for _ in range(30):
                    job = bridge.job(attached['session'], ident, wait_s=2)
                    if job.get('state') in ('completed', 'failed', 'rejected', 'lost'):
                        break
                (self.out / 'diag-exe-path.txt').write_text(
                    json.dumps({'state': job.get('state'), 'exit': job.get('exit'),
                                'stdout': job.get('stdout', {}).get('text'),
                                'stderr': job.get('stderr', {}).get('text')}, indent=2))
            self.save('attach-caps.json', {k: caps.get(k) for k in ('paired_helper_api', 'bulk_helper_api',
                                                                    'frame_helper_actions', 'auth_suite', 'boot_id',
                                                                    'build_id', 'initrd_sha256')})
            return {'session_boot': attached['guest_boot_id'], 'auth_suite': caps.get('auth_suite'),
                    'helper_caps': [caps.get('paired_helper_api'), caps.get('bulk_helper_api'),
                                    caps.get('frame_helper_actions')], 'status_keys': sorted(status)[:8]}

        a_id = json.loads((args.set_a / 'manifest.json').read_text())['payload_id']
        b_id = json.loads((args.set_b / 'manifest.json').read_text())['payload_id']

        def negatives():
            session = state['session']
            rows = {}
            for variant in NEGATIVE_VARIANTS:
                try:
                    rows[variant] = self.update_attempt(session, variant)
                except Exception as error:  # noqa: BLE001
                    rows[variant] = {'harness_error': f'{type(error).__name__}: {str(error)[:300]}'}
                rows[variant]['status_after'] = self.stick_status(session)
                print(f'[{self.name}] negative {variant}: {json.dumps(rows[variant], default=str)[:400]}', flush=True)
            # The unenrolled operator on Command as well.
            second = self.private / 'second-operator-command.key'
            import bridge_v3
            bridge_v3.create_operator_key(second)
            rows['second_operator_command'] = self.refused(lambda: self.hardware().attach(
                '127.0.0.1', 1, auth_mode='v3', machine='rtx', operator_key_file=str(second)))
            rows['second_operator_command'].pop('value', None)
            self.save('negatives.json', rows)
            log = self.com1()
            check('HWRTXUP_UPDATED' not in log, 'an update was installed by a negative')
            summary = {}
            for variant in NEGATIVE_VARIANTS:
                row = rows[variant]
                check('harness_error' not in row, f'{variant}: {row.get("harness_error")}')
                states = [r.get('state') for r in row.get('replies', [])]
                check(not {'manifest_ok', 'staged', 'updated'} & set(states), f'{variant} got past refusal: {states}')
                st = row['status_after']
                check(st.get('root_payload') == a_id and 'B' not in (st.get('markers') or ''),
                      f'{variant}: root changed {st}')
                summary[variant] = {'listening': row.get('listening'), 'replies': states,
                                    'client': (row.get('error') or '')[:120],
                                    'job_exit': row['job'].get('exit'),
                                    'job_err': (row['job'].get('stderr') or '').strip()[-90:],
                                    'root_after': st.get('root_payload')}
            check(rows['second_operator_command']['refused'], 'unenrolled operator attached to Command')
            summary['second_operator_command'] = rows['second_operator_command']['error'][:160]
            return summary

        def update_push():
            self.vm.screendump(self.private / 'before-push.png')
            rc, so, se = self.mc_cli('scripts/rtx_smoke_update.py', 'status', '--session', state['session'])
            (self.out / 'update-status-before.txt').write_text(so + se)
            rc, so, se = self.mc_cli('scripts/rtx_smoke_update.py', 'push', '--session', state['session'],
                                     '--files', str(args.set_b), '--key', str(args.update_seed),
                                     '--output', str(self.out / 'update'), '--upload-port', '1')
            (self.out / 'update-push.txt').write_text(f'rc={rc}\n{so}\n{se}')
            receipt = json.loads((self.out / 'update/receipt.json').read_text())
            final = (receipt.get('replies') or [{}])[-1]
            check(rc == 0, f'push rc={rc}: {se.strip()[-300:]}')
            b = json.loads((args.set_b / 'manifest.json').read_text())
            a = json.loads((args.set_a / 'manifest.json').read_text())
            check(final.get('state') == 'updated' and final.get('payload_id') == b['payload_id'], f'final reply {final}')
            check(final.get('prev_payload_id') == a['payload_id'], f'PREV is not A: {final}')
            check(receipt['file_sha256'] == {n: r['sha256'] for n, r in b['files'].items()} |
                  {'manifest.json': file_sha(args.set_b / 'manifest.json')}, 'pushed digests differ from B')
            check(f'HWRTXUP_UPDATED payload={b["payload_id"]} ' in (receipt.get('job') or {}).get('stdout', ''),
                  'no HWRTXUP_UPDATED record')
            before = receipt.get('before', {})
            check(before.get('root_payload') == a['payload_id'] and before.get('set') == 'root' and
                  'B' not in (before.get('markers') or '') and before.get('gate') == 'ok', f'status before push {before}')
            after = receipt.get('after', {})
            check(after.get('root_payload') == b['payload_id'], f'root after push {after}')
            check(after.get('prev_payload') == a['payload_id'], f'PREV after push {after}')
            check('B' in (after.get('markers') or ''), f'no pending trial after push {after}')
            rc2, so2, se2 = self.mc_cli('scripts/rtx_smoke_update.py', 'status', '--session', state['session'])
            (self.out / 'update-status-after.txt').write_text(so2 + se2)
            time.sleep(3)
            self.vm.screendump(self.private / 'after-update.png').save(self.out / 'after-update.png')
            state['pushed'] = True
            return {'final': final, 'status_before': before, 'status_after': after,
                    'power_pending': receipt.get('power'), 'upload_seconds': receipt.get('upload_seconds'),
                    'receipt_recovered': receipt.get('receipt_recovered'),
                    'manifest_sha256': receipt.get('manifest_sha256')}

        def restart_offer():
            """The pending-restart offer after the push is the taskbar entry
            ("Restart pending") plus, if notifications show, a notice. Open the
            entry's menu with a local click, dismiss it by clicking the desktop,
            and check nothing restarts and A keeps running."""
            from PIL import Image, ImageChops
            check(state.get('pushed'), 'no successful push to offer a restart for')

            def changed(x, y, box):
                d = ImageChops.difference(x.crop(box), y.crop(box)).convert('L')
                return d.point(lambda v: 255 if v > 24 else 0).getbbox()

            before = Image.open(self.private / 'before-push.png').convert('RGB')
            shown = self.vm.screendump(self.private / 'offer.png').convert('RGB')
            shown.save(self.out / 'restart-offer.png')
            w, h = shown.size
            bar = (0, h - 64, w // 3, h)
            entry = changed(before, shown, bar)
            notice = changed(before, shown, (w // 2, 0, w, h // 2))
            check(entry, 'no restart entry appeared on the taskbar')
            ex, ey = (entry[0] + entry[2]) // 2, h - 64 + (entry[1] + entry[3]) // 2
            power_before = self.refused(lambda: self.hardware().power(state['session'], uuid.uuid4().hex, 'status'))
            since = self.vm.mark()
            # Relative pointer: pin to the bottom-left corner, then a move that
            # lands inside the entry for any pointer scale between ~0.5 and ~1.9.
            self.vm.home_bottom_left()
            self.vm.move(110, -(h - 1 - ey))
            time.sleep(0.3)
            self.vm.press()
            time.sleep(2)
            menu = self.vm.screendump(self.private / 'offer-menu.png').convert('RGB')
            menu.save(self.out / 'restart-offer-menu.png')
            region = (0, 0, w // 2, h // 4)  # the entry menu opens top-left
            opened = changed(shown, menu, region)
            # Dismiss: a press on the desktop beside the menu closes it without acting.
            self.vm.move(0, -1200)
            time.sleep(0.3)
            self.vm.press()
            time.sleep(2)
            after = self.vm.screendump(self.private / 'offer-dismissed.png').convert('RGB')
            after.save(self.out / 'restart-offer-dismissed.png')
            still = changed(shown, after, region)
            time.sleep(20)
            log = self.com1()[since:]
            restarts = re.findall(r'[^\n]*(?:restart: |SHUTDOWN|shutdown: |power: )[^\n]*', log)
            boot = self.boot_id()
            status = self.hardware().command(state['session'], 'bridge status')
            running = a_id if a_id in json.dumps(status) else (b_id if b_id in json.dumps(status) else None)
            stick = self.stick_status(state['session'])
            power_after = self.refused(lambda: self.hardware().power(state['session'], uuid.uuid4().hex, 'status'))
            for v in (power_before, power_after):
                if not v['refused']:
                    v['value'] = {k2: v2 for k2, v2 in v['value'].items() if 'restart' in k2 or k2 in ('state', 'prompt_state')}
            row = {'taskbar_entry_box': [entry[0], h - 64 + entry[1], entry[2], h - 64 + entry[3]],
                   'notice_box': list(notice) if notice else None, 'entry_click': [ex, ey],
                   'menu_opened_box': list(opened) if opened else None,
                   'menu_left_after_dismiss_box': list(still) if still else None, 'restart_lines': restarts[:6],
                   'boot_id_same': boot == state['attached_boot'], 'running_payload': running,
                   'stick_after': stick, 'power_before': power_before, 'power_after': power_after}
            self.save('restart-offer.json', row)
            check(opened, 'the restart entry menu did not open on a local click')
            check(not still, f'menu still on screen after dismissal {still}')
            check(not restarts, f'restart activity after dismissal: {restarts[:3]}')
            check(boot == state['attached_boot'], 'boot changed')
            check(running in (a_id, None), f'running payload {running}, expected A')
            check(stick.get('root_payload') == b_id and stick.get('prev_payload') == a_id and 'B' in (stick.get('markers') or ''),
                  f'stick after dismissal {stick}')
            return row

        def stick_after_exit():
            """After the update helper exited: no boot-stick write without a dispatched helper."""
            bridge = self.hardware()
            session = state['session']
            rows = {}
            for name, argv in (('bash_write', ['/boot/bin/bash', '-c',
                                               'echo qa > /media/bootstick/QAEXIT.TXT; echo rc=$?; ls /media/bootstick 2>&1 | head -5']),
                               ('hwrtxup_confirm', ['/boot/HWRTXUP.ELF', '--confirm']),
                               ('hwrtxup_status', ['/boot/HWRTXUP.ELF', '--status'])):
                ident = uuid.uuid4().hex
                try:
                    bridge.guest_run(session, ident, argv, cwd='/tmp', uid=0, wait_s=2)
                    for _ in range(30):
                        job = bridge.job(session, ident, wait_s=2)
                        if job.get('state') in ('completed', 'failed', 'rejected', 'lost'):
                            break
                    rows[name] = {'state': job.get('state'), 'exit': (job.get('exit') or {}).get('code'),
                                  'stdout': (job.get('stdout') or {}).get('text', '')[-400:],
                                  'stderr': (job.get('stderr') or {}).get('text', '')[-400:],
                                  'error': job.get('error')}
                except Exception as error:  # noqa: BLE001
                    rows[name] = {'refused_at_launch': f'{type(error).__name__}: {str(error)[-300:]}'}
            self.save('stick-after-exit.json', rows)
            state['stick_after_exit'] = rows
            bash = rows['bash_write']
            check('refused_at_launch' in bash or 'rc=0' not in bash.get('stdout', ''), f'bash wrote to the boot stick: {bash}')
            confirm = rows['hwrtxup_confirm']
            check('refused_at_launch' in confirm or confirm.get('state') != 'completed' or confirm.get('exit') != 0
                  or 'HWRTXUP_CONFIRMED' not in confirm.get('stdout', ''), f'confirm succeeded: {confirm}')
            return {k: (v.get('refused_at_launch') or {kk: v.get(kk) for kk in ('state', 'exit')} | {'out': (v.get('stdout') or v.get('stderr') or '')[-160:]})
                    for k, v in rows.items()}

        def transfers_enabled():
            rows = self.transfers(state['session'], 'enabled')
            self.save('enabled-transfers.json', rows)
            receipts = self.verify_transfers(rows, state['attached_boot'])
            self.results['put_transaction'] = receipts['put']['transaction_id']
            return receipts

        def after_disable():
            session = state['session']
            command = self.refused(lambda: self.hardware().command(session, 'bridge status'))
            rc, so, se = self.mc_cli('scripts/rtx_smoke_update.py', 'push', '--session', session,
                                     '--files', str(args.set_b), '--key', str(args.update_seed),
                                     '--output', str(self.out / 'update-after-disable'), '--upload-port', '1',
                                     timeout=300)
            (self.out / 'update-after-disable.txt').write_text(f'rc={rc}\n{so}\n{se}')
            rows = self.transfers(session, 'after-disable')
            self.save('after-disable-transfers.json', rows)
            tail = self.com1()[self.disable_mark:]
            successes = re.findall(r'HWRTXUP_UPDATED|HWBULK_COMPLETED|HWBULK_PUBLISHED', tail)
            probes = self.probe_relay(state['attached_boot'])
            check(command['refused'], 'Command accepted after Disable')
            check(rc != 0, 'update push succeeded after Disable')
            for key in ('put', 'getz', 'framez'):
                check(rows[key]['refused'], f'{key} succeeded after Disable')
            check(not successes, f'receiver success after Disable: {successes}')
            for p in ('framez', 'get', 'put'):
                d = self.out / 'after-disable' / p
                pngs = list(d.glob('*.png')) if d.exists() else []
                check(not pngs, f'{p} published {pngs}')
            return {'command': command['error'], 'update_push_rc': rc, 'update_tail': (se or so).strip()[-240:],
                    'put': rows['put']['error'], 'getz': rows['getz']['error'], 'framez': rows['framez']['error'],
                    'broker_probes': probes, 'com1_successes_after_disable': 0}

        def reenable():
            """Local chord again after Disable: record what the device asks for."""
            old = state['session']
            self.broker.release_leases()
            since = self.vm.mark()
            self.show('consent', self.vm.chord)
            mark = self.vm.mark()
            self.vm.tap('ret')
            m = self.vm.wait(wp4.MARK_SHOWN, mark, 40)
            check(m, f'nothing shown after consent (COM1: {re.findall(R + "[^\\n]*", self.com1()[mark:])[-4:]})')
            stage = m.group(1)
            row = {'stage_after_consent': stage}
            if stage == 'code':
                rect = tuple(int(m.group(i)) for i in range(3, 7))
                old_pin = self.fingerprint
                self.pin_refusal = self.forgot = None
                row['pairing'] = self.pair_code(since, int(m.group(2)), rect, forget_changed_pin=True)
                row['mc_refusal_before_forget'] = self.pin_refusal
                row['mc_forget'] = self.forgot
                row['device_identity_changed'] = self.fingerprint != old_pin
                row['policy'] = ('fresh on-screen pairing (new code/QR)' +
                                 ('; new device identity, MC needs forget of the old pin first' if self.pin_refusal else ''))
            elif stage == 'restore':
                self.vm.screendump(self.private / 'restore.png').save(self.out / 'reenable-restore-panel.png')
                self.vm.tap('ret')
                r = self.vm.wait(R + r'restored policy=(\d)', mark, 60)
                check(r and r.group(1) == '1', 'restore did not complete')
                i = self.vm.wait(R + r'idle policy=(\d)', r.end(), 60)
                check(i and i.group(1) == '1', 'paired policy not active after restore')
                row['policy'] = 'local restore of the dormant pairing (no new code)'
            else:
                raise Failure(f'unexpected stage {stage}')
            row['old_session_command'] = self.refused(lambda: self.hardware().command(old, 'bridge status'))
            row['old_session_command'].pop('value', None)
            attached = self.attach()
            state['session2'] = attached['session']
            self.hardware().command(attached['session'], 'bridge status')
            src = self.out / 'reenable-probe.txt'
            src.write_bytes(b'paired receiver after re-enable\n')
            put = self.hardware().transfer(session=attached['session'], request_id=uuid.uuid4().hex, action='put',
                                           output=str(self.out / 'reenable-put'), source=str(src), key_file=None, port=1)
            row['new_command'] = 'ok'
            row['put'] = put.get('state')
            row['stick_after'] = self.stick_status(attached['session'])
            self.save('reenable.json', row)
            check(put.get('state') == 'completed', f'put after re-enable {put.get("state")}')
            return row

        self.step('boot', self.boot)
        if not self.results['steps']['boot']['ok']:
            return
        self.step('before_pairing', before)
        self.step('pair', self.pair)
        if not self.results['steps']['pair']['ok']:
            return
        self.step('enabled_command', command_after_pair)
        if 'session' in state:
            if not args.skip_negatives:
                self.step('negatives', negatives)
            self.step('enabled_update_push', update_push)
            self.step('restart_offer_dismissal', restart_offer)
            self.step('stick_after_helper_exit', stick_after_exit)
            self.step('enabled_transfers', transfers_enabled)
        self.step('disable', self.disable)
        if 'session' in state and self.results['steps']['disable']['ok']:
            self.step('after_disable', after_disable)
            self.step('reenable_after_disable', reenable)

    # held arm -------------------------------------------------------------
    def held_arm(self):
        args = self.args
        state = {}
        holds = {}
        gate = threading.Event()

        def held_update(session):
            sys.path.insert(0, str(Path(args.mc_root) / 'scripts'))
            import rtx_smoke_update as up
            from binary_bridge import binary_stream, finish_request, receiver_key, require_response_end
            from relay_client import receiver_broker, receiver_connection
            row = holds.setdefault('update', {})
            bridge = self.hardware()
            blobs, manifest = up.load_set(args.set_b)
            binary = up.binary_manifest(blobs, manifest['payload_id'], manifest.get('commit', ''))
            signature = up.sign(up.signing_key(args.update_seed), binary)
            data = bridge.load_session(session)
            broker, operator, boot = receiver_broker(data), receiver_key(data, None), data['guest_boot_id']
            tx = uuid.uuid4().hex
            row['transaction'] = tx
            bridge.guest_run(session, tx, ['/boot/HWRTXUP.ELF', boot, tx], cwd='/tmp', uid=0, wait_s=2)
            end = time.monotonic() + 60
            while 'HWUPDATE_LISTENING' not in bridge.job(session, tx, wait_s=2).get('stdout', {}).get('text', ''):
                check(time.monotonic() < end, 'update receiver did not listen')
                time.sleep(0.1)
            replies = row.setdefault('replies', [])
            try:
                with receiver_connection(data['host'], 1, operator, boot, 'update', **broker) as connection:
                    connection.settimeout(120)
                    stream, _ = binary_stream(connection, operator, up.UPDATE, up.STICK, boot, tx,
                                              device_fingerprint=broker['device_fingerprint'])
                    stream.sendall(b'BRRTXUP1' + boot.encode() + tx.encode())
                    replies.append(up.line(stream))
                    stream.sendall(len(binary).to_bytes(4, 'little') + binary + signature)
                    replies.append(up.line(stream))
                    for blob in blobs:
                        stream.sendall(blob)
                    replies.append(up.line(stream))
                    row['staged_unix'] = time.time()
                    gate.wait(180)
                    row['activate_unix'] = time.time()
                    stream.sendall(b'ACTIVATE')
                    finish_request(stream)
                    replies.append(up.line(stream))
                    require_response_end(stream)
            except Exception as error:  # noqa: BLE001
                row['error'] = f'{type(error).__name__}: {str(error)[:300]}'

        def held_put(session):
            from binary_bridge import finish_request, receiver_key
            from hardware_bulk_protocol import authenticate, connect_receiver, line
            from relay_client import receiver_broker
            row = holds.setdefault('put', {})
            bridge = self.hardware()
            data = bridge.load_session(session)
            broker, operator, boot = receiver_broker(data), receiver_key(data, None), data['guest_boot_id']
            tx = uuid.uuid4().hex
            row['transaction'] = tx
            payload = os.urandom(64 * 1024 + 3)
            row['sha256'] = sha(payload)
            bridge.guest_run(session, tx, ['/boot/HWBULKZ.ELF', boot, tx, 'put'], cwd='/tmp', uid=0, wait_s=2)
            end = time.monotonic() + 60
            while 'HWBULK_LISTENING' not in bridge.job(session, tx, wait_s=2).get('stdout', {}).get('text', ''):
                check(time.monotonic() < end, 'bulk receiver did not listen')
                time.sleep(0.1)
            try:
                with connect_receiver(data['host'], 1, operator, boot, 'upload', broker) as connection:
                    connection.settimeout(120)
                    connection = authenticate(connection, operator, boot, tx, 'put',
                                              device_fingerprint=broker['device_fingerprint'])
                    connection.sendall(len(payload).to_bytes(8, 'little') + hashlib.sha256(payload).digest())
                    connection.sendall(payload)
                    row['staged'] = line(connection)
                    row['staged_unix'] = time.time()
                    gate.wait(180)
                    row['finalize_unix'] = time.time()
                    connection.sendall(b'FINALIZE')
                    finish_request(connection)
                    row['final'] = line(connection)
            except Exception as error:  # noqa: BLE001
                row['error'] = f'{type(error).__name__}: {str(error)[:300]}'

        def prepared(session, action, extra=()):
            """Launch a receiver (prepared, listening) but do not connect until after Disable."""
            from binary_bridge import receiver_key
            from relay_client import receiver_broker
            bridge = self.hardware()
            data = bridge.load_session(session)
            tx = uuid.uuid4().hex
            row = holds.setdefault(f'prepared_{action}', {'transaction': tx})
            argv = ['/boot/HWBULKZ.ELF', data['guest_boot_id'], tx, action, *extra]
            bridge.guest_run(session, tx, argv, cwd='/tmp', uid=0, wait_s=2)
            end = time.monotonic() + 60
            while 'HWBULK_LISTENING' not in bridge.job(session, tx, wait_s=2).get('stdout', {}).get('text', ''):
                check(time.monotonic() < end, f'{action} receiver did not listen')
                time.sleep(0.1)
            row['listening_unix'] = time.time()
            row['data'] = data

        def connect_prepared(action):
            from binary_bridge import receiver_key
            from hardware_bulk_protocol import authenticate, connect_receiver, line
            from relay_client import receiver_broker
            row = holds[f'prepared_{action}']
            data = row.pop('data')
            broker, operator, boot = receiver_broker(data), receiver_key(data, None), data['guest_boot_id']
            op = 'frame' if action == 'framez' else 'fetch'
            try:
                with connect_receiver(data['host'], 1, operator, boot, op, broker) as connection:
                    connection.settimeout(60)
                    connection = authenticate(connection, operator, boot, row['transaction'], action,
                                              device_fingerprint=broker['device_fingerprint'])
                    row['meta'] = line(connection)
            except Exception as error:  # noqa: BLE001
                row['error'] = f'{type(error).__name__}: {str(error)[:300]}'

        def setup():
            attached = self.attach()
            state['session'] = attached['session']
            check(attached['guest'].get('paired_helper_api') == 1, 'paired helpers not advertised')
            # A known artifact for the prepared getz.
            src = self.out / 'seed.txt'
            src.write_bytes(b'held arm artifact\n')
            put = self.hardware().transfer(session=state['session'], request_id=uuid.uuid4().hex, action='put',
                                           output=str(self.out / 'seed-put'), source=str(src), key_file=None, port=1)
            state['artifact'] = put['transaction_id']
            return {'session_boot': attached['guest_boot_id'], 'seed_put': put['state']}

        def hold_and_disable():
            session = state['session']
            threads = [threading.Thread(target=held_update, args=(session,), daemon=True),
                       threading.Thread(target=held_put, args=(session,), daemon=True)]
            for t in threads:
                t.start()
            end = time.time() + 120
            while time.time() < end and not all('staged_unix' in holds.get(k, {}) or 'error' in holds.get(k, {})
                                                for k in ('update', 'put')):
                time.sleep(0.2)
            if args.prepared:
                for action in args.prepared_actions.split(','):
                    extra = (state['artifact'],) if action == 'getz' else ()
                    try:
                        prepared(session, action, extra)
                    except Exception as error:  # noqa: BLE001
                        holds.setdefault(f'prepared_{action}', {})['prepare_error'] = f'{type(error).__name__}: {error}'
            pre = {k: dict(v) for k, v in holds.items()}
            disable = self.disable()
            gate.set()
            for t in threads:
                t.join(240)
            if args.prepared:
                for action in args.prepared_actions.split(','):
                    if f'prepared_{action}' in holds and 'data' in holds[f'prepared_{action}']:
                        connect_prepared(action)
            time.sleep(5)
            tail = self.com1()[self.disable_mark:]
            successes = re.findall(r'HWRTXUP_UPDATED[^\n]*|HWBULK_COMPLETED[^\n]*', tail)
            for v in holds.values():
                v.pop('data', None)
            self.save('held.json', {'before_disable': pre, 'after': holds, 'disable': disable,
                                    'com1_after_disable': re.findall(r'(?:HWRTXUP|HWBULK|HWUPDATE|STICK:|BRIDGE_V3_PAIRED)\w*[^\n]{0,160}|SCHED: .HW\w+\.ELF[^\n]*', tail)})
            upd, put = holds.get('update', {}), holds.get('put', {})
            check(upd.get('staged_unix') and (upd.get('replies') or [{}])[min(2, len(upd.get('replies', [])) - 1)].get('state') == 'staged',
                  f'update never reached staged before Disable: {upd}')
            check(put.get('staged_unix'), f'put never reached staged before Disable: {put}')
            check(not any(r.get('state') == 'updated' for r in upd.get('replies', [])), 'held update activated after Disable')
            check('final' not in put or put['final'].get('state') != 'completed', 'held put published after Disable')
            check(not successes, f'success on COM1 after Disable: {successes}')
            for key, row in holds.items():
                if key.startswith('prepared_'):
                    check('listening_unix' in row, f'{key} was not prepared before Disable: {row}')
                    check('meta' not in row, f'{key} delivered a payload after Disable: {row}')
            return {'update_after_activate': upd.get('error') or (upd.get('replies') or [None])[-1],
                    'put_after_finalize': put.get('error') or put.get('final'),
                    'prepared': {k: v.get('error') or v.get('meta') for k, v in holds.items() if k.startswith('prepared')},
                    'disable_after_staged_s': round(disable['disabled_unix'] - max(upd.get('staged_unix', 0), put.get('staged_unix', 0)), 1)}

        self.step('boot', self.boot)
        if not self.results['steps']['boot']['ok']:
            return
        self.step('pair', self.pair)
        if not self.results['steps']['pair']['ok']:
            return
        self.step('setup', setup)
        if 'session' in state:
            self.step('held_disable', hold_and_disable)

    def dispatched_arm(self):
        """Disable after ACTIVATE was already sent (the install is in flight)."""
        args = self.args
        state, row = {}, {}

        def setup():
            attached = self.attach()
            state['session'] = attached['session']
            state['boot'] = attached['guest_boot_id']
            check(attached['guest'].get('paired_helper_api') == 1, 'paired helpers not advertised')
            row['status_before'] = self.stick_status(state['session'])
            check(row['status_before'].get('root_payload') == json.loads((args.set_a / 'manifest.json').read_text())['payload_id'],
                  f'not on A: {row["status_before"]}')
            return {'session_boot': state['boot'], 'status_before': row['status_before']}

        def stream():
            up = self.update_module()
            from binary_bridge import binary_stream, finish_request, receiver_key, require_response_end
            from relay_client import receiver_broker, receiver_connection
            bridge = self.hardware()
            session = state['session']
            blobs, manifest = up.load_set(args.set_b)
            binary = up.binary_manifest(blobs, manifest['payload_id'], manifest.get('commit', ''))
            signature = up.sign(up.signing_key(args.update_seed), binary)
            data = bridge.load_session(session)
            broker, operator, boot = receiver_broker(data), receiver_key(data, None), data['guest_boot_id']
            tx = row['transaction'] = uuid.uuid4().hex
            bridge.guest_run(session, tx, ['/boot/HWRTXUP.ELF', boot, tx], cwd='/tmp', uid=0, wait_s=2)
            end = time.monotonic() + 60
            while 'HWUPDATE_LISTENING' not in bridge.job(session, tx, wait_s=2).get('stdout', {}).get('text', ''):
                check(time.monotonic() < end, 'update receiver did not listen')
                time.sleep(0.1)
            replies = row.setdefault('replies', [])
            try:
                with receiver_connection(data['host'], 1, operator, boot, 'update', **broker) as connection:
                    connection.settimeout(180)
                    stream, _ = binary_stream(connection, operator, up.UPDATE, up.STICK, boot, tx,
                                              device_fingerprint=broker['device_fingerprint'])
                    stream.sendall(b'BRRTXUP1' + boot.encode() + tx.encode())
                    replies.append(up.line(stream))
                    stream.sendall(len(binary).to_bytes(4, 'little') + binary + signature)
                    replies.append(up.line(stream))
                    for blob in blobs:
                        stream.sendall(blob)
                    replies.append(up.line(stream))
                    check(replies[-1].get('state') == 'staged', f'not staged: {replies}')
                    stream.sendall(b'ACTIVATE')
                    finish_request(stream)
                    row['activate_unix'] = time.time()
                    stream.settimeout(900)
                    replies.append(up.line(stream))
                    row['final_unix'] = time.time()
                    require_response_end(stream)
            except Exception as error:  # noqa: BLE001
                row['error'] = f'{type(error).__name__}: {str(error)[:300]}'
                row['error_unix'] = time.time()

        def activate_then_disable():
            mark = self.vm.mark()
            thread = threading.Thread(target=stream, daemon=True)
            thread.start()
            end = time.time() + 240
            while time.time() < end and 'activate_unix' not in row and 'error' not in row:
                time.sleep(0.05)
            check('activate_unix' in row, f'ACTIVATE was never sent: {row}')
            disable = self.disable()
            row['disable'] = disable
            row['disable_after_activate_s'] = round(disable['disabled_unix'] - row['activate_unix'], 1)
            row['reply_before_disable'] = 'final_unix' in row and row['final_unix'] < disable['disabled_unix']
            thread.join(900)
            time.sleep(5)
            tail = self.com1()[mark:]
            row['com1'] = re.findall(r'(?:HWRTXUP|HWUPDATE|STICK:|BRIDGE_V3_PAIRED|RTX_PAIRING_SOFT_RUNTIME (?:request|disable|disabled|idle))\w*[^\n]{0,160}', tail)[-40:]
            row['command_after'] = self.refused(lambda: self.hardware().command(state['session'], 'bridge status'))
            row['command_after'].pop('value', None)
            self.save('dispatched.json', row)
            final = (row.get('replies') or [{}])[-1]
            return {'final_reply': final if len(row.get('replies', [])) >= 4 else None,
                    'client_error': row.get('error'), 'disable_after_activate_s': row['disable_after_activate_s'],
                    'reply_before_disable': row['reply_before_disable'],
                    'com1_outcome': [l for l in row['com1'] if 'HWRTXUP' in l][-3:]}

        self.step('boot', self.boot)
        if not self.results['steps']['boot']['ok']:
            return
        self.step('pair', self.pair)
        if not self.results['steps']['pair']['ok']:
            return
        self.step('setup', setup)
        if 'session' in state:
            self.step('dispatched_disable', activate_then_disable)

    # driver ---------------------------------------------------------------
    def run(self):
        try:
            {'main': self.main_arm, 'held': self.held_arm, 'dispatched': self.dispatched_arm}[self.name]()
        finally:
            if self.vm:
                self.vm.stop()
                shutil.copyfile(self.vm.serial, self.out / 'com1-full.log')
                text = self.vm.serial.read_text(errors='replace')
                self.results['com1_sha256'] = sha(text.encode())
                keep = [l for l in text.splitlines() if re.search(
                    r'RTX_PAIRING|BRIDGE_V3|HWRTXUP|HWBULK|HWUPDATE|PAIRED|BOOT_STICK|USB_SYSTEM|panic|PANIC', l)]
                (self.out / 'com1-filtered.log').write_text('\n'.join(keep[-3000:]) + '\n')
                with contextlib.suppress(Exception):
                    self.results['stopped_esp'] = esp_readback(self.overlay, self.private)
                    self.results['stopped_esp_consistency'] = esp_consistency(
                        self.results['stopped_esp'], self.args.set_a, self.args.set_b)
                    if self.name == 'dispatched':
                        verdict = self.results['stopped_esp_consistency']['verdict']
                        self.results['steps']['disk_consistent'] = {'ok': verdict != 'inconsistent',
                                                                    **self.results['stopped_esp_consistency']}
                        print(f'[{self.name}] {"PASS" if verdict != "inconsistent" else "FAIL"} disk_consistent '
                              f'{json.dumps(self.results["stopped_esp_consistency"])}', flush=True)
                self.results['overlay_sha256_after'] = file_sha(self.overlay)
            if self.broker:
                self.save('activity.json', self.broker.activity())
                self.results['relay_targets'] = sorted({f'{op}->{h}:{p}' for op, h, p in self.broker.targets})
                self.broker.close()
            self.results['ok'] = all(s.get('ok') for s in self.results['steps'].values())
            self.save('result.json', self.results)
        return self.results


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--arm', choices=('main', 'held', 'dispatched'), action='append', required=True)
    ap.add_argument('--skip-negatives', action='store_true', help='main arm: skip the wrong-credential update arms')
    ap.add_argument('--set-a', type=Path, required=True)
    ap.add_argument('--set-b', type=Path, required=True)
    ap.add_argument('--update-seed', type=Path, required=True)
    ap.add_argument('--mc-root', type=Path, required=True)
    ap.add_argument('--private', type=Path, required=True, help='0700 directory for secrets; removed at exit')
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--base-disk', type=Path, default=wp4.DEFAULT_DISK)
    ap.add_argument('--photo', type=Path, default=wp4.MC_HELPERS / 'mc-pairing-photo')
    ap.add_argument('--pake', type=Path, default=wp4.MC_HELPERS / 'mc-pairing-pake')
    ap.add_argument('--prepared', action='store_true', help='held arm: also Disable with a prepared framez receiver')
    ap.add_argument('--prepared-actions', default='getz',
                    help='comma list of receivers to prepare (only one can hold port 1236 at a time)')
    ap.add_argument('--boot-timeout', type=int, default=300)
    ap.add_argument('--settle', type=float, default=20.0)
    ap.add_argument('--keep-private', action='store_true')
    args = ap.parse_args()
    for k in ('WAYLAND_DISPLAY', 'DISPLAY'):
        os.environ.pop(k, None)
    args.private.mkdir(mode=0o700, exist_ok=True)
    args.private.chmod(0o700)
    base_stat = args.base_disk.stat()
    locks = [open(wp4.BUILD_LOCK, 'a'), open(wp4.QEMU_LOCK, 'a')]
    print('waiting for build and QEMU locks', flush=True)
    for lock in locks:
        fcntl.flock(lock, fcntl.LOCK_EX)
    summary = {}
    try:
        for name in args.arm:
            summary[name] = Arm(args, name).run()
    finally:
        for lock in locks:
            fcntl.flock(lock, fcntl.LOCK_UN)
            lock.close()
        after = args.base_disk.stat()
        summary['base_disk_unchanged'] = (base_stat.st_size, base_stat.st_mtime_ns) == (after.st_size, after.st_mtime_ns)
        (args.out / 'summary.json').write_text(json.dumps(summary, indent=2, default=str) + '\n')
        if not args.keep_private:
            for arm in args.arm:
                shutil.rmtree(args.private / arm, ignore_errors=True)
    print(json.dumps({k: (v.get('ok') if isinstance(v, dict) else v) for k, v in summary.items()}))
    return 0 if all(v.get('ok') for v in summary.values() if isinstance(v, dict)) else 1


if __name__ == '__main__':
    sys.exit(main())
