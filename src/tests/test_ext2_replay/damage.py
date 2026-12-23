"""Damaged images: the driver may refuse them or report errors; it may not
stop, hang or touch memory it does not own. Run with an address-sanitizer build.

reference/damage-cpp.txt, if there is one, names cases the C++ driver does not
survive yet. A port must survive every case: --variant <name> allows none.
"""
import os
import random
import struct
import subprocess
import tempfile
import time
from pathlib import Path

import image


SUPER = {'inodes': (0, 'I'), 'blocks': (4, 'I'), 'first': (20, 'I'), 'log_block': (24, 'I'), 'per_group': (32, 'I'),
         'inodes_per_group': (40, 'I'), 'magic': (56, 'H'), 'revision': (76, 'I'), 'inode_size': (88, 'H'), 'incompat': (96, 'I'),
         'ro_compat': (100, 'I')}


def superblock(field, value):
    at, kind = SUPER[field]
    return lambda data, files: struct.pack_into('<' + kind, data, 1024 + at, value)


def descriptor(group, field, value):
    """field: 0 block bitmap, 1 inode bitmap, 2 inode table"""
    return lambda data, files: struct.pack_into('<I', data, image.Super(data).descriptors + group * 32 + field * 4, value)


def free_count(group, at, value):
    return lambda data, files: struct.pack_into('<H', data, image.Super(data).descriptors + group * 32 + at, value)


def inode(name, at, kind, value):
    def change(data, files):
        struct.pack_into('<' + kind, data, image.Super(data).inode_offset(data, files[name]) + at, value)
    return change


def pointer(name, slot, value):
    return inode(name, 40 + slot * 4, 'I', value)


