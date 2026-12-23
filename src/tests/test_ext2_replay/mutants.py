"""Does the bench notice? Builds the driver with one deliberate fault at a time
and requires the named command to fail.

    mutants.py <work dir> <compiler command...>

The compiler command is the one that builds test_ext2_replay, without -o; the
faulty driver is passed as -DEXT2_DRIVER_SOURCE. Not a ctest: run it when the
bench changes, and with the same faults in Rust when the port has the code.
"""
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
DRIVER = HERE.parents[2] / 'src/kernel/src/ext2_vfs.cpp'

# name, original, fault, the command that must notice it
MUTANTS = [
    ('pointers-before-data', '        // Data first, then leaf-before-parent pointers, then a single inode',
     None, 'check'),      # see special()
    ('no-flush-in-sync', '} else if(!io.Flush())return -5;\n        return 0;', '}\n        return 0;', 'power-cut'),
    ('sync-forgets-bitmaps', 'if (mnt->blockBitmapCache[g] && mnt->blockBitmapDirty[g]) {', 'if (false && mnt->blockBitmapDirty[g]) {', 'check'),
    ('stale-tail-after-shrink', 'memset(tail + off, 0, mnt->blockSize - off);', '(void)off;', 'check'),
    ('new-block-not-cleared', 'if (fresh) memset(blockBuf, 0, mnt->blockSize);', 'if (fresh) memset(blockBuf, 0, 1);', 'check'),
    ('truncate-frees-before-inode', '        if (!Ext2WriteInode(mnt, fp->inode, &inode)) break;\n        fp->inodeData = inode;\n        result = 0;',
     '        fp->inodeData = inode;\n        result = 0;', 'check'),
    ('entry-before-inode', '    Ext2WriteInode(mnt, newIno, &newData);\n\n    // Add entry to parent', '\n    // Add entry to parent', 'check'),
    ('rename-keeps-parent-links', '                --oldDir.i_links_count;\n                ++newDir.i_links_count;', '                ++newDir.i_links_count;', 'check'),
    ('no-rollback-when-full', '    bool Rollback() {', '    bool Rollback() { allocatedCount = 0; return true;', 'check'),
    ('osync-does-nothing', 'if (mode == VfsWriteSyncMode::Sync) return Ext2FsSyncReason(mnt, Ext2SyncReason::OSync);',
     'if (mode == VfsWriteSyncMode::Sync) return 0;', 'power-cut'),
    ('hint-not-lowered', '    if (mnt->nextFreeBlockHint && bit < mnt->nextFreeBlockHint[g])\n        mnt->nextFreeBlockHint[g] = bit;', '', 'check'),
    ('double-indirect-off-by-one', '    const uint32_t remainder = fileBlock % doubleSpan;', '    const uint32_t remainder = (fileBlock + 1) % doubleSpan;', 'check'),
]


def special(source):
    """Writes the pointers of an append before its data."""
    flush = '        if (!batch.Flush()) return -5;\n        Ext2SetInodeSize(&staged, offset + done + chunk);'
    start = '        uint32_t index=0;\n        uint64_t written=0;\n        if (headOffset) {'
    assert source.count(flush) == 1 and source.count(start) == 1
    return source.replace(flush, flush.split('\n', 1)[1]).replace(start, '        if (!batch.Flush()) return -5;\n' + start)


def main():
    work, compiler = Path(sys.argv[1]).resolve(), sys.argv[2:]
    work.mkdir(parents=True, exist_ok=True)
    original, missed = DRIVER.read_text(), []
    for name, old, new, command in MUTANTS:
        if new is None:
            source = special(original)
        else:
            assert original.count(old) == 1, f'{name}: the text to change occurs {original.count(old)} times'
            source = original.replace(old, new)
        faulty = work / f'{name}.cpp'
        faulty.write_text(source)
        binary = work / name
        subprocess.run([*compiler, '-Wno-error', '-w', f'-DEXT2_DRIVER_SOURCE="{faulty}"', '-o', str(binary)], check=True)
        ran = subprocess.run([sys.executable, str(HERE / 'run.py'), str(binary), command], capture_output=True, text=True)
        first = next((l for l in ran.stdout.splitlines() if l.startswith('FAIL')), ran.stderr[-200:])
        # A changed trace alone does not say why; name what else was seen.
        reasons = sorted({kind for kind, mark in (('trace', 'write trace differs'), ('tree', 'on disk'), ('e2fsck', 'e2fsck -fn'),
                          ('result', 'expected'), ('lost', 'no longer whole'), ('repair', 'e2fsck -fy'), ('double claim', 'claimed by'),
                          ('stopped', 'the driver stopped')) for l in ran.stdout.splitlines() if mark in l})
        print(f'{name}: {"noticed by " + command if ran.returncode else "MISSED"} ({", ".join(reasons)}): {first[:160]}', flush=True)
        if not ran.returncode:
            missed.append(name)
    print(f'mutants: {len(missed)} missed {missed}')
    return 1 if missed else 0


if __name__ == '__main__':
    sys.exit(main())
