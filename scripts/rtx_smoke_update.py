#!/usr/bin/env python3
"""Remote RTX boot-set and signed desktop profile updates over the v3 bridge.

  signer-public --key KEY                 print the Ed25519 public key (hex) for
                                          build_rtx_smoke_files.py --update-signer
  status  --session S                     loader set/trial, gate state, PREV payload
  list    --session S                     list retained sets, pins and FAT free space
  promote SLOT --session S [--output DIR] [--restart]
  pin     SLOT --session S [--output DIR]   retain a confirmed set
  unpin   --session S [--output DIR]
  push    --session S --files DIR --key KEY --output NEW_DIR [--restart [--confirm]]
  stage-loader --session S --files DIR --key KEY --output NEW_DIR
  promote-loader --session S --candidate SHA --key KEY --output NEW_DIR
  confirm --session S                     mark the running root set good (drop TRIAL.RUN)
  profile-bootstrap --session S --output DIR
  profile --session S --profile-plan DIR --public-key FILE --output DIR
  profile --session S --rollback-profile RECEIPT --output DIR

KEY is the host-only hardware update key (shared/dell/hardware-update-key). The
signing seed is SHA-256("brook-rtx-stick-update-signing-v1\\0" || KEY); only the
public half is in the stick's initrd. The key never leaves this process.

push signs a binary manifest of the file set (manifest.json sha256 per file),
launches /boot/HWRTXUP.ELF as a boot-pinned guest job, streams the set over a v3
operator-authenticated connection (port 1235), and records receipt.json in the
new --output directory after every step. The guest verifies the signature and
every digest in RAM, then its kernel gate allows writes to the boot stick's
own partition only. --restart sends hw_power restart (ACPI reset), waits for a
new boot id on the same endpoint, attaches a new session and checks the new
payload ID and the loader's trial state. --confirm then removes TRIAL.RUN so
the new set stays selected; without it, the next reset selects the newest
confirmed set. promote selects a confirmed set without copying payloads.
See docs/rtx-loader-update.md for staging and choosing a separate EFI image.
Mutations are never retried: inspect receipt.json and the guest job IDs first.
"""
import argparse, hashlib, json, os, re, socket, struct, sys, time, uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'tools'), str(ROOT / 'tools/vm_bridge')]

DOMAIN = b'BROOK-RTX-STICK-MANIFEST-V1\0'
LOADER_DOMAIN = b'BROOK-RTX-LOADER-MANIFEST-V1\0'
LOADER_PROMOTE_DOMAIN = b'BROOK-RTX-LOADER-PROMOTE-V2\0'
SEED_LABEL = b'brook-rtx-stick-update-signing-v1\0'
NAMES = ('EFI/BOOT/BOOTX64.EFI', 'KERNEL/BROOK.ELF', 'INITRD.IMG', 'BROOK.CFG', 'README.TXT', 'manifest.json', 'SET.BIN')
UPDATE, STICK = 2, 3
SLOTS = ('root', 'PREV', 'PREV2')
PAYLOAD_PATTERN = r'[A-Za-z0-9._-]{1,47}'


def slot_name(value):
    for slot in SLOTS:
        if slot.casefold() == value.casefold():
            return slot
    raise argparse.ArgumentTypeError('slot must be root, PREV or PREV2')


def slot_record(text, marker):
    records = [line[len(marker) + 1:] for line in text.splitlines()
               if line.startswith(marker + ' ')]
    if len(records) != 1:
        raise ValueError(f'expected one {marker} record; inspect the guest job')
    return records[0]


def parse_slot_list(text):
    inventory = json.loads(slot_record(text, 'HWRTXUP_SLOTS'))
    if (not isinstance(inventory, dict) or inventory.get('running') not in SLOTS
            or any(type(inventory.get(field)) is not int or inventory[field] < 0
                   for field in ('generation', 'free_bytes'))):
        raise ValueError('invalid boot slot inventory')
    rows = inventory.get('slots')
    if not isinstance(rows, list) or len(rows) != len(SLOTS):
        raise ValueError('invalid boot slot rows')
    seen, ranks, pins = set(), set(), 0
    for row in rows:
        if not isinstance(row, dict) or row.get('slot') not in SLOTS or row['slot'] in seen:
            raise ValueError('invalid or duplicate boot slot')
        seen.add(row['slot'])
        payload, rank = row.get('payload_id'), row.get('rank')
        if (payload is not None and
                (not isinstance(payload, str) or not re.fullmatch(PAYLOAD_PATTERN, payload))):
            raise ValueError('invalid boot slot payload ID')
        if (type(row.get('confirmed')) is not bool or type(row.get('pinned')) is not bool
                or type(rank) is not int or rank < 0 or rank > len(SLOTS)
                or row['confirmed'] != bool(rank) or (rank and rank in ranks)
                or (rank and payload is None)):
            raise ValueError('invalid boot slot policy state')
        if rank:
            ranks.add(rank)
        pins += row['pinned']
    if pins > 1:
        raise ValueError('multiple boot slots marked pinned')
    return inventory


def parse_promotion(text, slot):
    record = slot_record(text, 'HWRTXUP_PROMOTED')
    match = re.fullmatch(
        rf'slot=(?P<slot>root|PREV|PREV2) restart_required=(?P<restart_required>[01]) '
        rf'payload=(?P<payload>{PAYLOAD_PATTERN}) kernel_sha256=(?P<kernel_sha256>[a-f0-9]{{64}}) '
        r'initrd_sha256=(?P<initrd_sha256>[a-f0-9]{64})', record)
    if not match or match['slot'] != slot:
        raise ValueError('invalid promotion result or unexpected slot; inspect the guest job')
    result = match.groupdict()
    result['restart_required'] = result['restart_required'] == '1'
    return result