def self_loop(name, slot):
    """An indirect block whose every pointer is the block itself."""
    def change(data, files):
        sb = image.Super(data)
        at = sb.inode_offset(data, files[name]) + 40 + slot * 4
        block = struct.unpack_from('<I', data, sb.inode_offset(data, files['large']) + 40 + 12 * 4)[0]
        struct.pack_into('<I', data, at, block)
        data[block * sb.block:(block + 1) * sb.block] = struct.pack('<I', block) * (sb.block // 4)
    return change


def entry(at, kind, value, position=24):
    """The directory entry at a byte position of /tree's first block (24: after '.' and '..')."""
    def change(data, files):
        sb = image.Super(data)
        block = struct.unpack_from('<I', data, sb.inode_offset(data, files['tree']) + 40)[0]
        struct.pack_into('<' + kind, data, block * sb.block + position + at, value)
    return change


def no_padding(data, files):
    """The bits past the end of the last group's block bitmap read as free."""
    sb = image.Super(data)
    bitmap = sb.descriptor(data, sb.groups - 1)[0] * sb.block
    used = sb.blocks - sb.first - (sb.groups - 1) * sb.per_group
    for bit in range(used, sb.per_group):
        data[bitmap + bit // 8] &= ~(1 << bit % 8) & 255


def full_and_short(field, bitmap):
    """More bits per group than a bitmap block holds, and every bit in it used:
    the search for a free bit walks past the block."""
    def change(data, files):
        sb = image.Super(data)
        for group in range(sb.groups):
            at = sb.descriptor(data, group)[bitmap] * sb.block
            data[at:at + sb.block] = b'\xff' * sb.block
        superblock('blocks', 1 << 18)(data, files)
        superblock(field, 1 << 17)(data, files)
        # Nothing but the size of the bitmap is wrong: the inode count fits the groups.
        sb = image.Super(data)
        groups = (sb.blocks - sb.first - 1) // sb.per_group + 1
        inodes_per_group = struct.unpack_from('<I', data, 1024 + 40)[0]
        superblock('inodes', groups * inodes_per_group)(data, files)
    return change


CASES = {
    'per-group-zero': superblock('per_group', 0),
    'per-group-one': superblock('per_group', 1),
    'per-group-past-bitmap': superblock('per_group', 1 << 17),
    'per-group-huge': superblock('per_group', 0xffffffff),
    'inodes-per-group-zero': superblock('inodes_per_group', 0),
    'inodes-per-group-past-bitmap': superblock('inodes_per_group', 1 << 17),
    'block-bitmap-too-short': full_and_short('per_group', 0),
    'inode-bitmap-too-short': full_and_short('inodes_per_group', 1),
    'inode-size-zero': superblock('inode_size', 0),
    'inode-size-small': superblock('inode_size', 64),
    'inode-size-large': superblock('inode_size', 0xffff),
    'block-size-128k': superblock('log_block', 7),
    'block-size-shift-31': superblock('log_block', 31),
    'blocks-huge': superblock('blocks', 0xffffffff),
    'blocks-past-device': superblock('blocks', 1 << 20),
    'blocks-few': superblock('blocks', 1),
    'blocks-none': superblock('blocks', 0),
    'first-block-large': superblock('first', 3000),
    'first-block-huge': superblock('first', 0xffffffff),
    'inodes-huge': superblock('inodes', 0xffffffff),
    'extents-feature': superblock('incompat', 0x42),
    'journal-to-replay': superblock('incompat', 0x06),
    'metadata-checksums': superblock('ro_compat', 0x403),
    'bitmap-block-zero': descriptor(0, 0, 0),
    'bitmap-past-device': descriptor(0, 0, 0xfffffff0),
    'inode-bitmap-past-device': descriptor(0, 1, 0xfffffff0),
    'inode-table-past-device': descriptor(0, 2, 0xfffffff0),
    'inode-table-block-zero': descriptor(0, 2, 0),
    'free-blocks-wrong': free_count(1, 12, 0xffff),
    'free-inodes-wrong': free_count(1, 14, 0xffff),
    'bitmap-without-padding': no_padding,
    'root-is-a-file': inode('/', 0, 'H', 0o100644),
    'root-size-huge': inode('/', 4, 'I', 0xfffff000),
    'directory-size-odd': inode('tree', 4, 'I', 5000),
    'directory-size-zero': inode('tree', 4, 'I', 0),
    'directory-hole': pointer('tree', 0, 0),
    'directory-block-past-device': pointer('tree', 0, 0xfffffff0),
    'file-block-past-device': pointer('small', 0, 0xfffffff0),
    'file-size-huge': inode('small', 108, 'I', 0xffffffff),
    'file-blocks-wrong': inode('large', 28, 'I', 0),
    'file-links-zero': inode('small', 26, 'H', 0),
    'indirect-past-device': pointer('large', 12, 0xfffffff0),
    'indirect-loop': self_loop('large', 12),
    'triple-indirect-loop': self_loop('large', 14),
    'symlink-size-huge': inode('link', 4, 'I', 0xffffffff),
    'symlink-size-4096': inode('link', 4, 'I', 4096),
    'entry-length-zero': entry(4, 'H', 0),
    'entry-length-odd': entry(4, 'H', 13),
    'entry-length-past-block': entry(4, 'H', 0xfffc),
    'entry-name-past-entry': entry(6, 'B', 255),
    'entry-inode-huge': entry(0, 'I', 0xffffffff),
    'entry-inode-past-table': entry(0, 'I', 5000),
    'entry-is-its-parent': entry(0, 'I', 2),
    'entry-name-has-slash': entry(8, 'B', ord('/')),
    'entry-name-has-nul': entry(8, 'B', 0),
}


def base(scratch, name):
    source = Path(tempfile.mkdtemp(dir=scratch))
    tree = source / 'tree'
    tree.mkdir()
    (tree / 'small').write_bytes(b's' * 3000)
    (tree / 'large').write_bytes(b'L' * 400000)
    (tree / 'link').symlink_to('small')
    (tree / 'slow').symlink_to('x' * 200)
    (tree / 'sub').mkdir()
    for i in range(20):
        (tree / 'sub' / f'file{i}').write_bytes(b'f' * i)
    path = scratch / f'damage-{name}.img'
    image.make(path, name, source)
    files = {'/': 2}
    reader = image.Reader(path)
    files['tree'] = reader.resolve('/tree')
    for leaf in ('small', 'large', 'link', 'slow'):
        files[leaf] = dict(reader.children(files['tree']))[leaf.encode()]
    reader.close()
    return path.read_bytes(), files


def layouts(bench):
    """The other direction: volumes that mkfs.ext2 makes must still mount."""
    chance, count = random.Random('layouts'), 0
    for number in range(40):
        block = chance.choice([1024, 2048, 4096])
        size = chance.randrange(300, 20000) * 1024
        arguments = ['-b', str(block), '-I', str(chance.choice([128, 256]))]
        if chance.random() < 0.5:
            arguments += ['-g', str(chance.randrange(1, block) * 8 if block > 1024 else chance.randrange(64, 1025) * 8)]
        if chance.random() < 0.5:
            arguments += ['-N', str(chance.randrange(16, 4000))]
        if chance.random() < 0.3:
            arguments += ['-O', 'none,filetype,sparse_super,large_file']
        path = bench.scratch / 'layout.img'
        try:
            image.make_custom(path, size, arguments)
        except subprocess.CalledProcessError:
            continue                              # mkfs.ext2 itself refuses some combinations
        count += 1
        ran = subprocess.run([bench.arguments.binary, 'walk', str(path), '1', str(path) + '.out'], capture_output=True, text=True, timeout=60)
        # The script in main.cpp removes two files these volumes do not have.
        if ran.returncode or not ran.stdout.startswith('mounted') or 'unmount=0' not in ran.stdout:
            bench.fail(f'layout {arguments} of {size} bytes: {ran.stdout.strip()} {ran.stderr[-300:]}')
        elif image.e2fsck(str(path) + '.out', '-fn')[0]:
            bench.fail(f'layout {arguments} of {size} bytes: e2fsck -fn finds errors')
    print(f'layouts: {count} volumes mounted, written and checked')
    if count < 25:
        bench.fail(f'only {count} layouts were tried')
    ran = subprocess.run([bench.arguments.binary, 'bounds', str(bench.fixture('4k'))], capture_output=True, text=True)
    if ran.returncode or 'bounds kept' not in ran.stdout:
        bench.fail(f'bitmap bounds: {ran.stdout.strip()} {ran.stderr[-600:]}')


# Sizes that cannot be right: such a volume must not be mounted at all.
REFUSED = {'per-group-zero', 'per-group-one', 'per-group-past-bitmap', 'per-group-huge', 'inodes-per-group-zero',
           'inodes-per-group-past-bitmap', 'block-bitmap-too-short', 'inode-bitmap-too-short', 'inode-size-zero',
           'inode-size-small', 'inode-size-large', 'block-size-128k', 'block-size-shift-31', 'blocks-huge', 'blocks-few',
           'blocks-none', 'first-block-large', 'first-block-huge', 'inodes-huge'}


def run(bench):
    environment = dict(os.environ, ASAN_OPTIONS='allocator_may_return_null=1:detect_leaks=0:abort_on_error=0')
    reference = image.ROOT / 'src/tests/test_ext2_replay/reference/damage-cpp.txt'
    allowed = set()
    if bench.arguments.variant == 'cpp' and reference.exists():
        allowed = {line.split(':')[0] for line in reference.read_text().splitlines()}
    # ctest runs the cases in parts side by side; each part starts with the undamaged volume.
    part, parts = map(int, bench.arguments.part.split('/'))
    cases = [('undamaged', lambda data, files: None), *list(CASES.items())[part - 1::parts]]
    seen, count = [], 0
    for fixture in ('4k', '1k'):
        clean, files = base(bench.scratch, fixture)
        for case, change in cases:
            for writes in (0, 1):
                label = f'{fixture}/{case}/{"write" if writes else "read"}'
                if bench.arguments.only not in label:
                    continue
                data = bytearray(clean)
                change(data, files)
                path = bench.scratch / 'damaged.img'
                path.write_bytes(data)
                count += 1
                began = time.monotonic()
                try:
                    ran = subprocess.run([bench.arguments.binary, 'walk', str(path), str(writes), str(path) + '.out'],
                                         capture_output=True, text=True, timeout=60, env=environment)
                    said, reason = ran.stdout.strip(), None
                    if ran.returncode:
                        lines = [l for l in ran.stderr.splitlines() if 'ERROR' in l or 'runtime error' in l or 'Assert' in l]
                        where = [l.split(' in ')[1].split(' /')[0].split('(')[0] for l in ran.stderr.splitlines() if ' in brook::' in l][:1]
                        reason = ' '.join([*(lines or [f'exit {ran.returncode}'])[:1], *where])[:220]
                except subprocess.TimeoutExpired:
                    said, reason = '', 'still running after 60 s'
                if case == 'undamaged' and (reason or 'errors=0 unmount=0' not in said):
                    bench.fail(f'{label}: {said} {reason}')
                if case in REFUSED and said != 'refused' and not reason:
                    reason = 'mounted a volume whose sizes are impossible'
                if case in ('extents-feature', 'journal-to-replay') and said != 'refused' and not reason:
                    reason = 'mounted a volume with features the driver does not know'
                if case == 'metadata-checksums' and not reason:
                    changed = Path(str(path) + '.out').read_bytes() != data if said.startswith('mounted') else None
                    if changed is not False or 'unmount=0' not in said:
                        reason = 'refused a volume it can read' if changed is None else 'wrote to a volume whose checksums it does not maintain'
                if reason:
                    seen.append(f'{label}: {reason}')
                    if label not in allowed and not bench.arguments.record:
                        bench.fail(seen[-1])
                elif label in allowed:
                    bench.fail(f'{label}: survives now; take it out of {reference.name}')
                if bench.arguments.keep:
                    print(f'{label}: {reason or said} ({time.monotonic() - began:.1f} s)')
    if bench.arguments.record:
        import re
        reference.write_text('\n'.join(re.sub(r'0x[0-9a-f]+|==\d+==|\S*/src/', '', line) for line in seen) + '\n')
    print(f'damage: {count} runs, {len(seen)} not survived, part {part} of {parts} ({len(cases) - 1} of {len(CASES)} cases)')
