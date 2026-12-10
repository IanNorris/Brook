#!/usr/bin/env python3
"""QEMU-only A/B fixture sets for the paired RTX receiver acceptance.

Takes an unsigned unified keyless pairing-receiver set (rtx_unified.py
--pairing-build --pairing-receiver --qemu-panel --policy empty) and writes two
disposable sets, A (booted, confirmed) and B (pushed candidate), that differ
only in their payload identity:

  * /ETC/rtx-update-signer   <- the public half of a fresh fixture key
  * /ETC/usb-system          <- rebound to the stopped-media record of the
                                disposable QEMU USB disk
  * /ETC/hardware-payload-id <- the set's own payload ID
  * SET.BIN, README.TXT, manifest.json, receiver-manifest.bin,
    signing-input.bin and SHA256SUMS regenerated

The fixture key seed is created here (mode 0600 in a 0700 private directory,
never printed). Only its public half enters the sets. Nothing here is valid
for hardware: the signer is random and the kernel carries the QEMU panel.

    prepare_sets.py --unified SETDIR --private DIR --out DIR --mc-root MC \
        --usb-record stopped-media.json
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import uuid
import zlib

ROOT = Path(__file__).resolve().parents[2]
NAMES = ('EFI/BOOT/BOOTX64.EFI', 'KERNEL/BROOK.ELF', 'INITRD.IMG', 'BROOK.CFG', 'README.TXT', 'manifest.json', 'SET.BIN')
DOMAIN = b'BROOK-RTX-STICK-MANIFEST-V1\0'
REQUIRED_MEMBERS = ('BOOT/HWRTXUP.ELF', 'BOOT/HWBULKZ.ELF', 'BOOT/BRKPAIR.ELF', 'ETC/paired-hardware-helpers',
                    'ETC/boot-stick-update', 'ETC/rtx-update-signer', 'ETC/usb-system')


def sha(data):
    return hashlib.sha256(data).hexdigest()


def env():
    return dict(os.environ, MTOOLS_SKIP_CHECK='1')


def fat_read(image, path):
    return subprocess.check_output(['mtype', '-i', str(image), '::/' + path], env=env())


def fat_write(image, path, data):
    subprocess.run(['mcopy', '-o', '-i', str(image), '-', '::/' + path], input=data, check=True, env=env())
    if fat_read(image, path) != data:
        raise SystemExit(f'FAT readback mismatch for {path}')


def stick_set(kernel, initrd, payload_id):
    ident = payload_id.encode()
    if not 0 < len(ident) < 48:
        raise SystemExit('payload ID must be 1..47 bytes')
    raw = struct.pack('<8sQQ', b'BRKSET01', len(kernel), len(initrd))
    raw += hashlib.sha256(kernel).digest() + hashlib.sha256(initrd).digest() + ident.ljust(48, b'\0')
    return raw + struct.pack('<I', zlib.crc32(raw))


def usb_binding(record):
    """Same derivation as scripts/build_rtx_pairing_set.py usb_binding."""
    rec = json.loads(record)
    need = {'format': 'brook-ssd-system/1', 'transport': 'usb', 'mounted': False, 'fs_type': 'ext2',
            'partition_name': 'BROOK_SYSTEM', 'fsck_exit': 0, 'fresh_ids_verified': True}
    for key, value in need.items():
        if rec.get(key) != value:
            raise SystemExit(f'stopped-media record: {key} != {value!r}')
    if rec['fs_blocks'] * 8 != rec['sectors']:
        raise SystemExit('stopped-media record: ext2 does not fill p2')
    part, fs = uuid.UUID(rec['partition_guid']), uuid.UUID(rec['fs_uuid'])
    return f'BRKUSB1\n{part.bytes_le.hex()}\n{rec["first_lba"]},{rec["sectors"]}\n{fs.hex}\n'.encode()


def fixture_key(private, mc_root):
    """The checklist's own commands: fresh seed (exclusive, 0600) and its public half."""
    private.mkdir(mode=0o700, exist_ok=True)
    if private.stat().st_mode & 0o077:
        raise SystemExit('private fixture directory must be mode 0700')
    seed = private / 'update.seed'
    old = os.umask(0o077)
    try:
        with open(seed, 'xb') as handle:
            handle.write(os.urandom(32))
    finally:
        os.umask(old)
    public = subprocess.check_output([sys.executable, 'scripts/rtx_smoke_update.py', 'signer-public', '--key', str(seed)],
                                     cwd=mc_root, text=True).strip()
    if len(public) != 64 or any(c not in '0123456789abcdef' for c in public):
        raise SystemExit('signer-public did not print a 32-byte hex key')
    (private / 'update.pub').write_text(public + '\n')
    return seed, public


