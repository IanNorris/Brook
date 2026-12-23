"""Write-trace equivalence of the ext2 driver (see main.cpp).

Runs the scripted workload on two fixtures (4 KiB and 1 KiB blocks), written
directly, through the write-behind queue and as a cryptvol device, and requires the device-write trace of
every run to equal the committed reference: reference/<config>.txt holds the
summary line (record counts and SHA-256 of every record's offset, length and
bytes) and the running digest every 512 records.

    run.py <test binary>                  compare with the reference (ctest)
    run.py <test binary> --keep <dir>     also keep the trace dumps in <dir>
    run.py <test binary> --record         write the reference (see below)

The reference is the behaviour of the C++ driver at 07073755e, before any port
to Rust. --record is for creating it from that tree only; a change that alters the trace must be
fixed or reported, never recorded over. To see what changed, build this test at
the reference commit, run both builds with --keep, and diff the dumps:
    test_ext2_write_trace compare <reference dir>/<config>.trace <new dir>/<config>.trace
which prints the first differing record (index, offset, length, first byte).
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
# Mode 0 writes directly (USB sticks), 1 uses the write-behind queue (system
# disk option), 2 answers as cryptvol does: 1 MiB appends, 4096-operation syncs.
CONFIGS = [('4k', 4096, 256, 0), ('4k-queue', 4096, 256, 1), ('4k-stream', 4096, 256, 2),
           ('1k', 1024, 192, 0), ('1k-queue', 1024, 192, 1)]


def fixture(path, block, mib):
    # Every byte is fixed (time, UUID, hash seed), so the fixture's digest in
    # the reference also detects a different mke2fs. The environment is
    # explicit: mke2fs prefers SOURCE_DATE_EPOCH, which nix-shell sets.
    with path.open('wb') as output:
        output.truncate(mib * 1024 * 1024)
    subprocess.run(['mkfs.ext2', '-q', '-F', '-b', str(block), '-I', '128', '-N', '16384', '-m', '0',
                    '-U', '6b1f6d0e-3c4a-4e0b-9d5c-0123456789ab',
                    '-E', 'root_owner=0:0,hash_seed=0f1e2d3c-4b5a-4978-8695-a4b3c2d1e0f9',
                    '-O', 'none,filetype,sparse_super', str(path)],
                   check=True, stderr=subprocess.DEVNULL, env={'E2FSPROGS_FAKE_TIME': '1700000000', 'PATH': os.environ['PATH']})


def main():
    binary = sys.argv[1]
    record = '--record' in sys.argv
    keep = Path(sys.argv[sys.argv.index('--keep') + 1]) if '--keep' in sys.argv else None
    failed = False
    with tempfile.TemporaryDirectory(prefix='brook-ext2-write-trace-') as temporary:
        work = keep or Path(temporary)
        work.mkdir(parents=True, exist_ok=True)
        for name, block, mib, mode in CONFIGS:
            image = Path(temporary) / f'{name}.img'
            fixture(image, block, mib)
            checkpoints = work / f'{name}.checkpoints'
            command = [binary, 'run', str(image), str(mode), '--checkpoints', str(checkpoints)]
            if keep:
                command += ['--dump', str(keep / f'{name}.trace')]
            ran = subprocess.run(command, timeout=600, capture_output=True, text=True)
            if ran.returncode:
                print(f'{name}: the workload failed ({ran.returncode})\n{ran.stderr}')
                return 1
            summary = ran.stdout.strip()
            subprocess.run(['e2fsck', '-fn', str(image) + '.out'], check=True, timeout=120, capture_output=True)
            got = summary + '\n' + checkpoints.read_text()
            reference = HERE / 'reference' / f'{name}.txt'
            if record:
                reference.write_text(got)
                print(f'{name}: recorded: {summary}')
                continue
            want = reference.read_text()
            if got == want:
                print(f'{name}: identical to the reference: {summary}')
                continue
            failed = True
            want_lines, got_lines = want.splitlines(), got.splitlines()
            print(f'{name}: TRACE DIFFERS FROM THE REFERENCE\n  reference: {want_lines[0]}\n  this run:  {got_lines[0]}')
            field = lambda line, key: next(part.split('=')[1] for part in line.split() if part.startswith(key + '='))
            if field(want_lines[0], 'fixture') != field(got_lines[0], 'fixture'):
                print('  the mkfs fixture itself differs (another e2fsprogs?): the comparison is void')
                continue
            last = 0
            for want_line, got_line in zip(want_lines[1:], got_lines[1:]):
                if want_line != got_line:
                    break
                last = int(want_line.split()[0])
            print(f'  the first differing record is in [{last}, {last + 512}); see the module docstring for the exact diff')
    return 1 if failed else 0


sys.exit(main())
