#!/usr/bin/env python3
"""QEMU acceptance for RTX keyless debug pairing (pairing plan section 5).

Boots a BROOK_RTX_PAIRING_QEMU_PANEL kernel from a qcow2 overlay over the
disposable inert-fixture USB disk (ESP kernel + SET.BIN replaced inside the
overlay only), drives the local chord and Enter/Escape through QMP
input-send-event (the guest's own emulated keyboard, so LocalDevice), reads
the protected panel through QMP screendump and decodes the QR with MC's
mc-pairing-photo worker.

Modes
  stub  The kernel was built with BROOK_RTX_PAIRING_QEMU_PANEL_STUB. The code
        stage shows the public tools/testdata/debug-pairing-v1.json vector.
        Runs: cold off, cold-boot negatives, consent -> code -> cancel with
        capture fence markers, screendump/QR decode self-test, optional expiry.
  full  WP1-WP3 integrated kernel and worker. Adds MC DevicePairing (QR and
        typed), paired Command through MC's v3 client, disable, reboot (dormant
        then local restore with no new PAKE) and negatives. Needs --worker
        (the BRKPAIR.ELF the kernel pins) and a Python with PyNaCl and Pillow.

Privacy: codes, words, QR text and code-stage screendumps stay in a private
temporary directory that is deleted at the end (unless --keep-tmp). --out
receives only COM1 logs, non-secret screendumps, the code-stage screendump
with the panel blacked out, and a JSON result without code material.

Resources: one QEMU at a time (flock /tmp/brook-qemu.lock), 4 vCPU, 4 GiB,
-display none, WAYLAND_DISPLAY/DISPLAY stripped, user networking restricted
to localhost forwards (restrict=on: the guest cannot reach the LAN).
"""
import argparse
import asyncio
import contextlib
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT.parent
DEFAULT_DISK = Path('/data/Programming/Brook/rtx-smoke/inert-fixture-usb/disk/DISK.IMG')
DEFAULT_MC = BUILD / 'mc-pairing-remove'
MC_HELPERS = BUILD / 'mc-device-pairing-6dec/build/proof'
OVMF = Path('/nix/store/6jq9jmkhsg1swfyrnf2shnqzrkmfzlgv-OVMF-202602-fd/FV')
VECTOR = ROOT / 'tools/testdata/debug-pairing-v1.json'
WORDLIST = ROOT / 'src/shared/update/debug_pairing_words.txt'
QEMU_LOCK = '/tmp/brook-qemu.lock'
BUILD_LOCK = '/tmp/brook-build.lock'  # memory rule 9 Dec: QEMU also holds the build lock
SECTOR = 512
ESP_FIRST, ESP_SECTORS = 2048, 524288          # make_disk.py layout
GUEST = '10.0.2.15'
BRIDGE_PORT, PAIRING_PORT = 1234, 1238

MARK_PANEL = re.compile(r'RTX_PAIRING_QEMU_PANEL build=test-only hardware=refused stub=(\d)')
MARK_SHOWN = re.compile(r'RTX_PAIRING_SOFT_PANEL shown stage=(\w+) capture=closed epoch=(\d+) rect=(\d+),(\d+),(\d+),(\d+)')
MARK_REOPEN = re.compile(r'RTX_PAIRING_SOFT_PANEL capture_reopened epoch=(\d+)')
MARK_WORKER = re.compile(r'RTX_PAIRING(?:_SOFT_RUNTIME)? worker_start')
DESKTOP_READY = re.compile(r'BOOT: desktop presented in \d+ ms')


class Failure(AssertionError):
    pass


def check(condition, message):
    if not condition:
        raise Failure(message)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def run(*args, **kwargs):
    return subprocess.run([str(a) for a in args], check=True, **kwargs)


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


# ---------------------------------------------------------------- disk ----

def stick_set(kernel, initrd, payload_id):
    """SET.BIN, same layout as scripts/build_rtx_smoke_files.stick_set (checked below)."""
    ident = payload_id.encode()
    raw = struct.pack('<8sQQ', b'BRKSET01', len(kernel), len(initrd))
    raw += hashlib.sha256(kernel).digest() + hashlib.sha256(initrd).digest() + ident.ljust(48, b'\0')
    return raw + struct.pack('<I', zlib.crc32(raw))


def mtools_env():
    return dict(os.environ, MTOOLS_SKIP_CHECK='1')


def esp_read(image, name):
    return subprocess.check_output(['mtype', '-i', f'{image}@@0', '::' + name], env=mtools_env())


ESP_FILES = ('EFI/BOOT/BOOTX64.EFI', 'BROOK.CFG', 'KERNEL/BROOK.ELF', 'INITRD.IMG', 'SET.BIN')


def build_esp(esp, set_dir):
    """A fresh FAT32 BROOK_RTX ESP holding the five boot files of set_dir."""
    with open(esp, 'wb') as f:
        f.truncate(ESP_SECTORS * SECTOR)
    run('mkfs.fat', '-F', '32', '-n', 'BROOK_RTX', esp, capture_output=True)
    for d in ('EFI', 'EFI/BOOT', 'KERNEL'):
        run('mmd', '-i', f'{esp}@@0', '::' + d, env=mtools_env())
    for name in ESP_FILES:
        run('mcopy', '-i', f'{esp}@@0', Path(set_dir) / name, '::' + name, env=mtools_env())
        check(esp_read(esp, name) == (Path(set_dir) / name).read_bytes(), f'ESP readback mismatch {name}')


