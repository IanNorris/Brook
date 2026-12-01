#!/usr/bin/env python3
"""Exercise legacy or catalog boot selection on a disposable guarded Dell ESP."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from hardware_update_protocol import record
from test_recovery_menu_boot import boot

IDENTITY = ('01' + '00' * 15 + '02' + '00' * 15 + '03' + '00' * 15)
MEDIA_OFFSET = 2048 * 512


def put(media, name, source):
    subprocess.run(['mcopy', '-o', '-i', media, str(source), '::/' + name], check=True)


def seal(data, at):
    struct.pack_into('<I', data, at, zlib.crc32(data[:at]))
    return data


def health(selectors, slots):
    sector = bytearray(512)
    struct.pack_into('<8sQ32s', sector, 0, b'BRKSLT01', 1, hashlib.sha256(IDENTITY.encode()).digest())
    for bank_index, slot, starts in slots:
        struct.pack_into('<Q32sII', sector, 48 + 48 * bank_index,
                         41 + slot, hashlib.sha256(selectors[slot]).digest(), starts, 0)
    return seal(sector, 508) + bytes(512)


def catalog_table(kernel, initrd, generation, active, trial):
    header = struct.pack('<8sQQQQI20x', b'BRKCAT01', generation, 3, active, trial, 2)
    kernel_hash = hashlib.sha256(kernel).digest()
    initrd_hash = hashlib.sha256(initrd).digest()
    rows = bytearray()
    for slot_id, order in ((10, 1), (11, 2), (12, 0)):
        name = f'fixture-{slot_id}'.encode()
        rows += struct.pack('<QQQQQQQ32s32s48s32s48s8x', slot_id, 1700000000 if order else 0,
                            order, 1699999999, len(kernel), len(initrd), 0, kernel_hash,
                            initrd_hash, name, b'catalog', b'fixture')
    body = header + rows
    return body + hashlib.sha256(body).digest()


def catalog_boots(disk, media, firmware, output, kernel, initrd, blob, accelerator):
    for directory in ('SETS', *(f'SETS/{n:016x}' for n in (10, 11, 12))):
        subprocess.run(['mmd', '-i', media, '::/' + directory], check=True)
    for slot_id in (10, 11, 12):
        put(media, f'SETS/{slot_id:016x}/KERNEL.ELF', kernel)
        put(media, f'SETS/{slot_id:016x}/INITRD.IMG', initrd)
    k, i = kernel.read_bytes(), initrd.read_bytes()
    old = catalog_table(k, i, 3, 10, 0)
    trial = catalog_table(k, i, 4, 12, 4)
    blob('BOOT0.TBL', old)
    blob('BOOT1.TBL', trial)
    ticket = f'SETS/{12:016x}/TRY{4:016x}'
    blob(ticket + '.BIN', struct.pack('<QQ', 4, 12))
    stamp = struct.pack('<8sQQQ32s32s', b'BRKAPR01', 10, 1700000100, 2,
                        hashlib.sha256(k).digest(), hashlib.sha256(i).digest())
    stamp += hashlib.sha256(stamp).digest()

    stages = []
    for phase, marker, snapshot in (
            ('uncommitted-migration', 'Brook update generation 43 verified', True),
            ('catalog-trial', 'Brook catalog boot slot 0x000000000000000C trial', False),
            ('catalog-approved-fallback', 'Brook catalog boot slot 0x000000000000000A verified', True),
            ('catalog-torn-approval', 'Brook catalog boot slot 0x000000000000000B verified', True),
            ('catalog-torn-newest', 'Brook catalog boot slot 0x000000000000000A verified', True)):
        if phase == 'catalog-trial':
            blob('BOOTCAT.OK', b'')
        if phase == 'catalog-approved-fallback':
            consumed = subprocess.check_output(['mtype', '-i', media, '::/' + ticket + '.RUN'])
            if consumed != struct.pack('<QQ', 4, 12):
                raise RuntimeError('UEFI did not durably consume the catalog trial ticket')
            blob('BOOTAPRV.BIN', stamp)
        if phase == 'catalog-torn-approval':
            blob('BOOTAPRV.BIN', stamp[:-7])
        if phase == 'catalog-torn-newest':
            blob('BOOT1.TBL', trial[:-11])
        work = output / phase
        work.mkdir()
        boot(disk, firmware, work, False, 'BOOT: complete, entering shell/scheduler', 90, True,
             sata_snapshot=snapshot, intermediate_marker=marker, failure_marker='*** KERNEL PANIC ***',
             accelerator=accelerator)
        stages.append({'phase': phase, 'serial': str(work / 'serial.log')})
    return stages


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True, type=Path)
    parser.add_argument('--loader', required=True, type=Path,
                        help='Guarded EFI loader built with this fixture identity and data check off')
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--catalog', action='store_true')
    parser.add_argument('--accelerator', choices=('kvm', 'tcg'), default='kvm')
    args = parser.parse_args()
    if subprocess.run(['pgrep', '-x', 'vmware-vmx'], stdout=subprocess.DEVNULL).returncode == 0:
        parser.error('VMware is active')
    output = args.output.resolve()
    output.mkdir(parents=True)
    probe = output / 'probe'
    env = dict(os.environ, BROOK_INITRD_KIB='8192')
    subprocess.run([sys.executable, str(ROOT / 'scripts/make_uefi_probe.py'), '--build', str(args.build.resolve()),
                    '--output', str(probe), '--display-width', '800', '--display-height', '600',
                    '--esp-min-mib', '160' if args.catalog else '64'], env=env, check=True)
    stub = probe / 'payload'
    kernel = stub / 'KERNEL/BROOK.ELF'
    initrd = stub / 'INITRD.IMG'
    disk = probe / 'probe.raw'
    media = f'{disk}@@{MEDIA_OFFSET}'
    put(media, 'EFI/BOOT/BOOTX64.EFI', args.loader.resolve())
    cfg = output / 'BROOK.CFG'
    policy = (stub / 'BROOK.CFG').read_text()
    cfg.write_text(policy.rstrip() + '\nUPDATE_SLOTS=1\n')
    put(media, 'BROOK.CFG', cfg)
    for name in ('UPDATES', 'UPDATES/A', 'UPDATES/B', 'UPDATES/C', 'RECOVERY'):
        subprocess.run(['mmd', '-i', media, '::/' + name], check=True)
    def blob(name, contents):
        file = output / Path(name).name
        file.write_bytes(contents)
        put(media, name, file)
    selectors = []
    for slot, letter in enumerate('ABC'):
        put(media, f'UPDATES/{letter}/KERNEL.ELF', kernel)
        put(media, f'UPDATES/{letter}/INITRD.IMG', initrd)
        metadata = record(41 + slot, slot, kernel.read_bytes(), initrd.read_bytes())
        selectors.append(metadata)
        blob(f'UPDATES/SELECT{slot}.BIN', metadata)
    for index in range(2):
        guard = bytearray(128)
        struct.pack_into('<8sQI', guard, 0, b'BRKRCV01', 1, 1)
        guard[24:72] = bytes.fromhex(IDENTITY)
        blob(f'RECOVERY/GUARD{index}.BIN', seal(guard, 124))
        blob(f'UPDATES/ROUTE{index}.BIN', bytes(128))
    blob('RECOVERY/BOOTSTAT.BIN', health(selectors, [(0, 0, 0), (1, 1, 0)]))
    blob('RECOVERY/BOOTST3.BIN', bytes(1024))
    firmware = output / 'firmware'
    firmware.mkdir()
    shutil.copyfile(os.environ['OVMF_CODE'], firmware / 'OVMF_CODE.fd')
    shutil.copyfile(os.environ['OVMF_VARS'], firmware / 'OVMF_VARS.fd')
    if args.catalog:
        stages = catalog_boots(disk, media, firmware, output, kernel, initrd, blob, args.accelerator)
        (output / 'verdict.json').write_text(json.dumps({'passed': True, 'stages': stages}, indent=2) + '\n')
        print('DELL_BOOT_CATALOG_QEMU_PASS')
        return
    stages = []
    for phase, generation in (('trial-c', 43), ('fallback-b', 42), ('promote-a', 41)):
        if phase == 'fallback-b':
            blob('RECOVERY/BOOTST3.BIN', health(selectors, [(0, 2, 2)]))
        if phase == 'promote-a':
            route = bytearray(128)
            struct.pack_into('<8sQQ32s', route, 0, b'BRKDLR01', 1, 43,
                             hashlib.sha256(selectors[0]).digest())
            blob('UPDATES/ROUTE0.BIN', seal(route, 124))
        work = output / phase
        work.mkdir()
        selected = f'Brook update generation {generation} verified'
        boot(disk, firmware, work, False, 'BOOT: complete, entering shell/scheduler', 60, True,
             sata_snapshot=True, intermediate_marker=selected, failure_marker='*** KERNEL PANIC ***',
             accelerator=args.accelerator)
        text = (work / 'serial.log').read_text(errors='replace')
        if phase == 'fallback-b' and not re.search(r'Brook guard fallback generation 42', text):
            raise RuntimeError('loader did not report the rollback')
        stages.append({'phase': phase, 'generation': generation, 'serial': str(work / 'serial.log')})
    (output / 'verdict.json').write_text(json.dumps({'passed': True, 'stages': stages}, indent=2) + '\n')
    print('DELL_THREE_SLOTS_QEMU_PASS')


if __name__ == '__main__':
    main()