def signing_key(key_file):
    from nacl.signing import SigningKey
    data = Path(key_file).read_bytes()
    if len(data) < 16:
        raise ValueError('update key file is too short')
    return SigningKey(hashlib.sha256(SEED_LABEL + data).digest())


def load_set(files):
    """File bytes in NAMES order, checked against manifest.json; payload ID."""
    files = Path(files)
    manifest_raw = (files / 'manifest.json').read_bytes()
    manifest = json.loads(manifest_raw)
    if manifest.get('format') != 'brook-rtx-smoke-v3' or manifest.get('fat_label') != 'BROOK_RTX':
        raise ValueError('not a brook-rtx-smoke-v3 BROOK_RTX file set')
    blobs = []
    for name in NAMES:
        data = (files / name).read_bytes()
        if name != 'manifest.json':
            row = manifest['files'][name]
            if len(data) != row['bytes'] or hashlib.sha256(data).hexdigest() != row['sha256']:
                raise ValueError(f'{name} differs from manifest.json')
        blobs.append(data)
    return blobs, manifest


def binary_manifest(blobs, payload_id, commit):
    def text(value, size):
        raw = value.encode()
        if not raw or len(raw) >= size or any(c < 0x21 or c > 0x7e for c in raw):
            raise ValueError(f'bad manifest text {value!r}')
        return raw.ljust(size, b'\0')
    out = b'BRKRTXM1' + struct.pack('<II', 1, len(NAMES)) + text(payload_id, 48) + text('BROOK_RTX', 16)
    out += text(commit or '-', 48)
    for name, data in zip(NAMES, blobs):
        out += text(name, 40) + struct.pack('<Q', len(data)) + hashlib.sha256(data).digest()
    assert len(out) == 128 + 80 * len(NAMES)
    return out


def sign(key, manifest):
    return key.sign(DOMAIN + manifest).signature


STORE_DOMAIN = b'BROOK-RTX-STORE-MANIFEST-V1\0'


def store_manifest(first_lba, sectors, size, digest_hex, store_id):
    """BRKSTOR1 store-slot manifest (tools/hardware_rtx_update.c receive_store)."""
    ident = store_id.encode()
    if not 0 < len(ident) <= 48 or size % 4096 or size > sectors * 512 or first_lba < 2048:
        raise ValueError('bad store manifest fields')
    return b'BRKSTOR1' + struct.pack('<QQQ', first_lba, sectors, size) + bytes.fromhex(digest_hex) + ident.ljust(48, b'\0')


def line(stream):
    raw = bytearray()
    while len(raw) < 1024:
        value = stream.recv(1)
        if not value:
            raise ConnectionError('receiver disconnected; inspect the guest job before anything else')
        if value == b'\n':
            return json.loads(raw)
        raw += value
    raise ValueError('oversize receiver line')