def prepare_disk(base, kernel, work, worker=None, set_dir=None):
    """qcow2 overlay over the base disk; the ESP is replaced inside the overlay only.
    The boot files come from set_dir, or from the base disk's own ESP."""
    esp = work / 'esp.raw'
    if set_dir:
        build_esp(esp, set_dir)
    else:
        run('dd', f'if={base}', f'of={esp}', 'bs=1M', f'skip={ESP_FIRST * SECTOR}', f'count={ESP_SECTORS * SECTOR}',
            'iflag=skip_bytes,count_bytes', 'conv=sparse', 'status=none')
    initrd = esp_read(esp, 'INITRD.IMG')
    old_kernel = esp_read(esp, 'KERNEL/BROOK.ELF')
    old_set = esp_read(esp, 'SET.BIN')
    payload_id = old_set[88:136].rstrip(b'\0').decode()
    check(stick_set(old_kernel, initrd, payload_id) == old_set, 'SET.BIN layout drifted from the base set')
    if worker:
        # The runtime launches only /boot/BRKPAIR.ELF with the digest pinned in the kernel.
        image = work / 'INITRD.IMG'
        image.write_bytes(initrd)
        run('mcopy', '-o', '-i', image, worker, '::BOOT/BRKPAIR.ELF', env=mtools_env())
        check(subprocess.check_output(['mtype', '-i', str(image), '::BOOT/BRKPAIR.ELF'], env=mtools_env()) ==
              Path(worker).read_bytes(), 'worker readback mismatch')
        initrd = image.read_bytes()
        run('mcopy', '-o', '-i', f'{esp}@@0', image, '::INITRD.IMG', env=mtools_env())
        check(esp_read(esp, 'INITRD.IMG') == initrd, 'INITRD readback mismatch')
        image.unlink()
    new_kernel = kernel.read_bytes()
    check(b'RTX_PAIRING_QEMU_PANEL' in new_kernel, 'kernel lacks the QEMU panel marker (wrong build profile)')
    (work / 'SET.BIN').write_bytes(stick_set(new_kernel, initrd, payload_id))
    for name, source in (('KERNEL/BROOK.ELF', kernel), ('SET.BIN', work / 'SET.BIN')):
        run('mcopy', '-o', '-i', f'{esp}@@0', source, '::' + name, env=mtools_env())
        check(esp_read(esp, name) == Path(source).read_bytes(), f'ESP readback mismatch {name}')
    overlay = work / 'overlay.qcow2'
    run('qemu-img', 'create', '-q', '-f', 'qcow2', '-F', 'raw', '-b', base, overlay)
    run('qemu-io', '-f', 'qcow2', '-c', f'write -s {esp} {ESP_FIRST * SECTOR} {ESP_SECTORS * SECTOR}', overlay,
        stdout=subprocess.DEVNULL)
    esp.unlink()
    return overlay, {'payload_id': payload_id, 'kernel_sha256': sha256(new_kernel),
                     'initrd_sha256': sha256(initrd), 'base_kernel_sha256': sha256(old_kernel)}


# ----------------------------------------------------------------- VM -----

QCODES = {'ctrl': 'ctrl', 'alt': 'alt', 'shift': 'shift', 'f9': 'f9', 'ret': 'ret', 'esc': 'esc'}


