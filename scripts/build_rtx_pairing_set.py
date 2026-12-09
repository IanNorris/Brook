#!/usr/bin/env python3
"""Build an RTX pairing-runtime set: worker -> digest -> kernel -> staged set.

Subcommands (each usable on its own, so other build drivers can call them):

  worker  --provider DIR --compiler MUSL_G++ --out DIR
      Build the static BRKPAIR.ELF with scripts/build_debug_pairing_worker.py,
      check it (static: no INTERP/DYNAMIC, <= 2 MiB) and write
      DIR/BRKPAIR.ELF plus DIR/BRKPAIR.ELF.sha256.

  kernel-flags --worker ELF [--operator-keys-file F] [--qemu-panel]
      Print the kernel CMake -D flags (one per line) for a RUNTIME=ON,
      INERT_FIXTURE=OFF build pinned to the worker's digest.

  kernel  --worker ELF --build-dir DIR [--operator-keys-file F] [--qemu-panel] [-D X=Y ...]
      Configure and build src/kernel with those flags (under
      /tmp/brook-build.lock, -j8) and check the generated digest header.

  stage   --template SETDIR --kernel-build DIR --worker ELF --out SETDIR --payload-id ID
          [--usb-record JSON --usb-record-sha256 HEX] [--put FATPATH=FILE ...]
      Copy a brook-rtx-smoke-v3 template set, replace KERNEL/BROOK.ELF and the
      kernel-built DRIVERS/*.MOD, add /boot/BRKPAIR.ELF to INITRD.IMG, set the
      payload ID (and optionally rebind /etc/usb-system to a stopped-media
      record), then rewrite SET.BIN, manifest.json and SHA256SUMS. The output
      is unsigned; signing stays with the caller.

  all     worker + kernel + stage in one go (takes the union of the options).

Toolchain paths default to the pinned nix store paths used by the RTX fixture
builds; override with BROOK_PYTHON_BIN, BROOK_CLANG_BIN, BROOK_LLD_BIN, BROOK_CLANG_RESOURCE_DIR,
BROOK_DESKTOP_FONT_TTF and HACK_FONT_TTF.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORKER_LIMIT = 2 * 1024 * 1024
WORKER_FAT_PATH = 'BOOT/BRKPAIR.ELF'
SET_FILES = ('EFI/BOOT/BOOTX64.EFI', 'KERNEL/BROOK.ELF', 'INITRD.IMG', 'BROOK.CFG', 'README.TXT', 'SET.BIN')
MODULE_MARKER = b'424f524b 43000000'

DEFAULT_TOOLS = {
    # python3 with freetype-py and pyelftools (font baking, module checks).
    'BROOK_PYTHON_BIN': '/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin',
    'BROOK_CLANG_BIN': '/nix/store/gjr7w8v2gqr7xx2h3h9782qhfmc4n44a-clang-18.1.8/bin',
    'BROOK_LLD_BIN': '/nix/store/4cxwfdassdmaq3v4jrd7704mvclaamjb-lld-18.1.8/bin',
    'BROOK_CLANG_RESOURCE_DIR': '/nix/store/2c5sf1kmfpnavh5glrxkzbszsfr3jcdx-clang-18.1.8-lib/lib/clang/18',
    'BROOK_DESKTOP_FONT_TTF': '/nix/store/6kc9n2dxvnd9dsqb4ymsi6hhcj0r5fmy-dejavu-fonts-2.37/share/fonts/truetype/DejaVuSans.ttf',
    'HACK_FONT_TTF': '/nix/store/yk54s5wvkxwlzcsj16w8sgsf8x62s9p6-hack-font-3.003/share/fonts/truetype/Hack-Regular.ttf',
}

# Matches the RTX fixture/unified kernel options, with the inert fixture off.
KERNEL_OPTIONS = {
    'BROOK_NV_GSP': 'ON', 'BROOK_NV_DISPLAY': 'ON', 'BROOK_BRIDGE_V3': 'ON',
    'BROOK_IA32_ENTRY': 'ON', 'BROOK_MULTI_OUTPUT': 'ON', 'BROOK_HIGHRES_TRANSIENT': 'ON',
    'BROOK_RTX_PAIRING_RUNTIME': 'ON', 'BROOK_RTX_PAIRING_INERT_FIXTURE': 'OFF',
    'BROOK_REGISTER_TEST_HOOKS': 'OFF', 'BROOK_QEMU_LEGACY_OUTBOUND_DEBUG': 'OFF',
}


def die(message):
    raise SystemExit('build_rtx_pairing_set: ' + message)


def run(*argv, **kw):
    return subprocess.run([str(a) for a in argv], check=True, **kw)


def sha(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def tool(name):
    value = os.environ.get(name) or DEFAULT_TOOLS[name]
    if not Path(value).exists():
        die(f'{name}={value} does not exist; set it explicitly')
    return value


# ---------------------------------------------------------------- worker

def check_worker(path):
    path = Path(path)
    data = path.read_bytes()
    if not 0 < len(data) <= WORKER_LIMIT:
        die(f'{path}: worker must be 1..{WORKER_LIMIT} bytes, got {len(data)}')
    if data[:4] != b'\x7fELF' or data[4] != 2 or struct.unpack_from('<H', data, 16)[0] != 2:
        die(f'{path}: not an ELF64 ET_EXEC image')
    phdrs = subprocess.check_output(['readelf', '-lW', str(path)], text=True)
    if re.search(r'^\s*(INTERP|DYNAMIC)\b', phdrs, re.M):
        die(f'{path}: worker must be static (INTERP/DYNAMIC present)')
    digest = hashlib.sha256(data).hexdigest()
    if not re.fullmatch(r'[0-9a-f]{64}', digest) or set(digest) == {'0'}:
        die('bad digest')
    return digest, len(data)


def build_worker(provider, compiler, out):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    elf = out / 'BRKPAIR.ELF'
    if elf.exists():
        die(f'{elf} already exists; pick a fresh --out')
    with open('/tmp/brook-build.lock', 'w') as lock:
        import fcntl
        fcntl.flock(lock, fcntl.LOCK_EX)
        run(sys.executable, ROOT / 'scripts/build_debug_pairing_worker.py', '--provider', provider,
            '--compiler', compiler, '--output', elf, cwd=ROOT)
    digest, size = check_worker(elf)
    (out / 'BRKPAIR.ELF.sha256').write_text(f'{digest}  BRKPAIR.ELF\n')
    result = {'worker': str(elf), 'sha256': digest, 'bytes': size, 'static': True}
    print(json.dumps(result, indent=1))
    return result


# ---------------------------------------------------------------- kernel

def kernel_flags(worker, operator_keys='', qemu_panel=False, extra=()):
    digest, _ = check_worker(worker)
    flags = dict(KERNEL_OPTIONS)
    flags['BROOK_RTX_PAIRING_WORKER_SHA256'] = digest
    keys = str(Path(operator_keys).resolve(strict=True)) if operator_keys else ''
    flags['BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE'] = keys
    if qemu_panel:
        flags['BROOK_RTX_PAIRING_QEMU_PANEL'] = 'ON'
    for item in extra:
        name, sep, value = item.partition('=')
        if not sep or not re.fullmatch(r'[A-Z0-9_]+', name):
            die(f'bad -D {item!r}')
        if name in ('BROOK_RTX_PAIRING_WORKER_SHA256', 'BROOK_RTX_PAIRING_INERT_FIXTURE'):
            die(f'{name} is fixed by this script')
        flags[name] = value
    return flags


def build_kernel(worker, build_dir, operator_keys='', qemu_panel=False, extra=()):
    flags = kernel_flags(worker, operator_keys, qemu_panel, extra)
    build_dir = Path(build_dir).absolute()
    fatfs = ROOT / 'src/third_party/fatfs/source/ff.c'
    if not fatfs.exists():
        die('src/third_party/fatfs is empty; populate the pinned FatFs submodule first')
    env = dict(os.environ)
    env['PATH'] = os.pathsep.join([tool('BROOK_CLANG_BIN'), tool('BROOK_LLD_BIN'), tool('BROOK_PYTHON_BIN'),
                                   env.get('PATH', '')])
    for name in ('BROOK_CLANG_RESOURCE_DIR', 'BROOK_DESKTOP_FONT_TTF', 'HACK_FONT_TTF'):
        env[name] = tool(name)
    for name in ('WAYLAND_DISPLAY', 'DISPLAY'):
        env.pop(name, None)
    argv = ['cmake', '-S', ROOT / 'src/kernel', '-B', build_dir, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
            f'-DCMAKE_TOOLCHAIN_FILE={ROOT}/cmake/toolchains/kernel-x86_64-clang.cmake',
            *[f'-D{k}={v}' for k, v in flags.items()]]
    with open('/tmp/brook-build.lock', 'w') as lock:
        import fcntl
        fcntl.flock(lock, fcntl.LOCK_EX)
        run(*argv, env=env, cwd=ROOT)
        header = (build_dir / 'rtx_pairing_worker_digest.h').read_text()
        if flags['BROOK_RTX_PAIRING_WORKER_SHA256'] not in header.replace('0x', '').replace(',', '').replace(' ', '') \
                and not digest_in_header(header, flags['BROOK_RTX_PAIRING_WORKER_SHA256']):
            die('generated rtx_pairing_worker_digest.h does not carry the worker digest')
        run('cmake', '--build', build_dir, '--parallel', '8', env=env, cwd=ROOT)
    kernel = build_dir / 'BROOK.elf'
    if not 0 < kernel.stat().st_size < 16 * 1024 ** 2:
        die('kernel ELF size out of range')
    result = {'kernel': str(kernel), 'sha256': sha(kernel), 'flags': flags}
    (build_dir / 'PAIRING-KERNEL.json').write_text(json.dumps(result, indent=1, sort_keys=True) + '\n')
    print(json.dumps(result, indent=1))
    return result


def digest_in_header(header, digest):
    """True if the header spells the digest as hex text or as 0xNN bytes."""
    if digest in header:
        return True
    pairs = re.findall(r'0x([0-9a-fA-F]{2})', header)
    return ''.join(pairs).lower().find(digest) >= 0


# ---------------------------------------------------------------- stage

def fat_entries(image):
    return subprocess.check_output(['mdir', '-/', '-b', '-i', str(image), '::/'], text=True).split()


def fat_write(image, path, data):
    run('mcopy', '-o', '-i', image, '-', '::/' + path, input=data)
    if subprocess.check_output(['mtype', '-i', str(image), '::/' + path]) != data:
        die('FAT readback mismatch for ' + path)


def fat_read(image, path):
    return subprocess.check_output(['mtype', '-i', str(image), '::/' + path])


def stick_set(kernel, initrd, payload_id):
    """SET.BIN (src/shared/update/stick_set.h); same as build_rtx_smoke_files.stick_set."""
    ident = payload_id.encode()
    if not 0 < len(ident) < 48:
        die('payload ID must be 1..47 bytes')
    raw = struct.pack('<8sQQ', b'BRKSET01', len(kernel), len(initrd))
    raw += hashlib.sha256(kernel).digest() + hashlib.sha256(initrd).digest() + ident.ljust(48, b'\0')
    return raw + struct.pack('<I', zlib.crc32(raw))


def usb_binding(record_path, record_sha):
    """/etc/usb-system for a brook-ssd-system/1 stopped-media record (see scripts/qemu_rtx_usb)."""
    raw = Path(record_path).read_bytes()
    if hashlib.sha256(raw).hexdigest() != record_sha:
        die('stopped-media record SHA-256 mismatch')
    rec = json.loads(raw)
    need = {'format': 'brook-ssd-system/1', 'transport': 'usb', 'mounted': False, 'fs_type': 'ext2',
            'partition_name': 'BROOK_SYSTEM', 'fsck_exit': 0, 'fresh_ids_verified': True}
    for key, value in need.items():
        if rec.get(key) != value:
            die(f'stopped-media record: {key} != {value!r}')
    if rec['fs_blocks'] * 8 != rec['sectors']:
        die('stopped-media record: ext2 does not fill p2')
    part = uuid.UUID(rec['partition_guid'])
    fs = uuid.UUID(rec['fs_uuid'])
    return f'BRKUSB1\n{part.bytes_le.hex()}\n{rec["first_lba"]},{rec["sectors"]}\n{fs.hex}\n'.encode()


def stage(template, kernel_build, worker, out, payload_id, usb_record=None, usb_record_sha=None, puts=()):
    template, kernel_build, out = Path(template), Path(kernel_build), Path(out)
    if out.exists():
        die(f'{out} exists')
    digest, _ = check_worker(worker)
    kernel = kernel_build / 'BROOK.elf'
    cache = (kernel_build / 'CMakeCache.txt').read_text()
    pinned = re.search(r'^BROOK_RTX_PAIRING_WORKER_SHA256:\w+=(\S*)$', cache, re.M)
    if not pinned or pinned.group(1) != digest:
        die('kernel build is not pinned to this worker digest')
    if re.search(r'^BROOK_RTX_PAIRING_INERT_FIXTURE:\w+=ON$', cache, re.M):
        die('kernel build has the inert fixture on')
    run('sha256sum', '-c', '--quiet', 'SHA256SUMS', cwd=template)
    base = json.loads((template / 'manifest.json').read_bytes())
    if base.get('format') != 'brook-rtx-smoke-v3':
        die('template is not a brook-rtx-smoke-v3 set')
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.pairing-set-', dir=out.parent) as tmp:
        work = Path(tmp) / 'set'
        for name in ('EFI/BOOT/BOOTX64.EFI', 'BROOK.CFG', 'INITRD.IMG'):
            (work / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(template / name, work / name)
        (work / 'KERNEL').mkdir()
        shutil.copyfile(kernel, work / 'KERNEL/BROOK.ELF')
        image = work / 'INITRD.IMG'
        before = set(e.casefold() for e in fat_entries(image))
        changes = {}
        # Kernel-built modules must match the kernel's module ABI.
        for entry in fat_entries(image):
            m = re.fullmatch(r'::/DRIVERS/([A-Z0-9_]+)\.MOD', entry, re.I)
            if not m:
                continue
            module = kernel_build / 'drivers' / (m.group(1).lower() + '.mod')
            if not module.exists():
                die(f'kernel build lacks {module.name} required by the template')
            if MODULE_MARKER not in subprocess.check_output(['readelf', '-x', '.modinfo', str(module)]):
                die(f'{module}: unexpected .modinfo')
            fat_write(image, entry[3:], module.read_bytes())
            changes[entry[3:].upper()] = sha(module)
        for item in puts:
            fat_path, sep, src = item.partition('=')
            if not sep:
                die(f'bad --put {item!r}')
            data = Path(src).read_bytes()
            fat_write(image, fat_path.lstrip('/'), data)
            changes[fat_path.lstrip('/').upper()] = hashlib.sha256(data).hexdigest()
        if '::/boot/brkpair.elf' in before:
            die('template already carries BOOT/BRKPAIR.ELF')
        fat_write(image, WORKER_FAT_PATH, Path(worker).read_bytes())
        changes[WORKER_FAT_PATH] = digest
        if usb_record:
            binding = usb_binding(usb_record, usb_record_sha)
            fat_write(image, 'ETC/usb-system', binding)
            changes['ETC/USB-SYSTEM'] = hashlib.sha256(binding).hexdigest()
        fat_write(image, 'ETC/hardware-payload-id', (payload_id + '\n').encode())
        changes['ETC/HARDWARE-PAYLOAD-ID'] = hashlib.sha256((payload_id + '\n').encode()).hexdigest()
        if '::/etc/rtx-inert-fixture' in {e.casefold() for e in fat_entries(image)}:
            die('template INITRD carries the inert fixture opt-in marker')
        run('fsck.fat', '-n', image, stdout=subprocess.DEVNULL)
        kbytes = (work / 'KERNEL/BROOK.ELF').read_bytes()
        (work / 'SET.BIN').write_bytes(stick_set(kbytes, image.read_bytes(), payload_id))
        (work / 'README.TXT').write_text(
            'Unsigned RTX pairing-runtime set (BROOK_RTX_PAIRING_RUNTIME=ON, inert fixture off).\n'
            f'Pairing worker /boot/BRKPAIR.ELF sha256 {digest}.\n')
        options = dict(base.get('kernel_options', {}))
        cache_opts = {k: v for k, v in re.findall(r'^(BROOK_[A-Z0-9_]+):\w+=(.*)$', cache, re.M)}
        for k in list(options) + list(KERNEL_OPTIONS) + ['BROOK_RTX_PAIRING_QEMU_PANEL']:
            if k in cache_opts:
                options[k] = cache_opts[k]
        commit = subprocess.check_output(['git', '-C', str(ROOT), 'rev-parse', 'HEAD'], text=True,
                                         stderr=subprocess.DEVNULL).strip()
        dirty = bool(subprocess.check_output(['git', '-C', str(ROOT), 'status', '--porcelain', '--untracked-files=no'],
                                             text=True, stderr=subprocess.DEVNULL).strip())
        manifest = {
            'format': 'brook-rtx-smoke-v3', 'fat_label': 'BROOK_RTX', 'commit': commit, 'dirty': dirty,
            'payload_id': payload_id, 'purpose': 'RTX pairing runtime set', 'tag': payload_id,
            'kernel_options': options,
            'initrd': {**base.get('initrd', {}), 'pairing_worker_sha256': digest},
            'pairing': {'worker_sha256': digest, 'template_manifest_sha256': sha(template / 'manifest.json'),
                        'initrd_changes': changes},
            'files': {n: {'bytes': (work / n).stat().st_size, 'sha256': sha(work / n)} for n in SET_FILES},
        }
        (work / 'manifest.json').write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
        sums = (*SET_FILES, 'manifest.json')
        (work / 'SHA256SUMS').write_text(''.join(f'{sha(work / n)}  {n}\n' for n in sums))
        run('sha256sum', '-c', '--quiet', 'SHA256SUMS', cwd=work)
        work.rename(out)
    result = {'set': str(out), 'payload_id': payload_id, 'worker_sha256': digest,
              'kernel_sha256': sha(out / 'KERNEL/BROOK.ELF'), 'initrd_sha256': sha(out / 'INITRD.IMG'),
              'set_bin_sha256': sha(out / 'SET.BIN'), 'manifest_sha256': sha(out / 'manifest.json'),
              'initrd_changes': changes}
    print(json.dumps(result, indent=1))
    return result


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='cmd', required=True)

    def worker_args(q):
        q.add_argument('--provider', type=Path, required=True)
        q.add_argument('--compiler', type=Path, required=True)

    def kernel_args(q, need_worker=True):
        if need_worker:
            q.add_argument('--worker', type=Path, required=True)
        q.add_argument('--operator-keys-file', default='')
        q.add_argument('--qemu-panel', action='store_true')
        q.add_argument('-D', dest='define', action='append', default=[])

    def stage_args(q, need_worker=True, need_kernel=True):
        q.add_argument('--template', type=Path, required=True)
        if need_kernel:
            q.add_argument('--kernel-build', type=Path, required=True)
        if need_worker:
            q.add_argument('--worker', type=Path, required=True)
        q.add_argument('--payload-id', required=True)
        q.add_argument('--out', type=Path, required=True, help='new set directory (must not exist)')
        q.add_argument('--usb-record', type=Path)
        q.add_argument('--usb-record-sha256')
        q.add_argument('--put', action='append', default=[], help='FATPATH=FILE written into INITRD.IMG')

    q = sub.add_parser('worker'); worker_args(q); q.add_argument('--out', type=Path, required=True)
    q = sub.add_parser('kernel-flags'); kernel_args(q)
    q = sub.add_parser('kernel'); kernel_args(q); q.add_argument('--build-dir', type=Path, required=True)
    q = sub.add_parser('stage'); stage_args(q)
    q = sub.add_parser('all'); worker_args(q); kernel_args(q, need_worker=False)
    q.add_argument('--work', type=Path, required=True, help='worker/ and kernel/ go here')
    stage_args(q, need_worker=False, need_kernel=False)
    a = p.parse_args(argv)
    if getattr(a, 'usb_record', None) and not a.usb_record_sha256:
        p.error('--usb-record needs --usb-record-sha256')

    if a.cmd == 'worker':
        build_worker(a.provider, a.compiler, a.out)
    elif a.cmd == 'kernel-flags':
        for k, v in kernel_flags(a.worker, a.operator_keys_file, a.qemu_panel, a.define).items():
            print(f'-D{k}={v}')
    elif a.cmd == 'kernel':
        build_kernel(a.worker, a.build_dir, a.operator_keys_file, a.qemu_panel, a.define)
    elif a.cmd == 'stage':
        stage(a.template, a.kernel_build, a.worker, a.out, a.payload_id, a.usb_record, a.usb_record_sha256, a.put)
    else:
        w = build_worker(a.provider, a.compiler, a.work / 'worker')
        build_kernel(w['worker'], a.work / 'kernel', a.operator_keys_file, a.qemu_panel, a.define)
        stage(a.template, a.work / 'kernel', w['worker'], a.out, a.payload_id, a.usb_record,
              a.usb_record_sha256, a.put)


if __name__ == '__main__':
    main()
