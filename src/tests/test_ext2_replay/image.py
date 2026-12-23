"""ext2 images as e2fsprogs sees them: fixtures, trees, checks and damage."""
import ctypes
import os
import shutil
import stat
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'scripts'))
from ext2_image_export import Source  # noqa: E402

# Free blocks of every fixture hold this byte: a file that shows it shows what
# an earlier owner of the block left on the disk.
STALE = 0xdb
STALE_RUN = bytes([STALE]) * 16

# name: (MiB, mkfs arguments). The first is the system and encrypted volume
# layout; the last is what Linux puts on a USB stick.
FIXTURES = {
    '4k': (16, ['-b', '4096', '-I', '128', '-N', '1024', '-g', '1024', '-O', 'none,filetype,sparse_super,large_file']),
    '1k': (12, ['-b', '1024', '-I', '128', '-N', '1024', '-g', '1024', '-O', 'none,filetype,sparse_super,large_file']),
    'linux': (16, ['-b', '4096', '-I', '256', '-N', '1024']),
}
FAKE = {'E2FSPROGS_FAKE_TIME': '1700000000', 'PATH': os.environ['PATH']}


def library():
    """libext2fs beside the debugfs on PATH (nix keeps it off the default path)."""
    if os.environ.get('BROOK_EXT2_LIBRARY'):
        return os.environ['BROOK_EXT2_LIBRARY']
    ldd = subprocess.run(['ldd', os.path.realpath(shutil.which('debugfs'))], capture_output=True, text=True).stdout
    return next((line.split('=>')[1].split()[0] for line in ldd.splitlines() if 'libext2fs' in line), None)


def make(path, name, tree=None):
    mib, arguments = FIXTURES[name]
    make_custom(path, mib << 20, arguments, tree)


def make_custom(path, size, arguments, tree=None, blocks=None):
    """blocks: the exact number; mke2fs rounds a number it finds itself down."""
    with open(path, 'wb') as out:
        out.truncate(size)
    subprocess.run(['mkfs.ext2', '-q', '-F', '-m', '0', '-U', '6b1f6d0e-3c4a-4e0b-9d5c-0123456789ab',
                    '-E', 'root_owner=0:0,hash_seed=0f1e2d3c-4b5a-4978-8695-a4b3c2d1e0f9', *arguments,
                    *(['-d', str(tree)] if tree else []), str(path), *([str(blocks)] if blocks else [])],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=FAKE)
    data = bytearray(Path(path).read_bytes())
    for block in free_blocks(data):
        size = Super(data).block
        data[block * size:(block + 1) * size] = bytes([STALE]) * size
    Path(path).write_bytes(data)


class Super:
    def __init__(self, data):
        read = lambda at: struct.unpack_from('<I', data, 1024 + at)[0]
        self.inodes, self.blocks, self.first = read(0), read(4), read(20)
        self.block, self.per_group, self.inodes_per_group = 1024 << read(24), read(32), read(40)
        self.inode_size = struct.unpack_from('<H', data, 1024 + 88)[0]
        self.descriptors = (self.first + 1) * self.block
        self.groups = -(-(self.blocks - self.first) // self.per_group)

    def descriptor(self, data, group):
        """block bitmap, inode bitmap, inode table"""
        return struct.unpack_from('<III', data, self.descriptors + group * 32)

    def inode_offset(self, data, number):
        group, index = divmod(number - 1, self.inodes_per_group)
        return self.descriptor(data, group)[2] * self.block + index * self.inode_size


def free_blocks(data):
    sb = Super(data)
    for group in range(sb.groups):
        bitmap = sb.descriptor(data, group)[0] * sb.block
        first = sb.first + group * sb.per_group
        for bit in range(min(sb.per_group, sb.blocks - first)):
            if not data[bitmap + bit // 8] >> (bit % 8) & 1:
                yield first + bit


class Reader(Source):
    """The exporter's libext2fs reader, without its limits on what may be packed."""

    def __init__(self, path):
        super().__init__(str(path), library())

    def inode(self, number):
        raw = ctypes.create_string_buffer(self.inode_bytes)
        self.check(self.lib.ext2fs_read_inode_full(self.fs, number, raw, self.inode_bytes), 'read inode')
        data = raw.raw
        mode, uid, size = struct.unpack_from('<HHI', data)
        gid, links = struct.unpack_from('<HH', data, 24)
        if stat.S_ISREG(mode):
            size |= struct.unpack_from('<I', data, 108)[0] << 32
        high = struct.unpack_from('<HH', data, 120)
        return dict(ino=number, mode=mode, uid=uid | high[0] << 16, gid=gid | high[1] << 16, size=size, links=links), data


KINDS = {stat.S_IFREG: 'file', stat.S_IFDIR: 'dir', stat.S_IFLNK: 'symlink', stat.S_IFIFO: 'fifo', stat.S_IFSOCK: 'socket'}


def tree(path):
    """The same shape as Model.tree(), read through libext2fs."""
    reader, out = Reader(path), {}

    def walk(number, name):
        meta, raw = reader.inode(number)
        kind = KINDS.get(stat.S_IFMT(meta['mode']), 'other')
        body = None
        if kind == 'file':
            body = b''.join(reader.chunks(number, meta['size']))
        elif kind == 'symlink':
            body = os.fsdecode(reader.symlink(meta, raw))
        if name:
            out[name] = (kind, meta['mode'] & 0o7777, meta['uid'], meta['gid'], meta['links'], body)
        if kind == 'dir':
            for leaf, child in reader.children(number):
                full = name + '/' + os.fsdecode(leaf)
                if full != '/lost+found':
                    walk(child, full)
    try:
        walk(2, '')
    finally:
        reader.close()
    return out


def e2fsck(path, *arguments):
    ran = subprocess.run(['e2fsck', *arguments, str(path)], capture_output=True, text=True, timeout=300,
                         stdin=subprocess.DEVNULL)
    return ran.returncode, ran.stdout + ran.stderr


def debugfs(path, *commands, write=False):
    arguments = ['debugfs'] + (['-w'] if write else []) + ['-f', '-', str(path)]
    return subprocess.run(arguments, input='\n'.join(commands) + '\n', capture_output=True, text=True, timeout=60).stdout