class Vm:
    def __init__(self, overlay, work, ports):
        self.overlay, self.work, self.ports = overlay, work, ports
        self.serial = work / 'com1.log'
        self.qmp_path = work / 'qmp.sock'
        self.proc = None
        self.qmp = None
        self.boots = 0

    def start(self):
        vars_ = self.work / 'vars.fd'
        shutil.copyfile(OVMF / 'OVMF_VARS.fd', vars_)
        vars_.chmod(0o600)
        env = {k: v for k, v in os.environ.items() if k not in ('WAYLAND_DISPLAY', 'DISPLAY')}
        fwd = ','.join(f'hostfwd=tcp:127.0.0.1:{host}-:{guest}' for guest, host in self.ports.items())
        args = ['qemu-system-x86_64', '-machine', 'q35,accel=kvm', '-cpu', 'host', '-smp', '4', '-m', '4096',
                '-drive', f'if=pflash,format=raw,readonly=on,file={OVMF}/OVMF_CODE.fd',
                '-drive', f'if=pflash,format=raw,file={vars_}',
                '-device', 'qemu-xhci,id=xhci',
                '-drive', f'file={self.overlay},format=qcow2,if=none,id=u0',
                '-device', 'usb-storage,bus=xhci.0,drive=u0,bootindex=0',
                '-device', 'usb-kbd,bus=xhci.0',
                '-netdev', f'user,id=n0,restrict=on,{fwd}', '-device', 'usb-net,bus=xhci.0,netdev=n0',
                '-display', 'none', '-vga', 'std', '-serial', f'file:{self.serial}',
                '-qmp', f'unix:{self.qmp_path},server=on,wait=off']
        self.proc = subprocess.Popen(args, env=env, stdin=subprocess.DEVNULL)
        for _ in range(100):
            with contextlib.suppress(OSError):
                s = socket.socket(socket.AF_UNIX)
                s.connect(str(self.qmp_path))
                self.qmp = s.makefile('rw')
                break
            time.sleep(0.1)
        check(self.qmp is not None, 'QMP socket did not appear')
        self.qmp.readline()
        self.cmd('qmp_capabilities')
        self.boots += 1

    def cmd(self, name, **arguments):
        self.qmp.write(json.dumps({'execute': name, 'arguments': arguments} if arguments else {'execute': name}) + '\n')
        self.qmp.flush()
        while True:
            reply = json.loads(self.qmp.readline())
            if 'error' in reply:
                raise Failure(f'QMP {name}: {reply["error"].get("desc")}')
            if 'return' in reply:
                return reply['return']

    def log(self):
        try:
            return self.serial.read_text(errors='replace')
        except FileNotFoundError:
            return ''

    def mark(self):
        return len(self.log())

    def wait(self, pattern, since=0, timeout=60):
        pattern = re.compile(pattern) if isinstance(pattern, str) else pattern
        end = time.time() + timeout
        while time.time() < end:
            m = pattern.search(self.log(), since)
            if m:
                return m
            check(self.proc.poll() is None, 'QEMU exited')
            time.sleep(0.25)
        return None

    def absent(self, pattern, since, seconds):
        time.sleep(seconds)
        pattern = re.compile(pattern) if isinstance(pattern, str) else pattern
        return pattern.search(self.log(), since) is None

    def key(self, name, down):
        self.cmd('input-send-event', events=[{'type': 'key', 'data': {
            'down': down, 'key': {'type': 'qcode', 'data': QCODES[name]}}}])
        time.sleep(0.06)

    def tap(self, name):
        self.key(name, True)
        self.key(name, False)

    def chord(self, extra=()):
        for k in ('ctrl', 'alt', *extra, 'f9'):
            self.key(k, True)
        for k in ('f9', *reversed(extra), 'alt', 'ctrl'):
            self.key(k, False)

    def screendump(self, path):
        from PIL import Image
        self.cmd('screendump', filename=str(path), format='png')
        with Image.open(path) as image:
            return image.convert('RGB')

    def probe(self, guest_port, wait=2.0):
        """'open' if the guest accepted the forwarded connection, else 'refused'."""
        host = self.ports[guest_port]
        with socket.create_connection(('127.0.0.1', host), timeout=5) as s:
            s.settimeout(wait)
            try:
                data = s.recv(1)
            except socket.timeout:
                return 'open'           # connected and silent: a listener waits for its client hello
            except ConnectionResetError:
                return 'refused'
            return 'refused' if not data else 'open'

    def stop(self):
        if self.proc and self.proc.poll() is None:
            with contextlib.suppress(Exception):
                self.cmd('quit')
            try:
                self.proc.wait(30)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()


# ------------------------------------------------------------- pixels -----

def region(image, rect):
    x, y, w, h = rect
    return image.crop((x, y, x + w, y + h))