def make_set(unified, out, payload_id, signer_hex, binding, note, mc_root):
    sys.path[:0] = [str(Path(mc_root) / 'scripts'), str(Path(mc_root) / 'tools')]
    from rtx_smoke_update import binary_manifest, load_set
    out.mkdir(mode=0o755)
    for name in NAMES:
        (out / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(unified / name, out / name)
    image = out / 'INITRD.IMG'
    fat_write(image, 'ETC/rtx-update-signer', signer_hex.encode() + b'\n')
    fat_write(image, 'ETC/usb-system', binding)
    fat_write(image, 'ETC/hardware-payload-id', payload_id.encode() + b'\n')
    subprocess.run(['fsck.fat', '-n', str(image)], check=True, stdout=subprocess.DEVNULL, env=env())
    for member in REQUIRED_MEMBERS:
        fat_read(image, member)  # raises if missing
    kernel = (out / 'KERNEL/BROOK.ELF').read_bytes()
    initrd = image.read_bytes()
    (out / 'SET.BIN').write_bytes(stick_set(kernel, initrd, payload_id))
    readme = (unified / 'README.TXT').read_text() + note + '\n'
    (out / 'README.TXT').write_text(readme)
    manifest = json.loads((unified / 'manifest.json').read_text())
    manifest['payload_id'] = payload_id
    manifest['purpose'] = 'QEMU-only paired receiver fixture set ' + note
    manifest['qa_fixture'] = {'qemu_only': True, 'source_set': str(unified),
                              'source_manifest_sha256': sha((unified / 'manifest.json').read_bytes()),
                              'update_signer_public': signer_hex, 'usb_system_sha256': sha(binding)}
    manifest['files'] = {n: {'bytes': (out / n).stat().st_size, 'sha256': sha((out / n).read_bytes())}
                         for n in NAMES if n != 'manifest.json'}
    (out / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    blobs, parsed = load_set(out)
    if parsed != manifest:
        raise SystemExit('manifest.json readback differs')
    envelope = binary_manifest(blobs, payload_id, manifest['commit'])
    (out / 'receiver-manifest.bin').write_bytes(envelope)
    (out / 'signing-input.bin').write_bytes(DOMAIN + envelope)
    entries = (*NAMES, 'receiver-manifest.bin', 'signing-input.bin')
    (out / 'SHA256SUMS').write_text(''.join(f'{sha((out / n).read_bytes())}  {n}\n' for n in entries))
    subprocess.run(['sha256sum', '-c', '--quiet', 'SHA256SUMS'], cwd=out, check=True)
    return {'payload_id': payload_id, 'kernel_sha256': sha(kernel), 'initrd_sha256': sha(initrd),
            'set_bin_sha256': sha((out / 'SET.BIN').read_bytes()),
            'manifest_sha256': sha((out / 'manifest.json').read_bytes()),
            'receiver_manifest_sha256': sha(envelope), 'signing_input_sha256': sha(DOMAIN + envelope),
            'file_sha256': {n: sha(b) for n, b in zip(NAMES, blobs)}}


def verify_set(directory, seed, public, binding, mc_root):
    """Readback of one set: markers, manifest/SHA256SUMS and a sign/verify round trip."""
    sys.path[:0] = [str(Path(mc_root) / 'scripts')]
    from rtx_smoke_update import binary_manifest, load_set, signing_key
    from nacl.signing import VerifyKey
    key = signing_key(seed)
    if key.verify_key.encode().hex() != public:
        raise SystemExit('fixture public key does not match its seed')
    image = directory / 'INITRD.IMG'
    if fat_read(image, 'ETC/rtx-update-signer') != public.encode() + b'\n' or fat_read(image, 'ETC/usb-system') != binding:
        raise SystemExit(f'{directory}: signer or usb-system readback mismatch')
    blobs, manifest = load_set(directory)
    signing = (directory / 'signing-input.bin').read_bytes()
    if signing != DOMAIN + binary_manifest(blobs, manifest['payload_id'], manifest['commit']):
        raise SystemExit(f'{directory}: signing input differs from the file set')
    subprocess.run(['sha256sum', '-c', '--quiet', 'SHA256SUMS'], cwd=directory, check=True)
    VerifyKey(bytes.fromhex(public)).verify(signing, key.sign(signing).signature)
    return 'signer, usb-system, manifest, SHA256SUMS, signing input, signature round trip ok'


def verify_pair(a_dir, b_dir, seed, public, binding, mc_root):
    checks = {tag: verify_set(d, seed, public, binding, mc_root) for tag, d in (('A', a_dir), ('B', b_dir))}
    for name in ('KERNEL/BROOK.ELF', 'EFI/BOOT/BOOTX64.EFI', 'BROOK.CFG'):
        if (a_dir / name).read_bytes() != (b_dir / name).read_bytes():
            raise SystemExit(f'A and B differ unexpectedly in {name}')
    if (a_dir / 'SET.BIN').read_bytes() == (b_dir / 'SET.BIN').read_bytes():
        raise SystemExit('B is not distinct from A')
    return checks


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--unified', type=Path, required=True)
    ap.add_argument('--private', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--mc-root', type=Path, required=True)
    ap.add_argument('--usb-record', type=Path, required=True)
    args = ap.parse_args()
    unified = args.unified.resolve(strict=True)
    record = args.usb_record.read_bytes()
    binding = usb_binding(record)
    head = json.loads((unified / 'manifest.json').read_text())['commit'][:8]
    args.out.mkdir(parents=True, exist_ok=True)
    seed, public = fixture_key(args.private, args.mc_root)
    a_dir, b_dir = args.out / 'A', args.out / 'B'
    a = make_set(unified, a_dir, f'brook-rtx-qa-A-{head}', public, binding, 'QEMU fixture A (confirmed boot set)', args.mc_root)
    # Confirm A before making B distinct.
    verify_set(a_dir, seed, public, binding, args.mc_root)
    b = make_set(unified, b_dir, f'brook-rtx-qa-B-{head}', public, binding, 'QEMU fixture B (paired candidate)', args.mc_root)
    checks = verify_pair(a_dir, b_dir, seed, public, binding, args.mc_root)
    receipt = {'unified_set': str(unified), 'unified_manifest_sha256': sha((unified / 'manifest.json').read_bytes()),
               'update_pub_sha256': sha((args.private / 'update.pub').read_bytes()), 'update_signer_public': public,
               'usb_record_sha256': sha(record), 'usb_system_binding_sha256': sha(binding),
               'A': a, 'B': b, 'readback': checks}
    (args.out / 'prepare-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(json.dumps({'A': a['payload_id'], 'B': b['payload_id'], 'signing_input_B': b['signing_input_sha256'],
                      'update_pub_sha256': receipt['update_pub_sha256']}))


if __name__ == '__main__':
    main()
