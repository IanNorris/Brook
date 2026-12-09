#!/usr/bin/env python3
"""Assemble an RTX USB system disk as a regular file (no block devices).

Ported from the 8 Dec inert-fixture USB recipe (notes/m5/hw/inert-fixture-d17234c0-usb).

make_disk.py layout OUT_DIR STORE.IMG DISK_SECTORS
  -> OUT_DIR/DISK.IMG (GPT, p1 empty FAT32 BROOK_RTX, p2 = grown store), layout.json
make_disk.py record DISK DISK_SECTORS
  -> prints the brook-ssd-system/1 stopped-media record for a stopped disk image
make_disk.py overlay BASE_DISK OVERLAY.qcow2 SET_DIR
  -> creates a qcow2 overlay on BASE_DISK and writes the set's five boot files
     into p1 of the overlay only (BASE_DISK is never opened for writing)

Use the overlay form for QEMU runs; the shared base image must stay pristine.
"""
import hashlib, json, os, struct, subprocess, sys, tempfile, uuid, zlib
from pathlib import Path

SECTOR = 512
ESP_FIRST, ESP_SECTORS = 2048, 524288
P2_FIRST = ESP_FIRST + ESP_SECTORS
ESP_TYPE = 'c12a7328-f81f-11d2-ba4b-00a0c93ec93b'
LINUX_TYPE = '0fc63daf-8483-4772-8e79-3d69d8477de4'
OLD_IDS = {'613bfa53-a0b6-4ad7-b2cd-73112dfecb70', 'c191d979-f4d7-515f-aba2-8e536ecf4ffd'}
FILES = ['EFI/BOOT/BOOTX64.EFI', 'BROOK.CFG', 'KERNEL/BROOK.ELF', 'INITRD.IMG', 'SET.BIN']


def run(*a, **k):
    return subprocess.run(list(map(str, a)), check=True, **k)