def differs(a, b, rect, threshold=0.2):
    """Fraction of pixels in rect that differ between two screendumps."""
    ra, rb = region(a, rect).tobytes(), region(b, rect).tobytes()
    changed = sum(1 for i in range(0, len(ra), 3 * 7) if ra[i:i + 3] != rb[i:i + 3])
    return changed / max(1, len(ra) // (3 * 7)) >= threshold


def redact(image, rect, path):
    from PIL import ImageDraw
    copy = image.copy()
    x, y, w, h = rect
    ImageDraw.Draw(copy).rectangle((x, y, x + w, y + h), fill=(0, 0, 0))
    copy.save(path)


def decode_qr(photo, image, rect):
    """MC's mc-pairing-photo worker (ZXing): exactly one 107-byte pairing QR or None."""
    x, y, w, h = rect
    margin = 32
    crop = image.crop((max(0, x - margin), max(0, y - margin), x + w + margin, y + h + margin)).convert('L')
    plane = struct.pack('<II', *crop.size) + crop.tobytes()
    result = subprocess.run([str(photo)], input=plane, capture_output=True, timeout=10)
    return result.stdout.decode('ascii') if result.returncode == 0 and len(result.stdout) == 107 else None


def words_from_qr(text, wire):
    """Six words derived from the QR's code bytes with the pinned word list."""
    code = wire.parse_qr(text)
    value = int.from_bytes(code.password, 'big')
    words = WORDLIST.read_text(encoding='ascii').splitlines()
    return ' '.join(words[(value >> (11 * (5 - i))) & 0x7ff] for i in range(6)), code


# ----------------------------------------------------------------- MC -----

def load_mc(mc_root):
    tools = Path(mc_root) / 'tools/mission-control'
    sys.path[:0] = [str(tools), str(tools.parent)]
    import bridge_relay
    import bridge_v3
    import device_pairing
    import device_pairing_wire
    return device_pairing, device_pairing_wire, bridge_relay, bridge_v3


class PrivateMc:
    """Private MC: DevicePairing with a throwaway operator key, a private
    paired-routes.json, guest network 10.0.2.0/24 and a connector mapped onto
    the localhost forwards; paired Command through MC's own v3 client."""

    def __init__(self, args, work, ports):
        self.dp, self.wire, self.relay_mod, self.v3 = load_mc(args.mc_root)
        self.root = work / 'mc'
        self.root.mkdir(mode=0o700)
        self.seed = self.root / 'operator.seed'
        self.v3.create_operator_key(self.seed)
        self.key = self.v3.read_operator_key(self.seed)
        pake = self.root / 'mc-pairing-pake'
        shutil.copy2(args.pake, pake)
        pake.chmod(0o700)
        self.config = {'networks': ['10.0.2.0/24'], 'ports': [BRIDGE_PORT], 'keys': {'rtx': str(self.seed)},
                       'provider': str(pake), 'provider_sha256': sha256(pake.read_bytes())}
        self.ports = ports
        self.connections = []
        self.reload()

    def reload(self):
        # A fresh Relay + DevicePairing reloads the committed route, like an MC restart.
        self.relay = self.relay_mod.Relay({'agents': {}, 'machines': {'rtx': {'command': ['192.0.2.99', BRIDGE_PORT]}}})
        self.pairing = self.dp.DevicePairing(self.config, self.root, self.relay, self.connector)

    async def connector(self, host, port):
        self.connections.append((host, port))
        check(host == GUEST and port in self.ports, 'MC tried to reach an unmapped endpoint')
        return await asyncio.open_connection('127.0.0.1', self.ports[port])

    async def _pair(self, body):
        started = await self.pairing.start(('harness', 'qemu'), dict(body, machine='rtx'))
        return await self.pairing.finish(('harness', 'qemu'), started['attempt'], started['fingerprint'])

    def pair(self, body):
        return asyncio.run(self._pair(body))

    def forget(self):
        if hasattr(self.pairing, 'forget'):
            return bool(self.pairing.forget('rtx').get('forgotten'))
        path = self.root / 'paired-routes.json'
        if path.exists():
            data = json.loads(path.read_text())
            data.get('machines', {}).pop('rtx', None)
            path.write_text(json.dumps(data))
        self.reload()
        return True

    def command(self, boot, text='@41 bridge status\n'):
        """One suite-2 Command through MC's paired route and v3 client."""
        host, port = self.relay.target('rtx', 'rwx', 'command')
        check((host, port) == (GUEST, BRIDGE_PORT), f'unexpected paired route {host}:{port}')
        pin = bytes.fromhex(self.relay.paired_routes['rtx'])
        with socket.create_connection(('127.0.0.1', self.ports[port]), timeout=10) as sock:
            v3 = self.v3
            connection = v3.open_bridge_v3(sock, self.key, v3.COMMAND, 1, boot, os.urandom(16), device_pin=pin,
                                           deadline=time.monotonic() + 10)
            deadline = time.monotonic() + 15
            connection.send(v3.DATA, text.encode(), deadline)
            connection.send(v3.END, b'', deadline)
            reply = b''
            while True:
                kind, plain = connection.receive(deadline)
                if kind == v3.END:
                    return reply.decode(errors='replace')
                reply += plain

    def refused(self, boot):
        if 'rtx' not in self.relay.paired_routes:
            return 'no_paired_route'
        try:
            self.command(boot)
        except Failure:
            raise
        except Exception as error:  # noqa: BLE001 - any refusal
            return type(error).__name__
        return None


# -------------------------------------------------------------- steps -----

class Harness:
    def __init__(self, args):
        self.args = args
        self.results = {'mode': args.mode, 'steps': {}}
        self.private = Path(tempfile.mkdtemp(prefix='brook-pairing-qemu-'))
        self.private.chmod(0o700)
        self.out = args.out
        if self.out:
            self.out.mkdir(parents=True, exist_ok=True)
        self.ports = {BRIDGE_PORT: free_port(), PAIRING_PORT: free_port()}
        self.vm = None
        self.vector = json.loads(VECTOR.read_text())

    # evidence helpers ------------------------------------------------------
    def dump(self, name, secret_rect=None):
        path = self.private / f'{name}.png'
        image = self.vm.screendump(path)
        if self.out:
            if secret_rect:
                redact(image, secret_rect, self.out / f'{name}-redacted.png')
            else:
                image.save(self.out / f'{name}.png')
        return image

    def step(self, name, fn):
        started = time.time()
        try:
            detail = fn() or {}
            self.results['steps'][name] = {'ok': True, 'secs': round(time.time() - started, 1), **detail}
            print(f'PASS {name} {json.dumps(detail)}', flush=True)
        except Exception as error:  # noqa: BLE001 - MC errors are step failures too
            self.results['steps'][name] = {'ok': False, 'error': f'{type(error).__name__}: {error}'}
            print(f'FAIL {name}: {type(error).__name__}: {error}', flush=True)
            if not self.args.keep_going:
                raise

    # boot -----------------------------------------------------------------
    def boot(self, fresh=True):
        if fresh:
            overlay, disk = prepare_disk(self.args.base_disk, self.args.kernel, self.private, self.args.worker, self.args.set)
            self.results['disk'] = disk
            self.vm = Vm(overlay, self.private, self.ports)
            self.vm.start()
        since = 0
        m = self.vm.wait(DESKTOP_READY, since, timeout=self.args.boot_timeout)
        check(m, 'desktop never presented')
        panel = self.vm.wait(MARK_PANEL, since, timeout=60)
        check(panel, 'QEMU panel marker missing')
        check((panel.group(1) == '1') == (self.args.mode == 'stub'), 'kernel stub flag does not match --mode')
        time.sleep(self.args.settle)
        return {'boot_ms': int(re.search(r'\d+', m.group(0)).group(0))}

    def show(self, expect_stage, action, timeout=20):
        since = self.vm.mark()
        action()
        m = self.vm.wait(MARK_SHOWN, since, timeout)
        check(m and m.group(1) == expect_stage, f'{expect_stage} panel not shown')
        rect = tuple(int(m.group(i)) for i in range(3, 7))
        time.sleep(0.5)
        return int(m.group(2)), rect

    def close(self, epoch, action, reason=None, timeout=20):
        since = self.vm.mark()
        action()
        m = self.vm.wait(rf'RTX_PAIRING_SOFT_PANEL capture_reopened epoch={epoch}\b', since, timeout)
        check(m, f'capture did not reopen for epoch {epoch}')
        if reason:
            check(re.search(rf'withdrawn stage=\w+ reason={reason}', self.vm.log()[since:]), f'not withdrawn as {reason}')
        time.sleep(1.0)

    # common steps ---------------------------------------------------------
    def cold_off(self, after_flows=False):
        log = self.vm.log()
        if not after_flows:
            check(not MARK_WORKER.search(log), 'a pairing worker launched on a cold boot')
        pairing = self.vm.probe(PAIRING_PORT)
        check(pairing == 'refused', f'1238 is {pairing} on a cold boot')
        bridge = self.vm.probe(BRIDGE_PORT)
        if not after_flows:
            check('RTX_PAIRING_SOFT_PANEL shown' not in log, 'panel shown without a request')
        else:
            check(not re.search(r'capture_held', log), 'a panel left capture closed')
            shown = len(MARK_SHOWN.findall(log))
            check(shown == len(MARK_REOPEN.findall(log)), 'a shown panel never reopened capture')
        return {'pairing_1238': pairing, 'bridge_1234': bridge}

    def negative_chords(self):
        since = self.vm.mark()
        self.vm.chord(extra=('shift',))            # wrong modifiers
        self.vm.tap('ret')                         # Enter with nothing shown
        self.vm.tap('esc')
        check(self.vm.absent(r'RTX_PAIRING_SOFT_PANEL (request|shown)|RTX_PAIRING_QEMU_STUB request', since, 5),
              'a panel opened without the exact chord')
        return {'ctrl_alt_shift_f9': 'ignored', 'bare_enter_escape': 'ignored'}

    def consent_decline(self, base):
        epoch, rect = self.show('consent', self.vm.chord)
        consent = self.dump('A-consent')
        check(differs(base, consent, rect), 'consent panel not visible in the screendump')
        self.close(epoch, lambda: self.vm.tap('esc'), 'declined')
        after = self.vm.screendump(self.private / 'consent-after.png')
        check(differs(consent, after, rect), 'consent pixels remained after withdrawal')
        tail = self.vm.log()
        check(not re.search(r'shown stage=code', tail), 'a code stage appeared after Escape')
        check(not MARK_WORKER.search(tail), 'Escape on consent started a worker')
        return {'consent_rect': rect, 'epoch': epoch}

    def baseline(self):
        return self.vm.screendump(self.private / 'baseline.png')

    # stub mode ------------------------------------------------------------
    def stub_code(self, base):
        epoch_a, rect_a = self.show('consent', self.vm.chord)
        self.dump('A-consent')
        epoch_b, rect_b = self.show('code', lambda: self.vm.tap('ret'))
        check(re.search(rf'capture_reopened epoch={epoch_a}\b', self.vm.log()), 'consent fence not retired before code')
        check(epoch_b > epoch_a, 'code stage did not take a fresh capture epoch')
        image = self.dump('B-code', secret_rect=rect_b)
        text = decode_qr(self.args.photo, image, rect_b)
        check(text is not None, 'QR not decodable from the code screendump')
        check(text == self.vector['qr'], 'decoded QR differs from the public stub vector')
        self.close(epoch_b, lambda: self.vm.tap('esc'), 'cancelled')
        after = self.dump('C-after-code')
        check(decode_qr(self.args.photo, after, rect_b) is None, 'QR still decodable after withdrawal')
        check(differs(image, after, rect_b), 'code pixels remained after withdrawal')
        return {'consent_epoch': epoch_a, 'code_epoch': epoch_b, 'code_rect': rect_b, 'qr': 'decoded=vector'}

    def stub_enter_does_not_skip(self):
        # Enter on the code stage never confirms anything; a held Enter from
        # consent cannot leak into the next stage.
        epoch_a, _ = self.show('consent', self.vm.chord)
        epoch_b, _ = self.show('code', lambda: self.vm.tap('ret'))
        since = self.vm.mark()
        self.vm.tap('ret')
        check(self.vm.absent(r'local_action stage=code action=confirm|withdrawn', since, 3), 'Enter acted on the code stage')
        self.close(epoch_b, lambda: self.vm.tap('esc'), 'cancelled')
        return {'epochs': [epoch_a, epoch_b]}

    def stub_expiry(self):
        epoch_a, _ = self.show('consent', self.vm.chord)
        epoch_b, _ = self.show('code', lambda: self.vm.tap('ret'))
        m = self.vm.wait(rf'capture_reopened epoch={epoch_b}\b', self.vm.mark(), timeout=150)
        check(m and re.search(r'withdrawn stage=code reason=expired', self.vm.log()), 'code did not expire')
        return {'lifetime_s': 120}

    # full mode ------------------------------------------------------------
    def full(self):
        mc = PrivateMc(self.args, self.private, self.ports)
        R = r'RTX_PAIRING_SOFT_RUNTIME '

        def boot_id():
            ids = re.findall(r'BRIDGE_V3_LOCAL build=\S+ boot_id=([0-9a-f]{32})', self.vm.log())
            check(ids, 'no boot ID on COM1')
            return bytes.fromhex(ids[-1])

        def wait_idle(since, timeout=60):
            m = self.vm.wait(R + r'idle policy=(\d)', since, timeout)
            check(m, 'runtime did not return to idle')
            return int(m.group(1))

        def command_ok(boot):
            reply = mc.command(boot)
            check('BRIDGE_BEGIN 41' in reply, 'no suite-2 Command reply')
            return reply[:60]

        def code_stage():
            """chord -> consent -> Enter -> code; returns (epoch, rect, image)."""
            since = self.vm.mark()
            self.show('consent', self.vm.chord)
            epoch, rect = self.show('code', lambda: self.vm.tap('ret'), timeout=40)
            check(re.search(R + r'worker_start result=0', self.vm.log()[since:]), 'worker did not start')
            image = self.vm.screendump(self.private / f'code-{epoch}.png')
            return epoch, rect, image

        def qr_pair():
            since = self.vm.mark()
            epoch, rect, image = code_stage()
            if self.out:
                redact(image, rect, self.out / 'B-qr-code-redacted.png')
            text = decode_qr(self.args.photo, image, rect)
            check(text, 'QR not decodable from the code panel')
            result = mc.pair({'qr': text})
            check(result.get('paired'), 'MC did not pair by QR')
            check((GUEST, PAIRING_PORT) in mc.connections, 'MC did not use the device pairing port')
            check(self.vm.wait(rf'capture_reopened epoch={epoch}\b', since, 30), 'code panel did not retire')
            check(wait_idle(since) == 1, 'paired policy not active after enrollment')
            self.dump('C-after-qr')
            check(bytes.fromhex(result['boot_id']) == boot_id(), 'MC boot differs from the device boot')
            return {'paired': True, 'fingerprint_prefix': result['device_fingerprint'][:8]}

        def command():
            reply = command_ok(boot_id())
            check(self.vm.probe(PAIRING_PORT) == 'refused', '1238 still open after enrollment')
            return {'reply_head': reply}

        def disable():
            since = self.vm.mark()
            epoch, _ = self.show('disable', self.vm.chord)
            self.dump('D-disable')
            self.close(epoch, lambda: self.vm.tap('ret'))
            check(self.vm.wait(R + r'disabled policy=0', since, 60), 'disable did not complete')
            check(wait_idle(since) == 0, 'policy still active after disable')
            check(mc.refused(boot_id()), 'paired Command accepted after disable')
            check(self.vm.probe(PAIRING_PORT) == 'refused', '1238 open after disable')
            check(mc.forget(), 'MC did not forget the route')
            return {'command': 'refused', 'mc_route': 'forgotten'}

        def typed_pair():
            since = self.vm.mark()
            epoch, rect, image = code_stage()
            text = decode_qr(self.args.photo, image, rect)
            check(text, 'QR not decodable for the typed path')
            words, code = words_from_qr(text, mc.wire)
            address = f'{code.endpoint.host}:{code.endpoint.port}'
            check(address == f'{GUEST}:{BRIDGE_PORT}', 'QR endpoint is not the guest bridge')
            result = mc.pair({'address': address, 'words': words})
            check(result.get('paired'), 'MC did not pair by words')
            check(wait_idle(since) == 1, 'paired policy not active after typed enrollment')
            reply = command_ok(boot_id())
            return {'paired': True, 'reply_head': reply,
                    'note': 'words derived from the QR bytes with the pinned list; on-screen words are a visual check'}

        state = {}

        def reboot():
            old = boot_id()
            since = self.vm.mark()
            self.vm.cmd('system_reset')
            check(self.vm.wait(r'BRIDGE_V3_LOCAL build=\S+ boot_id=', since, 240), 'guest did not reboot')
            check(self.vm.wait(DESKTOP_READY, since, self.args.boot_timeout), 'desktop not back after reboot')
            time.sleep(self.args.settle)
            new = boot_id()
            check(new != old, 'boot ID did not change')
            check(self.vm.probe(PAIRING_PORT) == 'refused', '1238 open after reboot')
            mc.reload()  # MC restart: reloads the committed route
            check(mc.refused(new), 'dormant record accepted Command before a local restore')
            check(mc.refused(old), 'stale boot accepted')
            pake = sum(1 for c in mc.connections if c[1] == PAIRING_PORT)
            since = self.vm.mark()
            self.show('consent', self.vm.chord)
            epoch, rect = self.show('restore', lambda: self.vm.tap('ret'), timeout=40)
            self.dump('E-restore')
            self.close(epoch, lambda: self.vm.tap('ret'))
            check(self.vm.wait(R + r'restored policy=1', since, 60), 'restore did not publish the policy')
            check(wait_idle(since) == 1, 'runtime not idle after restore')
            reply = command_ok(new)
            check(sum(1 for c in mc.connections if c[1] == PAIRING_PORT) == pake, 'restore ran a new PAKE')
            refusal = mc.refused(old)
            check(refusal, 'old boot accepted after restore')
            state['boot'] = new
            return {'dormant': 'Command refused', 'restore': 'local confirm, no PAKE', 'reply_head': reply,
                    'old_boot': refusal}

        def repair_after_disable():
            since = self.vm.mark()
            self.show('consent', self.vm.chord)
            self.vm.tap('ret')
            m = self.vm.wait(r'RTX_PAIRING_SOFT_PANEL shown stage=(code) capture=closed epoch=(\d+)', since, 40)
            status = re.findall(R + r'worker_status state=(\d+) error=(\d+)', self.vm.log()[since:])
            if m:
                self.close(int(m.group(2)), lambda: self.vm.tap('esc'))
            wait_idle(since)
            check(m and m.group(1) == 'code',
                  f'no code after an on-device disable (worker status {status[-1] if status else "none"}): WP3 finding')
            return {}

        def fresh_vm(tag):
            def go():
                self.vm.stop()
                if self.out and self.vm.serial.exists():
                    shutil.copyfile(self.vm.serial, self.out / f'com1-{tag}.log')
                for name in ('com1.log', 'qmp.sock', 'overlay.qcow2'):
                    with contextlib.suppress(FileNotFoundError):
                        (self.private / name).unlink()
                return self.boot(fresh=True)
            return go

        def wrong_code():
            since = self.vm.mark()
            epoch, rect, image = code_stage()
            text = decode_qr(self.args.photo, image, rect)
            check(text, 'QR not decodable')
            words, _ = words_from_qr(text, mc.wire)
            wrong = ' '.join(words.split()[1:] + words.split()[:1])
            try:
                mc.pair({'address': f'{GUEST}:{BRIDGE_PORT}', 'words': wrong})
                check(False, 'MC paired with a wrong code')
            except mc.wire.PairingError:
                pass
            try:
                mc.pair({'qr': text})
                consumed = False
            except mc.wire.PairingError:
                consumed = True
            check(consumed, 'the code survived a failed attempt')
            if self.vm.wait(rf'capture_reopened epoch={epoch}\b', since, 3) is None:
                self.close(epoch, lambda: self.vm.tap('esc'))
            check(wait_idle(since) == 0, 'policy active after a failed pairing')
            check(mc.refused(boot_id()), 'Command accepted after a failed pairing')
            return {'wrong_words': 'refused', 'code': 'consumed'}

        def esc_on_disable():
            since = self.vm.mark()
            epoch, _ = self.show('disable', self.vm.chord)  # paired: the chord offers disable
            self.close(epoch, lambda: self.vm.tap('esc'), 'declined')
            check(not re.search(R + 'worker_start', self.vm.log()[since:]), 'Esc on disable started a worker')
            check(wait_idle(since) == 1, 'Esc on disable changed the policy')
            command_ok(boot_id())
            return {'policy': 'kept', 'worker': 'none'}

        def off_after_disable_reboot():
            disable()
            since = self.vm.mark()
            self.vm.cmd('system_reset')
            check(self.vm.wait(DESKTOP_READY, since, self.args.boot_timeout), 'desktop not back')
            time.sleep(self.args.settle)
            check(self.vm.probe(PAIRING_PORT) == 'refused', '1238 open after disable + reboot')
            check(mc.refused(boot_id()), 'Command accepted after disable + reboot')
            since = self.vm.mark()
            self.show('consent', self.vm.chord)
            self.vm.tap('ret')
            self.vm.wait(R + r'(worker_status state=\d+ error=\d+ generation=\d+ step=starting|end outcome)', since, 30)
            time.sleep(3)
            check(not re.search(r'shown stage=restore', self.vm.log()[since:]), 'a tombstone offered a restore')
            m = self.vm.wait(r'RTX_PAIRING_SOFT_PANEL shown stage=(code) capture=closed epoch=(\d+)', since, 25)
            if m and m.group(1) == 'code':
                self.close(int(m.group(2)), lambda: self.vm.tap('esc'))
            wait_idle(since, 60)
            check(mc.refused(boot_id()), 'Command accepted after the post-reboot chord')
            return {'command': 'refused', 'restore_offered': False,
                    'fresh_code': bool(m and m.group(1) == 'code')}

        # Disk 1: QR pair, Command, reboot (dormant, local restore), Esc, disable, re-pair.
        self.step('qr_pair', qr_pair)
        self.step('command', command)
        self.step('reboot_dormant_restore', reboot)
        self.step('esc_on_disable', esc_on_disable)
        self.step('disable', disable)
        self.step('repair_after_disable', repair_after_disable)
        # Disk 2: typed pair as the boot's first worker, then disable + reboot stays off.
        self.step('fresh_disk_2', fresh_vm('disk1'))
        self.step('typed_pair', typed_pair)
        self.step('off_after_disable_reboot', off_after_disable_reboot)
        # Disk 3: a wrong code is refused and consumes the code.
        self.step('fresh_disk_3', fresh_vm('disk2'))
        self.step('wrong_code', wrong_code)
        self.step('cold_off_after', lambda: self.cold_off(after_flows=True))
        self.results['steps']['renderer_loss'] = {'ok': None, 'note': 'no NV renderer on the software path; host and hardware only (plan section 3)'}

    # driver ---------------------------------------------------------------
    def run(self):
        if self.args.mode == 'full':
            check(self.args.worker and self.args.worker.is_file(), 'full mode needs --worker BRKPAIR.ELF')
        build_lock = open(BUILD_LOCK, 'a')
        lock = open(QEMU_LOCK, 'a')
        print(f'waiting for {BUILD_LOCK} and {QEMU_LOCK}', flush=True)
        fcntl.flock(build_lock, fcntl.LOCK_EX)
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            self.step('boot', self.boot)
            self.step('cold_off', self.cold_off)
            self.step('negative_chords', self.negative_chords)
            base = self.baseline()
            self.step('consent_decline', lambda: self.consent_decline(base))
            if self.args.mode == 'stub':
                self.step('stub_code', lambda: self.stub_code(base))
                self.step('stub_enter_does_not_skip', self.stub_enter_does_not_skip)
                if self.args.expiry:
                    self.step('stub_expiry', self.stub_expiry)
                self.step('cold_off_after', lambda: self.cold_off(after_flows=True))
            else:
                self.full()
        finally:
            if self.vm:
                self.vm.stop()
                self.results['com1_sha256'] = sha256(self.vm.serial.read_bytes()) if self.vm.serial.exists() else None
                if self.out and self.vm.serial.exists():
                    shutil.copyfile(self.vm.serial, self.out / 'com1.log')
            fcntl.flock(lock, fcntl.LOCK_UN)
            lock.close()
            fcntl.flock(build_lock, fcntl.LOCK_UN)
            build_lock.close()
            self.results['ok'] = all(s.get('ok') is not False for s in self.results['steps'].values())
            if self.out:
                (self.out / 'result.json').write_text(json.dumps(self.results, indent=2) + '\n')
            if self.args.keep_tmp:
                print(f'private evidence kept in {self.private} (delete it after review)', flush=True)
            else:
                shutil.rmtree(self.private, ignore_errors=True)
        return self.results


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--kernel', type=Path, required=True, help='BROOK.elf built with BROOK_RTX_PAIRING_QEMU_PANEL')
    ap.add_argument('--mode', choices=('stub', 'full'), default='stub')
    ap.add_argument('--base-disk', type=Path, default=DEFAULT_DISK)
    ap.add_argument('--out', type=Path, help='non-secret evidence directory (COM1, redacted screendumps, result.json)')
    ap.add_argument('--mc-root', type=Path, default=DEFAULT_MC)
    ap.add_argument('--photo', type=Path, default=MC_HELPERS / 'mc-pairing-photo')
    ap.add_argument('--pake', type=Path, default=MC_HELPERS / 'mc-pairing-pake')
    ap.add_argument('--set', type=Path, help='boot set dir for the ESP (default: the base disk ESP)')
    ap.add_argument('--worker', type=Path, help='BRKPAIR.ELF matching the kernel pin (full mode)')
    ap.add_argument('--boot-timeout', type=int, default=300)
    ap.add_argument('--settle', type=float, default=20.0, help='seconds to let the desktop settle after boot')
    ap.add_argument('--expiry', action='store_true', help='stub: also wait out the 120 s stub code lifetime')
    ap.add_argument('--keep-going', action='store_true')
    ap.add_argument('--keep-tmp', action='store_true', help='keep the private directory (holds code-stage images)')
    args = ap.parse_args()
    for path in (args.kernel, args.base_disk, args.photo):
        check(path.is_file(), f'missing {path}')
    results = Harness(args).run()
    print(json.dumps({'ok': results['ok'], 'steps': {k: v.get('ok') for k, v in results['steps'].items()}}))
    return 0 if results['ok'] else 1


if __name__ == '__main__':
    sys.exit(main())