def install_timeout(blobs):
    """Seconds to wait for the final 'updated' line after ACTIVATE.

    On the real stick (xHCI bulk writes, PREV/ rebuild, read-back and a fresh
    read-only verify) a ~10 MB set took longer than the old fixed 180 s. Bound
    it by size at a pessimistic 50 KB/s for the ~3x bytes the guest writes and
    reads back, never below 300 s; the guest's own deadline is the upper limit.
    """
    total = sum(len(b) for b in blobs)
    return max(300, min(1800, 60 + (3 * total) // 50_000))


def stream_set(host, port, operator, boot, tx, manifest, signature, blobs, *, tamper=None, replies=None,
               final_timeout=300, loader=False, broker=None):
    """One upload; tamper is for negative tests only ('signature' or 'file').

    replies is filled in place so a caller keeps the lines received before a
    timeout or disconnect."""
    from binary_bridge import binary_stream, finish_request, require_response_end
    from relay_client import receiver_connection
    replies = [] if replies is None else replies
    with receiver_connection(host, port, operator, boot, "update", **(broker or {})) as connection:
        connection.settimeout(180)
        stream, _ = binary_stream(connection, operator, UPDATE, STICK, boot, tx)
        stream.sendall((b'BRRTXLD1' if loader else b'BRRTXUP1') + boot.encode() + tx.encode())
        replies.append(line(stream))
        if replies[-1].get('state') != 'ready':
            return replies
        if tamper == 'signature':
            signature = bytes([signature[0] ^ 1]) + signature[1:]
        stream.sendall(struct.pack('<I', len(manifest)) + manifest + signature)
        replies.append(line(stream))
        if replies[-1].get('state') != 'manifest_ok':
            return replies
        for index, data in enumerate(blobs):
            if tamper == 'file' and index == (0 if loader else 1):
                data = data[:-1] + bytes([data[-1] ^ 0xff])
            stream.sendall(data)
        replies.append(line(stream))
        if replies[-1].get('state') != 'staged':
            return replies
        stream.sendall(b'STAGEEFI' if loader else b'ACTIVATE')
        finish_request(stream)
        stream.settimeout(final_timeout)
        replies.append(line(stream))
        require_response_end(stream)
    return replies


def loader_promotion_record(key, esp, boot, transaction, candidate):
    """V2: names only the candidate; the 32-byte previous field is zero (the
    guest kernel backs up whatever the default is and reports its hash)."""
    for value, size in ((esp, 32), (boot, 32), (transaction, 32), (candidate, 64)):
        if not re.fullmatch(f'[0-9a-f]{{{size}}}', value) or not any(c != '0' for c in value):
            raise ValueError('invalid loader promotion identity or digest')
    body = bytes.fromhex(esp) + boot.encode('ascii') + transaction.encode('ascii')
    body += bytes(32) + bytes.fromhex(candidate)
    return body + key.sign(LOADER_PROMOTE_DOMAIN + body).signature


class JobWaitExpired(TimeoutError):
    def __init__(self, operation, observation):
        super().__init__(f'inspect guest job {operation}')
        self.observation = observation


class Run:
    def __init__(self, bridge, output):
        self.bridge, self.output, self.receipt = bridge, Path(output) if output else None, {}

    def save(self, **changes):
        self.receipt.update(changes)
        if not self.output:
            return
        temporary = self.output / 'receipt.new'
        with temporary.open('w') as stream:
            os.chmod(temporary, 0o600)
            json.dump(self.receipt, stream, indent=2); stream.write('\n'); stream.flush(); os.fsync(stream.fileno())
        temporary.replace(self.output / 'receipt.json')
        directory = os.open(self.output, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)

    def job(self, session, argv, predicate=lambda r: r.get('state') == 'completed', timeout=120, name='job', uid=0, ident=None):
        ident = ident or uuid.uuid4().hex
        if name:
            self.save(**{name + '_id': ident})
        end = time.monotonic() + timeout
        result = self.bridge.guest_run(session, ident, argv, cwd='/tmp', uid=uid, wait_s=0)
        while True:
            remaining = end - time.monotonic()
            if remaining <= 0:
                break
            result = self.bridge.job(session, ident, wait_s=min(2, remaining))
            if predicate(result):
                return ident, result
            if result.get('state') in ('completed', 'failed', 'rejected', 'lost'):
                return ident, result
            time.sleep(min(0.1, max(0, end - time.monotonic())))
        raise JobWaitExpired(ident, result)

    def status(self, session):
        _, result = self.job(session, ['/boot/HWRTXUP.ELF', '--status'], name='status_job')
        text = result.get('stdout', {}).get('text', '')
        fields = dict(re.findall(r'(\w+)=(\S+)', text.split('HWRTXUP_STATUS', 1)[-1]))
        root = re.search(r'HWRTXUP_ROOT_PAYLOAD (\S+)', text)
        fields['root_payload'] = root[1] if root else None
        fields['exit'] = result.get('exit', {}).get('code')
        return fields

    def payload_id(self, session):
        _, result = self.job(session, ['/boot/HWSTATUS.ELF'], name='hwstatus_job')
        match = re.search(r'HARDWARE_PAYLOAD_ID (\S+)', result.get('stdout', {}).get('text', ''))
        return match[1] if match else None

    def confirm(self, session):
        _, result = self.job(session, ['/boot/HWRTXUP.ELF', '--confirm'], name='confirm_job')
        return result.get('exit', {}).get('code'), result.get('stdout', {}).get('text', '').strip()

    def slot_session(self, session, mutate=False):
        data = self.bridge.load_session(session)
        if data.get('auth_mode') != 'v3':
            raise RuntimeError('boot slot management requires a v3 session')
        if mutate:
            doctor = self.bridge.doctor(session)
            if (doctor.get('probe_stage') != 'verified' or not doctor.get('reachable')
                    or not doctor.get('identity_matches')):
                raise RuntimeError('session is not reachable on its pinned boot')
        return data

    def slot_job(self, session, data, action, slot=None):
        argv = ['/boot/HWRTXUP.ELF', '--' + action]
        if slot is not None:
            argv.append(slot)
        ident, result = self.job(session, argv, name=None if action == 'list' else action + '_job')
        if action != 'list':
            self.save(slot_job=result)
        stdout = result.get('stdout') or {}
        stderr = result.get('stderr') or {}
        if (result.get('state') != 'completed' or (result.get('exit') or {}).get('code') != 0
                or result.get('operation_id') != ident or result.get('session') != session
                or result.get('guest_boot_id') != data['guest_boot_id']
                or not stdout.get('eof') or stdout.get('gaps') or stdout.get('read_error')):
            detail = (stderr.get('text') or stdout.get('text') or '').strip()
            raise RuntimeError(f'{action} failed or returned an incomplete result; inspect guest job {ident}: {detail}')
        return stdout.get('text', '')

    def list_slots(self, session):
        data = self.slot_session(session)
        return parse_slot_list(self.slot_job(session, data, 'list'))

    def start_slot_mutation(self, session, action, slot=None):
        data = self.slot_session(session, mutate=True)
        if self.output:
            self.output.mkdir(parents=True, exist_ok=False, mode=0o700)
        self.save(state='prepared', session=session, guest_boot_id=data['guest_boot_id'],
                  action=action, slot=slot)
        return data

    def pin(self, session, slot):
        slot = slot_name(slot)
        data = self.start_slot_mutation(session, 'pin', slot)
        record = slot_record(self.slot_job(session, data, 'pin', slot), 'HWRTXUP_PINNED')
        match = re.fullmatch(rf'slot={slot} payload=({PAYLOAD_PATTERN})', record)
        if not match:
            raise ValueError('invalid pin result; inspect the guest job')
        self.save(state='pinned', payload_id=match[1])
        return self.receipt

    def unpin(self, session):
        data = self.start_slot_mutation(session, 'unpin')
        text = self.slot_job(session, data, 'unpin')
        if text.splitlines().count('HWRTXUP_UNPINNED') != 1:
            raise ValueError('invalid unpin result; inspect the guest job')
        self.save(state='unpinned')
        return self.receipt

    def promote(self, session, slot, restart=False, boot_timeout=180):
        slot = slot_name(slot)
        if restart and boot_timeout <= 0:
            raise ValueError('boot timeout must be positive')
        data = self.start_slot_mutation(session, 'promote', slot)
        target = parse_promotion(self.slot_job(session, data, 'promote', slot), slot)
        if not target['restart_required']:
            self.save(state='already_running', target=target)
            return self.receipt
        self.save(state='promoted', target=target)
        if restart:
            fresh = self.restart(session, data, data['operator_key_file'], data['guest_boot_id'],
                                 boot_timeout, reason='boot_update')
            new = fresh['session']
            observed = self.payload_id(new)
            stick = self.status(new)
            matches = (observed == target['payload']
                       and fresh['guest'].get('initrd_sha256') == target['initrd_sha256'])
            state = 'new_boot_unexpected'
            if matches:
                if stick.get('set') == slot and stick.get('trial') == 'none':
                    state = 'new_boot_verified'
                elif stick.get('set') in (None, 'legacy') and stick.get('trial') in (None, 'none'):
                    state = 'new_boot_legacy'
            self.save(state=state,
                      new_session=new, new_payload_id=observed, new_status=stick)
        return self.receipt

    def restart(self, session, data, operator_file, boot, timeout, reason=None):
        from hardware_update_workflow import RestartRejected, wait_restart
        state = self.bridge.command(session, 'bridge hardware caps').get('usb_system', {})
        if state.get('profile_transfer_ready'):
            script = ('if [[ -f /boot/USBSTAGE.RC ]]; then '
                      'exec /boot/bin/bash /boot/USBSTAGE.RC status; '
                      'else test ! -e /nix/var/.brook-profile-lock; fi')
            _, job = self.job(session, ['/boot/bin/bash', '-c', script], name='profile_status', uid=1000)
            output = job.get('stdout', {}).get('text', '').strip()
            if job.get('exit', {}).get('code') != 0 or (output and json.loads(output)['active']):
                raise RuntimeError('Profile job lock is active or unavailable; restart refused')
        power_id = uuid.uuid4().hex
        self.save(state='restart_dispatched', power_request_id=power_id)
        status = self.bridge.power(session, power_id, 'restart', **({'reason':reason} if reason else {}))
        try:
            automatic=wait_restart(self.bridge,session,power_id,status,
                                   observe=lambda power: self.save(power=power))
        except RestartRejected:
            self.save(state='restart_rejected')
            raise
        if not automatic:
            try:
                self.save(power_commit=self.bridge.power(session,power_id,'commit'))
            except (OSError,TimeoutError,ConnectionError,RuntimeError):
                self.save(commit_reply_missing=True)
        self.save(state='awaiting_new_boot')
        route = {key: value for key, value in
                 (("machine", data.get("machine")), ("session", data.get("session_name"))) if value}
        named = {key: value for key, value in
                 (("machine", data.get("machine")), ("name", data.get("session_name")), ("agent", data.get("agent"))) if value}
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            try:
                _, caps = self.bridge.probe_v3(data['host'], data['port'], operator_file, timeout=4, **route)
            except (OSError, ValueError, RuntimeError):
                time.sleep(1)
                continue
            if caps.get('boot_id') and caps['boot_id'] != boot:
                fresh = self.bridge.attach(data['host'], data['port'], auth_mode='v3', operator_key_file=operator_file, **named)
                if fresh['guest_boot_id'] != caps['boot_id']:
                    raise RuntimeError('Boot changed between verification and attachment')
                self.save(state='new_boot_attached', new_session=fresh['session'], new_guest_boot_id=fresh['guest_boot_id'],
                          new_build_id=fresh['guest'].get('build_id'), new_initrd_sha256=fresh['guest'].get('initrd_sha256'))
                return fresh
            time.sleep(1)
        raise TimeoutError('no new boot observed; inspect power request ' + power_id)

    def profile_target(self, session):
        guest = self.bridge.load_session(session)
        if guest.get('auth_mode') != 'v3':
            raise RuntimeError('Profile updates require a v3 session')
        state = self.bridge.command(session, 'bridge hardware caps').get('usb_system', {})
        if (not state.get('mounted') or not state.get('window_open') or state.get('uncertain')
                or not state.get('profile_transfer_ready')):
            raise RuntimeError('Profile updates require a writable BROOK_SYSTEM with its transfer bind active')
        return state

    def profile_bootstrap(self, session):
        self.profile_target(session)
        self.output.mkdir(parents=True, exist_ok=False, mode=0o700)
        _, job = self.job(session, ['/boot/bin/bash', '/boot/USBSTAGE.RC', 'initialize'],
                          timeout=180, name='profile_bootstrap')
        self.save(profile_job=job)
        if job.get('exit', {}).get('code') != 0:
            raise RuntimeError(f'Profile bootstrap failed: {job}')
        self.save(state='profile_initialized')
        return self.receipt

    def profile(self, args):
        from dell_deploy import stage_profile
        self.profile_target(args.session)
        args.profile_plan_public_key = args.public_key
        args.push_profile_cache = bool(args.profile_plan)
        if args.rollback_profile:
            previous = json.loads(args.rollback_profile.read_text())
            if previous.get('destination') != 'usb-system':
                raise ValueError('Expected a USB system profile receipt')
        journal = stage_profile(args, bridge=self.bridge, bulk_port=args.bulk_port, usb_system=True)
        return journal.receipt

    def store(self, session, store_dir, key_file, first_lba, sectors, upload_port):
        """Write a store image into a slot over the network; the running store
        and record stay untouched (a later signed set switches the record)."""
        if self.bridge.command(session, 'bridge hardware caps').get('usb_system', {}).get('configured'):
            raise RuntimeError('Store slots are only available to the fallback stick')
        meta = json.loads((Path(store_dir) / 'store-manifest.json').read_text())
        image = Path(store_dir) / 'profile/STORE.IMG'
        size = image.stat().st_size
        if meta.get('format') != 'brook-rtx-live-store/1' or size != meta['bytes']:
            raise RuntimeError('store manifest does not match STORE.IMG')
        store_id = 'store-' + meta['sha256'][:16]
        binary = store_manifest(first_lba, sectors, size, meta['sha256'], store_id)
        signature = signing_key(key_file).sign(STORE_DOMAIN + binary).signature
        data = self.bridge.load_session(session)
        if data.get('auth_mode') != 'v3':
            raise RuntimeError('store updates require a v3 session')
        from binary_bridge import receiver_key, binary_stream, finish_request, require_response_end
        operator = receiver_key(data, None)
        boot = data['guest_boot_id']
        if self.output:
            self.output.mkdir(parents=True, exist_ok=False, mode=0o700)
        tx = uuid.uuid4().hex
        record = f"lba={first_lba} sectors={sectors} bytes={size} sha256={meta['sha256']}\n"
        self.save(state='prepared', mode='store', session=session, guest_boot_id=boot, transaction_id=tx,
                  store=str(Path(store_dir).resolve()), bytes=size, sha256=meta['sha256'], first_lba=first_lba,
                  sectors=sectors, record=record)
        self.bridge.guest_run(session, tx, ['/boot/HWRTXUP.ELF', boot, tx, '--store'], cwd='/tmp', uid=0, wait_s=2)
        end = time.monotonic() + 60
        while 'HWUPDATE_LISTENING' not in self.bridge.job(session, tx, wait_s=2).get('stdout', {}).get('text', ''):
            if time.monotonic() > end:
                raise RuntimeError('receiver did not listen')
            time.sleep(0.1)
        replies = []
        started = time.monotonic()
        try:
            from relay_client import receiver_connection
            with receiver_connection(data['host'], upload_port, operator, boot, "update",
                                     machine=data.get("machine"), session=data.get("session_name")) as connection:
                connection.settimeout(300)
                stream, _ = binary_stream(connection, operator, UPDATE, STICK, boot, tx)
                stream.sendall(b'BRRTXST1' + boot.encode() + tx.encode())
                replies.append(line(stream))
                stream.sendall(binary + signature)
                replies.append(line(stream))
                self.save(replies=replies)
                if replies[-1].get('state') != 'open':
                    self.save(state='refused'); return self.receipt
                sent = 0
                with image.open('rb') as f:
                    for chunk in iter(lambda: f.read(4 << 20), b''):
                        stream.sendall(chunk); sent += len(chunk)
                        if sent % (512 << 20) < len(chunk):
                            self.save(sent=sent, send_seconds=round(time.monotonic() - started, 1))
                finish_request(stream)
                stream.settimeout(max(600, size // (5 << 20)))
                replies.append(line(stream))
                require_response_end(stream)
        except (OSError, ConnectionError, ValueError, RuntimeError) as error:
            self.save(upload_error=str(error))
        self.save(replies=replies, seconds=round(time.monotonic() - started, 1))
        job = self.bridge.job(session, tx, wait_s=5)
        final = replies[-1] if replies else {}
        ok = final.get('state') == 'updated' and final.get('verified') is True
        out = None
        if ok:
            meta2 = dict(meta, record=record, slot={'first_lba': first_lba, 'sectors': sectors})
            out = Path(self.output or store_dir) / 'store-manifest-slot.json'
            out.write_text(json.dumps(meta2, indent=2) + '\n')
        self.save(state='stored' if ok else 'needs_inspection', job_stdout=(job.get('stdout') or {}).get('text'),
                  slot_manifest=str(out) if out else None)
        return self.receipt

    def promote_loader(self, session, candidate, key_file):
        from boot_catalog_protocol import complete_job

        data = self.bridge.load_session(session)
        doctor = self.bridge.doctor(session)
        if (data.get('auth_mode') != 'v3' or doctor.get('probe_stage') != 'verified' or
                not doctor.get('reachable') or not doctor.get('identity_matches')):
            raise RuntimeError('loader promotion requires a verified v3 boot session')
        boot = data['guest_boot_id']
        self.output.mkdir(parents=True, exist_ok=False, mode=0o700)
        self.save(state='checking_identity', session=session, guest_boot_id=boot,
                  candidate_sha256=candidate)
        ident, identity = self.job(session, ['/boot/HWRTXUP.ELF', '--loader-identity'], name='identity_job')
        fields = identity.get('stdout', {}).get('text', '').splitlines()
        guid = [line.removeprefix('HWRTXUP_ESP_GUID ') for line in fields
                if line.startswith('HWRTXUP_ESP_GUID ')]
        if not complete_job(identity, session, boot, ident) or len(guid) != 1:
            raise RuntimeError('could not attest the boot stick partition')
        default = [line.removeprefix('HWRTXUP_DEFAULT_LOADER_SHA256 ') for line in fields
                   if line.startswith('HWRTXUP_DEFAULT_LOADER_SHA256 ')]
        self.save(default_before=default[0] if len(default) == 1 else None,
                  efi_files_before=[line.removeprefix('HWRTXUP_EFI_FILE ') for line in fields
                                    if line.startswith('HWRTXUP_EFI_FILE ')])
        transaction = uuid.uuid4().hex
        record = loader_promotion_record(signing_key(key_file), guid[0], boot, transaction, candidate)
        self.save(state='prepared', esp_guid=guid[0], promotion_id=transaction)
        payload = record.hex()
        _, job = self.job(session, ['/boot/HWRTXUP.ELF', '--promote-loader-hex', payload[:208], payload[208:]],
                          name='promotion_job', ident=transaction)
        lines = job.get('stdout', {}).get('text', '').splitlines()
        verified = (complete_job(job, session, boot, transaction) and
                    'HWRTXUP_LOADER_PROMOTION_READBACK default=candidate backup=1 staged=1 disarmed=1' in lines and
                    'HWRTXUP_LOADER_PROMOTED verified=1 restart_required=1' in lines)
        previous = [line.removeprefix('HWRTXUP_LOADER_PROMOTION_PREVIOUS ') for line in lines
                    if line.startswith('HWRTXUP_LOADER_PROMOTION_PREVIOUS ')]
        backup = [line.removeprefix('HWRTXUP_LOADER_BACKUP ').split()[0] for line in lines
                  if line.startswith('HWRTXUP_LOADER_BACKUP ')]
        self.save(state='loader_promoted' if verified else 'needs_inspection',
                  previous_sha256=previous[0] if len(previous) == 1 else None,
                  backup_path=backup[0] if len(backup) == 1 else None,
                  readback=lines, job_exit=job.get('exit'), job_error=job.get('stderr', {}).get('text'))
        return self.receipt

    def push(self, session, files, key_file, upload_port, restart, confirm, boot_timeout, tamper=None, *, loader=False):
        blobs, manifest = load_set(files)
        payload_id = manifest['payload_id']
        key = signing_key(key_file)
        binary = binary_manifest(blobs, payload_id, manifest.get('commit', ''))
        signature = key.sign(LOADER_DOMAIN + binary).signature if loader else sign(key, binary)
        data = self.bridge.load_session(session)
        if data.get('auth_mode') != 'v3':
            raise RuntimeError('stick updates require a v3 session')
        from binary_bridge import receiver_key
        operator = receiver_key(data, None)
        boot = data['guest_boot_id']
        doctor = self.bridge.doctor(session)
        if doctor.get('probe_stage') != 'verified' or not doctor.get('reachable') or not doctor.get('identity_matches'):
            raise RuntimeError('session is not reachable on its pinned boot')
        if self.output:
            self.output.mkdir(parents=True, exist_ok=False, mode=0o700)
        tx = uuid.uuid4().hex
        self.save(state='prepared', session=session, guest_boot_id=boot, transaction_id=tx, files=str(Path(files).resolve()),
                  payload_id=payload_id, manifest_sha256=hashlib.sha256(binary).hexdigest(),
                  file_sha256={n: hashlib.sha256(b).hexdigest() for n, b in zip(NAMES, blobs)},
                  signer_public=key.verify_key.encode().hex(), tamper=tamper, mode='loader' if loader else 'set')
        self.save(before=self.status(session))
        ident = tx
        argv = ['/boot/HWRTXUP.ELF', boot, tx]
        if loader:
            argv.append('--loader')
        self.bridge.guest_run(session, ident, argv, cwd='/tmp', uid=0, wait_s=2)
        end = time.monotonic() + 60
        while True:
            job = self.bridge.job(session, ident, wait_s=2)
            if 'HWUPDATE_LISTENING' in job.get('stdout', {}).get('text', ''):
                break
            if job.get('state') in ('completed', 'failed', 'rejected', 'lost') or time.monotonic() > end:
                raise RuntimeError(f'receiver did not listen: {job}')
            time.sleep(0.1)
        self.save(state='receiver_listening')
        replies = []
        upload_blobs = blobs[:1] if loader else blobs
        final_timeout = install_timeout(upload_blobs)
        started = time.monotonic()
        try:
            stream_set(data['host'], upload_port, operator, boot, tx, binary, signature, upload_blobs, tamper=tamper,
                       broker={"machine": data.get("machine"), "session": data.get("session_name")},
                       replies=replies, final_timeout=final_timeout, loader=loader)
        except (OSError, ConnectionError, ValueError, RuntimeError) as error:
            self.save(upload_error=str(error))
        self.save(state='upload_finished', replies=replies, upload_seconds=round(time.monotonic() - started, 1),
                  final_timeout_s=final_timeout)
        # The guest job outlives a lost upload reply: it may still be writing.
        # Wait for it (its own deadline is 600 s from start) before judging.
        end = time.monotonic() + final_timeout + 120
        while True:
            job = self.bridge.job(session, ident, wait_s=2)
            if job.get('state') in ('completed', 'failed', 'rejected', 'lost') or time.monotonic() > end:
                break
        stdout = job.get('stdout', {}).get('text') or ''
        self.save(job={'state': job.get('state'), 'exit': job.get('exit'), 'stdout': stdout,
                       'stderr': job.get('stderr', {}).get('text')}, job_seconds=round(time.monotonic() - started, 1))
        final = replies[-1] if replies else {}
        after = self.status(session)
        self.save(after=after)
        if loader:
            expected = 'EFI/BOOT/B' + hashlib.sha256(blobs[0]).hexdigest().upper() + '.EFI'
            reported = f'HWRTXUP_LOADER_STAGED path={expected} transaction={tx}' in stdout.splitlines()
            ok = (job.get('state') == 'completed' and job.get('exit', {}).get('code') == 0 and reported and
                  final.get('state') == 'updated' and final.get('loader_path') == expected and
                  final.get('verified') is True and final.get('boot_selection_changed') is False)
            self.save(state='loader_staged' if ok else 'needs_inspection', update=final)
            return self.receipt
        job_updated = job.get('state') == 'completed' and job.get('exit', {}).get('code') == 0 and \
            f'HWRTXUP_UPDATED payload={payload_id} ' in stdout
        from boot_catalog_protocol import Catalog, checked_catalog_boot, complete_job, is_id
        catalog = Catalog(self, 'rtx')
        match = re.search(r'^HWRTXUP_UPDATED (.*)$', stdout, re.MULTILINE)
        update_fields = dict(re.findall(r'(\w+)=(\S+)', match[1])) if match else {}
        catalog_slot = update_fields.get('catalog_slot')
        catalog_reply = 'catalog_slot' in final
        if catalog_slot is not None or catalog_reply:
            job_updated = (job_updated and is_id(catalog_slot) and
                           complete_job(job, session, boot, ident) and
                           (final.get('state') != 'updated' or final.get('catalog_slot') == catalog_slot))
        if job_updated and final.get('state') != 'updated':
            if catalog_slot:
                inventory = catalog.inventory(session)
                recovered = inventory['active'] == catalog_slot and any(
                    slot['id'] == catalog_slot and slot['name'] == payload_id and
                    slot['kernel_sha256'] == self.receipt['file_sha256']['KERNEL/BROOK.ELF'] and
                    slot['initrd_sha256'] == self.receipt['file_sha256']['INITRD.IMG'] and
                    slot['verified_order'] == 0 for slot in inventory['slots'])
            else:
                recovered = (after.get('root_payload') == payload_id and
                             'B' in (after.get('markers') or '') and after.get('exit') == 0)
            self.save(receipt_recovered=recovered)
            if recovered:
                final = {'state': 'updated', 'recovered_from_job': True, **update_fields}
        ok = final.get('state') == 'updated' and job_updated
        if not ok:
            # 'refused' promises an unmodified stick: never claim it when the
            # job reports an install or the stick's root payload changed.
            modified = final.get('storage_modified') or job_updated or catalog_reply or catalog_slot or \
                after.get('root_payload') != (self.receipt.get('before') or {}).get('root_payload') or \
                job.get('state') != 'completed'
            self.save(state='needs_inspection' if modified else 'refused')
            return self.receipt
        self.save(state='updated', update=final, **({'catalog_slot': catalog_slot} if catalog_slot else {}))
        if not restart:
            if data.get('guest_capabilities', {}).get('restart_prompt_api') == 1:
                self.save(power=self.bridge.power(session, uuid.uuid4().hex, 'pending', reason='boot_update'))
            return self.receipt
        fresh = self.restart(session, data, data['operator_key_file'], boot, boot_timeout, reason='boot_update')
        new = fresh['session']
        observed = self.payload_id(new)
        stick = self.status(new)
        self.save(new_payload_id=observed, new_status=stick)
        if catalog_slot:
            page = catalog.first_page(new)
            self.save(new_catalog_slot=page['running'])
            matches_boot = checked_catalog_boot(fresh['guest'], page['running'], catalog_slot,
                                                self.receipt['file_sha256']['KERNEL/BROOK.ELF'],
                                                self.receipt['file_sha256']['INITRD.IMG'])
        else:
            matches_boot = stick.get('set') == 'root' and stick.get('trial') == 'started'
        if observed != payload_id or not matches_boot:
            self.save(state='new_boot_unexpected')
            return self.receipt
        self.save(state='new_boot_verified')
        if confirm:
            if catalog_slot:
                result = catalog.action(new, self.slot_session(new, mutate=True), 'verify')
                if result['id'] != catalog_slot:
                    raise RuntimeError('Verification reply names an unexpected catalog slot')
                self.save(confirm=result, state='confirmed', confirmed_status=self.status(new))
            else:
                code, text = self.confirm(new)
                self.save(confirm={'exit': code, 'stdout': text}, state='confirmed' if code == 0 else 'confirm_failed',
                          confirmed_status=self.status(new))
        return self.receipt


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='command', required=True)
    s = sub.add_parser('signer-public'); s.add_argument('--key', type=Path, required=True)
    for name in ('status', 'confirm'):
        s = sub.add_parser(name); s.add_argument('--session', required=True)
    for name in ('list', 'pin', 'unpin', 'promote'):
        s = sub.add_parser(name)
        s.add_argument('--session', required=True)
        if name in ('pin', 'promote'):
            s.add_argument('slot', type=slot_name)
        if name != 'list':
            s.add_argument('--output', type=Path, help='save a receipt in a new directory')
        if name == 'promote':
            s.add_argument('--restart', action='store_true')
            s.add_argument('--boot-timeout-s', type=int, default=180)
    s = sub.add_parser('store', help='write a live-store image into a store slot over the network')
    s.add_argument('--session', required=True); s.add_argument('--store', type=Path, required=True)
    s.add_argument('--key', type=Path, required=True); s.add_argument('--output', type=Path, required=True)
    s.add_argument('--first-lba', type=int, required=True); s.add_argument('--sectors', type=int, required=True)
    s.add_argument('--upload-port', type=int, default=1235)
    s = sub.add_parser('profile-bootstrap', help='initialize profile switching using the signed boot key')
    s.add_argument('--session', required=True)
    s.add_argument('--output', type=Path, required=True)
    s = sub.add_parser('profile-recover', help='clear interrupted staging from an earlier boot')
    s.add_argument('--session', required=True)
    s.add_argument('--output', type=Path, required=True)
    s = sub.add_parser('profile', help='apply or roll back a signed profile on BROOK_SYSTEM')
    s.add_argument('--session', required=True)
    s.add_argument('--output', type=Path, required=True)
    s.add_argument('--bulk-port', type=int, default=1236)
    s.add_argument('--profile-timeout-s', type=int, default=3600)
    s.add_argument('--public-key', type=Path)
    s.add_argument('--boot-set-manifest', type=Path)
    s.add_argument('--repair', action='append', default=[])
    action = s.add_mutually_exclusive_group(required=True)
    action.add_argument('--profile-plan', type=Path)
    action.add_argument('--rollback-profile', type=Path)
    s = sub.add_parser('push')
    s.add_argument('--session', required=True); s.add_argument('--files', type=Path, required=True)
    s.add_argument('--key', type=Path, required=True); s.add_argument('--output', type=Path, required=True)
    s.add_argument('--upload-port', type=int, default=1235, help='receiver port as reachable from here (QEMU: the forward)')
    s.add_argument('--restart', action='store_true'); s.add_argument('--confirm', action='store_true')
    s.add_argument('--boot-timeout-s', type=int, default=180)
    s.add_argument('--tamper', choices=['signature', 'file'], help=argparse.SUPPRESS)
    s = sub.add_parser('stage-loader', help='stage a signed EFI candidate without changing firmware boot selection')
    s.add_argument('--session', required=True); s.add_argument('--files', type=Path, required=True)
    s.add_argument('--key', type=Path, required=True); s.add_argument('--output', type=Path, required=True)
    s.add_argument('--upload-port', type=int, default=1235)
    s.add_argument('--tamper', choices=['signature', 'file'], help=argparse.SUPPRESS)
    s.set_defaults(restart=False, confirm=False, boot_timeout_s=180)
    s = sub.add_parser('promote-loader', help='attended promotion of an already staged EFI candidate')
    s.add_argument('--session', required=True)
    s.add_argument('--candidate', required=True, help='SHA-256 of the staged candidate')
    s.add_argument('--key', type=Path, required=True)
    s.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    if a.command == 'signer-public':
        print(signing_key(a.key).verify_key.encode().hex())
        return
    from hardware import Hardware
    run = Run(Hardware(), getattr(a, 'output', None))
    if a.command == 'status':
        print(json.dumps(run.status(a.session), indent=2)); return
    if a.command == 'confirm':
        code, text = run.confirm(a.session); print(text); sys.exit(code or 0)
    if a.command in ('list', 'pin', 'unpin', 'promote'):
        try:
            if a.command == 'list':
                print(json.dumps(run.list_slots(a.session), indent=2))
                return
            if a.command == 'promote':
                result = run.promote(a.session, a.slot, a.restart, a.boot_timeout_s)
            elif a.command == 'pin':
                result = run.pin(a.session, a.slot)
            else:
                result = run.unpin(a.session)
        except (OSError, ValueError, RuntimeError) as error:
            # Never overwrite a previous receipt if preparation failed.
            if run.receipt:
                state = run.receipt.get('state')
                run.save(state=state if state == 'restart_rejected' else 'needs_inspection',
                         error=str(error))
            print(json.dumps(run.receipt or {'state': 'refused', 'error': str(error)}, indent=2))
            sys.exit(1)
        print(json.dumps(result, indent=2))
        sys.exit(1 if result['state'] == 'new_boot_unexpected' else 0)
    if a.command == 'profile-recover':
        run.profile_target(a.session)
        run.output.mkdir(parents=True, exist_ok=False)
        _, job = run.job(a.session, ['/boot/bin/bash', '/boot/USBSTAGE.RC', 'recover'])
        run.save(recovery=job)
        sys.exit(job.get('exit', {}).get('code') if job.get('exit') else 1)
    if a.command in ('profile-bootstrap', 'profile'):
        if a.command == 'profile' and a.profile_plan and not (a.public_key and a.boot_set_manifest):
            p.error('--profile-plan requires --public-key and --boot-set-manifest')
        try:
            result = run.profile_bootstrap(a.session) if a.command == 'profile-bootstrap' else run.profile(a)
        except (OSError, RuntimeError, ValueError) as error:
            p.exit(1, f'{error}\nInspect receipts in {a.output}\n')
        print(result['state'])
        return
    if a.command == 'store':
        receipt = run.store(a.session, a.store, a.key, a.first_lba, a.sectors, a.upload_port)
        print(json.dumps({k: receipt.get(k) for k in ('state', 'seconds', 'replies', 'slot_manifest', 'upload_error')}, indent=2))
        sys.exit(0 if receipt.get('state') == 'stored' else 1)
    if a.command == 'promote-loader':
        candidate = a.candidate.lower()
        if not re.fullmatch(r'[0-9a-f]{64}', candidate):
            p.error('the candidate must be a full hexadecimal SHA-256 digest')
        if not sys.stdin.isatty():
            p.error('loader promotion requires a local operator at the terminal')
        print(f'Session {a.session}\nStaged candidate {candidate}\n'
              'The guest backs up the current default as EFI/BOOT/B<its SHA-256>.EFI first.')
        try:
            if input(f'Type {candidate} to promote the default EFI loader: ').strip() != candidate:
                p.exit(1, 'Loader promotion cancelled.\n')
            result = run.promote_loader(a.session, candidate, a.key)
        except (EOFError, OSError, TimeoutError, ValueError, RuntimeError) as error:
            if run.receipt:
                run.save(state='needs_inspection', error=str(error))
            p.exit(1, f'{error}\n')
        print(json.dumps(result, indent=2))
        sys.exit(0 if result['state'] == 'loader_promoted' else 1)
    if a.confirm and not a.restart:
        p.error('--confirm needs --restart (confirm a set only after it booted)')
    try:
        with run.bridge.activity(a.session, 'hw_deploy', 'Stage loader' if a.command == 'stage-loader' else 'Push boot set') as operation:
            receipt = run.push(a.session, a.files, a.key, a.upload_port, a.restart, a.confirm, a.boot_timeout_s, a.tamper,
                               loader=a.command == 'stage-loader')
            if operation is not None:
                operation.ok = receipt['state'] in ('updated', 'new_boot_verified', 'confirmed', 'loader_staged')
    except Exception as error:
        run.save(state='needs_inspection', error=str(error))
        print(json.dumps({'state': 'needs_inspection', 'error': str(error),
                          'receipt': str(a.output / 'receipt.json')}, indent=2))
        sys.exit(1)
    print(json.dumps({k: receipt.get(k) for k in ('state', 'payload_id', 'update', 'new_session', 'new_payload_id',
                                                  'new_status', 'confirm', 'catalog_slot', 'new_catalog_slot')}, indent=2))
    sys.exit(0 if receipt['state'] in ('updated', 'new_boot_verified', 'confirmed', 'loader_staged') else 1)


if __name__ == '__main__':
    main()