def sha(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def guid(b):
    return str(uuid.UUID(bytes_le=bytes(b)))


def read_gpt(disk, lba):
    with open(disk, 'rb') as f:
        f.seek(lba * SECTOR); h = f.read(92)
        assert h[:8] == b'EFI PART', 'no GPT header at %d' % lba
        crc = struct.unpack_from('<I', h, 16)[0]
        assert zlib.crc32(h[:16] + b'\0' * 4 + h[20:92]) == crc, 'header crc'
        cur, alt, first, last = struct.unpack_from('<QQQQ', h, 24)
        dguid = guid(h[56:72])
        elba, n, esz, ecrc = struct.unpack_from('<QIII', h, 72)
        f.seek(elba * SECTOR); ents = f.read(n * esz)
        assert zlib.crc32(ents) == ecrc, 'entries crc'
    parts = []
    for i in range(n):
        e = ents[i * esz:(i + 1) * esz]
        if e[:16] == b'\0' * 16:
            continue
        s, t = struct.unpack_from('<QQ', e, 32)
        parts.append({'entry': i + 1, 'type': guid(e[:16]), 'guid': guid(e[16:32]), 'first': s,
                      'sectors': t - s + 1, 'name': e[56:128].decode('utf-16-le').rstrip('\0')})
    return {'cur': cur, 'alt': alt, 'first_usable': first, 'last_usable': last, 'disk_guid': dguid,
            'entries': n, 'entry_bytes': esz, 'parts': parts}


def ext2_info(img):
    out = subprocess.check_output(['dumpe2fs', '-h', str(img)], text=True, stderr=subprocess.DEVNULL)
    kv = {}
    for line in out.splitlines():
        if ':' in line:
            k, v = line.split(':', 1); kv[k.strip()] = v.strip()
    return kv


def layout(out, store, disk_sectors):
    out = Path(out); disk = out / 'DISK.IMG'
    last_usable = disk_sectors - 34
    p2_sectors = (last_usable + 1 - P2_FIRST) // 2048 * 2048
    p2_bytes = p2_sectors * SECTOR
    assert p2_sectors % 8 == 0 and P2_FIRST + p2_sectors <= 2 ** 32
    ids = [str(uuid.uuid4()) for _ in range(3)]
    fs_uuid = ext2_info(store)['Filesystem UUID']
    if fs_uuid in OLD_IDS or fs_uuid in ids:
        raise SystemExit('store UUID collides with an old/new ID')
    # Grow the store (private regular file) to the exact p2 extent.
    grown = out / 'p2.img'
    run('cp', '--reflink=auto', '--sparse=always', store, grown)
    with open(grown, 'r+b') as f:
        f.truncate(p2_bytes)
    run('resize2fs', grown, str(p2_bytes // 4096))
    with open(out / 'e2fsck-p2.log', 'w') as log:
        run('e2fsck', '-fn', grown, stdout=log, stderr=subprocess.STDOUT)
    # ESP
    esp = out / 'p1.img'
    with open(esp, 'wb') as f:
        f.truncate(ESP_SECTORS * SECTOR)
    run('mkfs.fat', '-F', '32', '-n', 'BROOK_RTX', esp, capture_output=True)
    # Disk
    with open(disk, 'wb') as f:
        f.truncate(disk_sectors * SECTOR)
    script = (f'label: gpt\nlabel-id: {ids[0]}\nfirst-lba: 2048\nlast-lba: {last_usable}\n'
              f'start={ESP_FIRST},size={ESP_SECTORS},type=U,uuid={ids[1]},name="BROOK_RTX"\n'
              f'start={P2_FIRST},size={p2_sectors},type=L,uuid={ids[2]},name="BROOK_SYSTEM"\n')
    run('sfdisk', '--no-reread', '--no-tell-kernel', disk, input=script, text=True, capture_output=True)
    run('dd', f'if={esp}', f'of={disk}', 'bs=1M', f'seek={ESP_FIRST * SECTOR}', 'oflag=seek_bytes',
        'conv=notrunc,sparse', 'status=none')
    run('dd', f'if={grown}', f'of={disk}', 'bs=4M', f'seek={P2_FIRST * SECTOR}', 'oflag=seek_bytes',
        'conv=notrunc,sparse', 'status=none')
    os.unlink(grown); os.unlink(esp)
    json.dump({'disk_sectors': disk_sectors, 'ids': ids}, open(out / 'layout.json', 'w'), indent=2)
    print('LAYOUT_OK', disk)


def readback(disk_or_dev, disk_sectors, mounted=False):
    """Build the brook-ssd-system/1 record from a stopped disk (image or device)."""
    pri = read_gpt(disk_or_dev, 1)
    bak = read_gpt(disk_or_dev, disk_sectors - 1)
    assert pri['alt'] == disk_sectors - 1 and bak['cur'] == disk_sectors - 1
    assert pri['parts'] == bak['parts'] and pri['disk_guid'] == bak['disk_guid']
    p1, p2 = pri['parts']
    assert [p1['entry'], p2['entry']] == [1, 2]
    # Extract the partitions to files for filesystem checks.
    tmp = Path(os.environ.get('RB_TMP', '.'))
    p2img = tmp / 'rb-p2.img'; p1img = tmp / 'rb-p1.img'
    for part, img in ((p1, p1img), (p2, p2img)):
        run('dd', f'if={disk_or_dev}', f'of={img}', 'bs=4M', f'skip={part["first"] * SECTOR}',
            f'count={part["sectors"] * SECTOR}', 'iflag=skip_bytes,count_bytes', 'conv=sparse', 'status=none')
    fsck = subprocess.run(['e2fsck', '-fn', str(p2img)], capture_output=True, text=True)
    kv = ext2_info(p2img)
    label = subprocess.check_output(['fatlabel', str(p1img)], text=True).strip()
    blkid = subprocess.check_output(['blkid', '-p', '-o', 'export', str(p1img)], text=True)
    feats = kv['Filesystem features'].split()
    rec = {
        'format': 'brook-ssd-system/1', 'source': 'stopped-media-verified/1', 'transport': 'usb',
        'mounted': mounted, 'gpt_copies_match': True, 'logical_sector_bytes': SECTOR,
        'gpt_entry_count': pri['entries'], 'gpt_entry_bytes': pri['entry_bytes'],
        'used_partition_entries': [1, 2], 'fresh_ids_verified': True,
        'disk_sectors': disk_sectors, 'disk_guid': pri['disk_guid'],
        'esp_type_guid': p1['type'], 'esp_entry': 1,
        'esp_fs_type': 'vfat' if 'TYPE=vfat' in blkid else 'unknown', 'esp_label': label,
        'esp_guid': p1['guid'], 'esp_first_lba': p1['first'], 'esp_sectors': p1['sectors'],
        'partition_type_guid': p2['type'], 'partition_entry': 2, 'partition_name': p2['name'],
        'partition_guid': p2['guid'], 'first_lba': p2['first'], 'sectors': p2['sectors'],
        'fs_type': 'ext2', 'fs_uuid': kv['Filesystem UUID'], 'fs_revision': int(kv['Filesystem revision #'].split()[0]),
        'fs_block_bytes': int(kv['Block size']), 'fs_inode_bytes': int(kv['Inode size']),
        'fs_blocks_per_group': int(kv['Blocks per group']), 'fs_reserved_blocks': int(kv['Reserved block count']),
        'fs_inode_count': int(kv['Inode count']), 'fs_inodes_per_group': int(kv['Inodes per group']),
        'fs_blocks': int(kv['Block count']), 'fs_state': kv['Filesystem state'],
        'fs_features': feats, 'fsck_exit': fsck.returncode,
    }
    assert rec['fs_blocks'] * 4096 == p2['sectors'] * SECTOR, 'ext2 does not fill p2'
    ids = {rec['disk_guid'], rec['esp_guid'], rec['partition_guid'], rec['fs_uuid']}
    assert len(ids) == 4 and not ids & OLD_IDS, 'IDs not fresh/distinct'
    rec['_free_blocks'] = int(kv['Free blocks']); rec['_free_inodes'] = int(kv['Free inodes'])
    os.unlink(p2img)
    return rec, p1img


def esp_overlay(base, overlay, set_dir):
    """qcow2 overlay on BASE with the set's boot files in p1; BASE stays read-only."""
    base = Path(base).resolve(strict=True); overlay = Path(overlay); set_dir = Path(set_dir)
    if overlay.exists():
        raise SystemExit(f'{overlay} exists')
    run('sha256sum', '-c', '--quiet', 'SHA256SUMS', cwd=set_dir)
    pri = read_gpt(base, 1)
    p1 = pri['parts'][0]
    assert p1['type'] == ESP_TYPE and p1['first'] == ESP_FIRST and p1['sectors'] == ESP_SECTORS, p1
    with tempfile.TemporaryDirectory(prefix='rtx-usb-esp-', dir=overlay.parent) as tmp:
        esp = Path(tmp) / 'p1.img'
        run('dd', f'if={base}', f'of={esp}', 'bs=4M', f'skip={ESP_FIRST * SECTOR}', f'count={ESP_SECTORS * SECTOR}',
            'iflag=skip_bytes,count_bytes', 'conv=sparse', 'status=none')
        env = dict(os.environ, MTOOLS_SKIP_CHECK='1')
        img = str(esp)
        have = {e.casefold() for e in subprocess.check_output(['mdir', '-/', '-b', '-i', img, '::'], text=True,
                                                               env=env).split()}
        for d in ('EFI', 'EFI/BOOT', 'KERNEL'):
            if f'::/{d}/'.casefold() not in have:
                run('mmd', '-i', img, '::' + d, env=env)
        for f in FILES:
            run('mcopy', '-o', '-i', img, set_dir / f, '::' + f, env=env)
        run('fsck.fat', '-n', img, stdout=subprocess.DEVNULL)
        got = {}
        for f in FILES:
            data = subprocess.check_output(['mtype', '-i', img, '::' + f], env=env)
            got[f] = hashlib.sha256(data).hexdigest()
            assert got[f] == sha(set_dir / f), 'readback mismatch ' + f
        run('qemu-img', 'create', '-q', '-f', 'qcow2', '-F', 'raw', '-b', base, overlay)
        run('qemu-io', '-f', 'qcow2', '-c', f'write -s {esp} {ESP_FIRST * SECTOR} {ESP_SECTORS * SECTOR}', overlay,
            stdout=subprocess.DEVNULL)
        # Read p1 back through the overlay (ESP_FIRST * 512 is exactly 1 MiB).
        back = Path(tmp) / 'p1-back.img'
        assert ESP_FIRST * SECTOR == 1 << 20 and ESP_SECTORS * SECTOR % (1 << 20) == 0
        # qemu-img dd (10.x) treats count as the end block, skip included; ask for
        # skip+n and trim, so a future skip-relative count gives the same bytes.
        run('qemu-img', 'dd', '-f', 'qcow2', '-O', 'raw', 'bs=1M', 'skip=1',
            f'count={(ESP_SECTORS * SECTOR >> 20) + 1}', f'if={overlay}', f'of={back}')
        with open(back, 'r+b') as f:
            f.truncate(ESP_SECTORS * SECTOR)
        assert sha(back) == sha(esp), 'overlay p1 readback mismatch'
    print(json.dumps({'overlay': str(overlay), 'base': str(base), 'esp_files': got}, indent=2))
    return got


if __name__ == '__main__':
    cmd = sys.argv[1]
    if cmd == 'layout':
        layout(sys.argv[2], sys.argv[3], int(sys.argv[4]))
    elif cmd == 'record':
        rec, _ = readback(sys.argv[2], int(sys.argv[3]))
        print(json.dumps(rec, indent=2))
    elif cmd == 'overlay':
        esp_overlay(sys.argv[2], sys.argv[3], sys.argv[4])
    else:
        raise SystemExit(__doc__)
