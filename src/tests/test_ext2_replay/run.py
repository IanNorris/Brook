"""Test bench for the ext2 driver: the same operations, tree, write order and
crash behaviour, whichever language the driver is written in.

    run.py <binary> check                 replay every list on every fixture and mode
    run.py <binary> power-cut [--full]    cut the power after device writes, repair, look at the files
    run.py <binary> faults [--full]       fail one allocation, or one device write, at every position
    run.py <binary> damage                damaged images (build the binary with the address sanitizer)
    run.py <binary> layouts               volumes of mkfs.ext2 in many sizes; bitmap bounds (same build)
    run.py <binary> known                 bugs of the C++ driver that a port must decide about
    run.py <binary> bench                 speed, and device commands per operation
    run.py - compare <log A> <log B>      the first difference between two log.bin files
    run.py <binary> record                write reference/cpp.json and the results in operations/*.ops

Options: --only <text> runs the matching cases; --keep <dir> keeps images and
logs; --variant <name> compares the write trace with reference/<name>.json
(default cpp). A second driver whose write order differs on purpose records its
own file; every entry in it must carry a "reason".

Operation lists hold one operation per line and its result after '# ='. Paths
start with '/'; other names are files kept open by 'open'. Writes contain a
pattern of the seed, their last argument, so model.py knows every byte.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import random
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import damage  # noqa: E402
import image  # noqa: E402
import known  # noqa: E402
from model import Model  # noqa: E402

MODES = {'direct': 0, 'queue': 1, 'stream': 2}
SYNCS = {'sync', 'fsync', 'osync'}


class List:
    """An operation list: [(line number, words, expected result)]."""

    def __init__(self, path):
        self.path, self.name, self.operations = path, path.stem, []
        for number, line in enumerate(path.read_text().splitlines(), 1):
            text, _, note = line.partition('#')
            if text.split():
                expected = note.strip().removeprefix('=').split()
                self.operations.append((number, text.split(), json.loads(expected[0]) if expected else None))

    def record(self, results):
        lines = self.path.read_text().splitlines()
        for number, words, _ in self.operations:
            lines[number - 1] = f'{" ".join(words)}  # = {results[number]}'
        self.path.write_text('\n'.join(lines) + '\n')


class Log:
    """log.bin (see main.cpp), device writes cut into filesystem blocks."""

    def __init__(self, path, block):
        self.data = Path(path).read_bytes()
        self.records, self.pieces, self.flushes = [], [], [0]
        self.done = []                       # (pieces written when it returned, line, result)
        at = 0
        while at < len(self.data):
            kind = chr(self.data[at])
            first, second = struct.unpack_from('<Qq', self.data, at + 1)
            at += 17
            if kind == 'W':
                self.records.append((kind, first, second, at))
                position = 0
                while position < second:
                    size = min(second - position, block - (first + position) % block)
                    self.pieces.append((first + position, size, at + position))
                    position += size
                at += second
            elif kind == 'F':
                self.records.append((kind, 0, 0, at))
                self.flushes.append(len(self.pieces))
            else:
                self.done.append((len(self.pieces), first, second))

    def digest(self):
        whole = hashlib.sha256()
        for kind, offset, length, at in self.records:
            whole.update(struct.pack('<cQQ', kind.encode(), offset, length) + self.data[at:at + length])
        writes = [r for r in self.records if r[0] == 'W']
        return dict(writes=len(writes), flushes=len(self.records) - len(writes), bytes=sum(r[2] for r in writes),
                    sha256=whole.hexdigest())


class Bench:
    def __init__(self, arguments, scratch):
        self.arguments, self.scratch = arguments, scratch
        self.lists = [List(p) for p in sorted((HERE / 'operations').glob('*.ops'))]
        self.failures, self.leftover_inodes = [], 0
        self.fixtures = {}

    def fail(self, text):
        self.failures.append(text)
        print('FAIL ' + text)

    def fixture(self, name):
        if name not in self.fixtures:
            self.fixtures[name] = self.scratch / f'fixture-{name}.img'
            image.make(self.fixtures[name], name)
        return self.fixtures[name]

    def cases(self):
        for operations in self.lists:
            for fixture in image.FIXTURES:
                for mode in MODES:
                    # cryptvol and the system disk always have the 4k layout.
                    name = f'{operations.name}/{fixture}/{mode}'
                    if (mode == 'direct' or fixture == '4k') and self.arguments.only in name:
                        yield name, operations, fixture, mode

    def replay(self, name, operations, fixture, mode, *options):
        out = (self.arguments.keep or self.scratch) / name.replace('/', '-')
        out.mkdir(parents=True, exist_ok=True)
        ran = subprocess.run([self.arguments.binary, 'replay', str(self.fixture(fixture)), str(operations.path), str(out),
                              str(MODES[mode]), *options], capture_output=True, text=True, timeout=300)
        if ran.returncode:
            return out, None, f'the driver stopped ({ran.returncode}): {ran.stderr[-1500:]}'
        results = {}
        for line in (out / 'results.txt').read_text().splitlines():
            key, *values = line.split()
            results[int(key) if key.isdigit() else key] = int(values[0]) if key != 'faults-left' else [v == '1' for v in values]
        return out, results, None

    # --- check -----------------------------------------------------------------------
    def check(self, record=False):
        path = HERE / 'reference' / f'{self.arguments.variant}.json'
        reference = json.loads(path.read_text()) if path.exists() and not record else {}
        traces, recorded = {}, set()
        for name, operations, fixture, mode in self.cases():
            out, results, error = self.replay(name, operations, fixture, mode)
            if error:
                self.fail(f'{name}: {error}')
                continue
            if record and operations.name not in recorded:
                operations.record(results)
                recorded.add(operations.name)
                operations.__init__(operations.path)
            model = Model()
            for number, words, expected in operations.operations:
                # How much fits on a full disk depends on the layout.
                varies = operations.name == 'full-disk' or (operations.name == 'names' and words[0] == 'list')
                if results[number] != expected and not varies:
                    self.fail(f'{name}: line {number} {" ".join(words)[:80]}: got {results[number]}, expected {expected}')
                model.apply(words, results[number])
            if results['unmount']:
                self.fail(f'{name}: unmount returned {results["unmount"]}')
            self.compare_trees(name, model.tree(), out / 'final.img')
            code, text = image.e2fsck(out / 'final.img', '-fn')
            if code:
                self.fail(f'{name}: e2fsck -fn {code}\n{text}')
            traces[name] = Log(out / 'log.bin', 4096).digest()
            want = reference.get(name)
            if not record and want is None:
                self.fail(f'{name}: no reference trace')
            elif not record and {k: v for k, v in want.items() if k != 'reason'} != traces[name]:
                self.fail(f'{name}: the write trace differs from reference/{self.arguments.variant}.json\n'
                          f'  reference {want}\n  this run  {traces[name]}\n  (replay both drivers with --keep, then: run.py - compare)')
            elif not record and self.arguments.variant != 'cpp' and not want.get('reason'):
                self.fail(f'{name}: reference/{self.arguments.variant}.json gives no reason for its trace')
        if record:
            path.parent.mkdir(exist_ok=True)
            path.write_text(json.dumps(traces, indent=1) + '\n')
        print(f'check: {len(traces)} replays, {sum(t["writes"] for t in traces.values())} device writes compared')

    def compare_trees(self, name, want, path, only=None):
        got = image.tree(path)
        for key in sorted(want.keys() | got.keys()):
            if want.get(key) != got.get(key):
                show = lambda node: node and (*node[:5], node[5] if node[0] != 'file' else f'{len(node[5])} bytes {hashlib.sha256(node[5]).hexdigest()[:8]}')
                self.fail(f'{name}: {key[:80]}: expected {show(want.get(key))}, on disk {show(got.get(key))}')

    # --- power-cut -------------------------------------------------------------------
    def power_cut(self):
        """Every device write is a point where the power may go. What is on the
        disk then is a prefix of the writes, or (drop) that prefix without a
        random half of what no flush had made durable."""
        # Lists with fewer writes than this are cut at every one of them.
        limit = 400 if self.arguments.full else 40
        path, baseline = HERE / 'reference' / 'power-cut.json', {}
        if path.exists():
            baseline = json.loads(path.read_text())
        summary = {}
        for name, operations, fixture, mode in self.cases():
            if not self.arguments.full and (fixture == '1k' or operations.name in ('groups', 'contents')):
                continue
            out, results, error = self.replay(name, operations, fixture, mode)
            if error:
                self.fail(f'{name}: {error}')
                continue
            log = Log(out / 'log.bin', 4096 if fixture != '1k' else 1024)
            points = sorted(random.Random(name).sample(range(len(log.pieces) + 1), min(limit, len(log.pieces) + 1)))
            states = self.promises(operations, results, log, mode)
            counts = dict(points=len(points), preen_refused=0, stale_data=0, drop_repair_failed=0, drop_lost=0)
            base = bytearray(self.fixture(fixture).read_bytes())
            current, applied, jobs = bytearray(base), 0, []
            with concurrent.futures.ThreadPoolExecutor(max_workers=self.arguments.jobs) as pool:
                for point in points:
                    while applied < point:
                        offset, size, at = log.pieces[applied]
                        current[offset:offset + size] = log.data[at:at + size]
                        applied += 1
                    promise = self.promise_at(states, point)
                    jobs.append(('prefix', point, pool.submit(self.crash, bytes(current), promise, f'{name.replace("/", "-")}-{point}')))
                    flushed = max(f for f in log.flushes if f <= point)
                    chance = random.Random(f'{name}{point}')
                    kept = [i for i in range(flushed, point) if chance.random() < 0.5]
                    if len(kept) < point - flushed:
                        lossy = bytearray(base)
                        for i in [*range(flushed), *kept]:
                            offset, size, at = log.pieces[i]
                            lossy[offset:offset + size] = log.data[at:at + size]
                        jobs.append(('drop', point, pool.submit(self.crash, bytes(lossy), promise, f'{name.replace("/", "-")}-{point}-drop')))
                    while sum(not job[2].done() for job in jobs) > 2 * self.arguments.jobs:
                        time.sleep(0.005)
            for kind, point, job in jobs:
                preen, stale, broken, lost = job.result()
                if kind == 'prefix':
                    counts['preen_refused'] += preen
                    counts['stale_data'] += bool(stale)
                    for text in broken + lost:
                        self.fail(f'{name}: power cut after write {point} of {len(log.pieces)}: {text}')
                else:
                    for text in (broken + lost) if self.arguments.keep else []:
                        print(f'  {name}: writes lost before cut {point} of {len(log.pieces)}: {text}')
                    counts['drop_repair_failed'] += bool(broken)
                    counts['drop_lost'] += bool(lost)
            summary[name] = counts
            print(f'{name}: {counts} of {len(log.pieces)} writes', flush=True)
            # Weaknesses of today's driver are counted, and may only shrink.
            allowed = baseline.get('full' if self.arguments.full else 'sample', {}).get(name)
            if allowed and not self.arguments.record:
                for key, value in counts.items():
                    if key != 'points' and value > allowed[key]:
                        self.fail(f'{name}: {key} rose from {allowed[key]} to {value}')
            elif not self.arguments.record:
                self.fail(f'{name}: no recorded baseline')
        if self.arguments.record:
            baseline['full' if self.arguments.full else 'sample'] = summary
            path.write_text(json.dumps(baseline, indent=1) + '\n')
        print(f'power-cut: {sum(c["points"] for c in summary.values())} cuts in {len(summary)} replays')

    @staticmethod
    def promises(operations, results, log, mode):
        """[(pieces when the sync returned, {name: contents}, {name: other names it may have})].
        A sync, fsync or O_SYNC write of this driver makes everything before it
        durable. What later operations change is taken out again below."""
        model, states, done = Model(), [], {line: pieces for pieces, line, _ in log.done}
        syncs = SYNCS | ({'log'} if mode == 'stream' else set())
        starts = 0
        for number, words, _ in operations.operations:
            nodes, names = model.apply(words, results[number])
            touched = {id(n) for n in nodes}
            for _, _, history in states:
                history.append((starts, touched, dict(model.paths), set(names)))
            if words[0] in syncs and results[number] >= 0:
                snapshot = {p: (id(n), bytes(n.data)) for p, n in model.paths.items() if n.kind == 'file'}
                model.keep = getattr(model, 'keep', []) + list(model.paths.values())   # ids stay unique
                states.append((done[number], snapshot, []))
            starts = done[number]
        return states

    @staticmethod
    def promise_at(states, point):
        """The files that must be whole after a cut here: {(names it may have): contents}."""
        reached = [s for s in states if s[0] <= point]
        if not reached:
            return {}
        _, snapshot, history = reached[-1]
        # Operations that had started before the cut may show, or not.
        begun = [h for h in history if h[0] <= point]
        changed = set().union(*(h[1] for h in begun)) if begun else set()
        places, gone = {}, set()
        for path, (node, _) in snapshot.items():
            places.setdefault(node, set()).add(path)
        for _, _, paths, _ in begun:
            alive = {}
            for path, n in paths.items():
                alive.setdefault(id(n), set()).add(path)
            for node in places:
                places[node] |= alive.get(node, set())
                if node not in alive:
                    gone.add(node)
        return {tuple(sorted(places[node])): data for node, data in snapshot.values() if node not in changed | gone}

    def crash(self, data, promise, label):
        """(preen refused, files with stale data, repair failures, broken promises)"""
        path = Path(self.arguments.shm) / f'brook-replay-{os.getpid()}-{label}.img'
        try:
            path.write_bytes(data)
            preen = image.e2fsck(path, '-p', '-f')[0] not in (0, 1)
            path.write_bytes(data)
            code, text = image.e2fsck(path, '-fy')
            broken, lost = [], []
            if code not in (0, 1):
                broken.append(f'e2fsck -fy {code}: {text[-600:]}')
            if 'ultiply-claimed' in text:
                broken.append('blocks claimed by more than one file')
            if code not in (0, 1):
                return preen, [], broken, lost
            tree = image.tree(path)
            found = {p: node[5] for p, node in tree.items() if node[0] == 'file'}
            for names, contents in promise.items():
                if contents not in [found.get(p) for p in names]:
                    lost.append(f'{names[0][:80]} was synced and is no longer whole')
            stale = [p for p, body in found.items() if image.STALE_RUN in body]
            return preen, stale, broken, lost
        finally:
            path.unlink(missing_ok=True)

    # --- faults ----------------------------------------------------------------------
    def faults(self):
        """The driver may refuse an operation; it may not stop, leak, damage the
        volume, or show bytes of another file."""
        budget = 10 ** 9 if self.arguments.full else 25
        total = 0
        for name, operations, fixture, mode in self.cases():
            if fixture != '4k' or (not self.arguments.full and mode == 'queue'):
                continue
            for option in ('--fail-allocation', '--fail-write'):
                # Double until none is left to fail, then spread the budget over them.
                last, error = 1, None
                while not error:
                    _, results, error = self.replay(f'{name}/probe', operations, fixture, mode, option, str(last))
                    if error or results['faults-left'][option == '--fail-write']:
                        break
                    last *= 2
                if error:
                    self.fail(f'{name}{option} {last}: {error}')
                step = max(1, last // budget)
                with concurrent.futures.ThreadPoolExecutor(max_workers=self.arguments.jobs) as pool:
                    list(pool.map(lambda at: self.one_fault(name, operations, fixture, mode, option, at), range(0, last, step)))
                total += len(range(0, last, step))
        print(f'faults: {total} replays with one fault each; {self.leftover_inodes} left an inode over (known.py, failed_create_leaves_inode)')

    @staticmethod
    def only_leftover_inodes(text):
        """Today's driver frees the number of an inode whose directory entry
        failed, but leaves its record on disk. Nothing else is excused."""
        complaints = [l for l in text.splitlines() if l.endswith(('? no', 'differences:')) or 'differences:' in l or 'ultiply' in l or ' count ' in l]
        allowed = ('Unattached', 'Connect to', 'Fix?', 'Inode bitmap differences')
        return 'Unattached' in text and all(l.startswith(allowed) for l in complaints)

    def one_fault(self, name, operations, fixture, mode, option, at):
        label = f'{name}{option} {at}'
        out, results, error = self.replay(f'{name}/{option}-{at}', operations, fixture, mode, option, str(at))
        if error:
            self.fail(f'{label}: {error}')
            return
        final = out / 'final.img'
        if option == '--fail-allocation':
            code, text = image.e2fsck(final, '-fn')
            if code and self.arguments.variant == 'cpp' and self.only_leftover_inodes(text):
                self.leftover_inodes += 1
            elif results['unmount'] or code:
                self.fail(f'{label}: unmount {results["unmount"]}, e2fsck -fn {code}\n{text[-800:]}')
        else:
            code, text = image.e2fsck(final, '-fy')
            if code not in (0, 1) or 'ultiply-claimed' in text:
                self.fail(f'{label}: e2fsck -fy {code}\n{text[-800:]}')
        if code in (0, 1):
            stale = [p for p, node in image.tree(final).items() if node[0] == 'file' and image.STALE_RUN in node[5]]
            if stale and option == '--fail-allocation':
                self.fail(f'{label}: stale disk contents in {stale}')
        if not self.arguments.keep:
            for path in out.iterdir():
                path.unlink()
            out.rmdir()

    # --- bench -----------------------------------------------------------------------
    def bench(self):
        path = self.scratch / 'bench.img'
        image.make_custom(path, 256 << 20, ['-b', '4096', '-I', '128', '-N', '16384', '-O', 'none,filetype,sparse_super,large_file'])
        report = {}
        for mode, number in MODES.items():
            runs = []
            for _ in range(5):
                ran = subprocess.run([self.arguments.binary, 'bench', str(path), str(number)], capture_output=True, text=True, check=True)
                runs.append([line.split() for line in ran.stdout.splitlines()])
            for rows in zip(*runs):
                values = [dict(part.split('=') for part in row[1:]) for row in rows]
                best = min(values, key=lambda v: float(v['ns_per_op']))
                report[f'{mode}/{rows[0][0]}'] = {k: float(v) for k, v in best.items()}
                print(f'{mode:7} {rows[0][0]:14} ' + '  '.join(f'{k} {v}' for k, v in best.items()))
        if self.arguments.record:
            (HERE / 'reference' / 'bench.json').write_text(json.dumps(report, indent=1) + '\n')


def compare(first, second):
    a, b = Log(first, 1 << 62), Log(second, 1 << 62)
    describe = lambda log, r: f'{r[0]} offset={r[1]} (block {r[1] // 4096} +{r[1] % 4096}) length={r[2]}'

    def line(log, index):
        before = sum(1 for r in log.records[:index] if r[0] == 'W')
        return next((number for pieces, number, _ in log.done if pieces > before), 'unmount')
    for index, (x, y) in enumerate(zip(a.records, b.records)):
        if x[:3] != y[:3] or a.data[x[3]:x[3] + x[2]] != b.data[y[3]:y[3] + y[2]]:
            print(f'record {index} differs\n  A (operation line {line(a, index)}): {describe(a, x)}\n  B (operation line {line(b, index)}): {describe(b, y)}')
            if x[:3] == y[:3]:
                at = next(i for i in range(x[2]) if a.data[x[3] + i] != b.data[y[3] + i])
                print(f'  first different byte at +{at}: {a.data[x[3] + at]:02x} and {b.data[y[3] + at]:02x}')
            return 1
    if len(a.records) != len(b.records):
        print(f'the first {min(len(a.records), len(b.records))} records agree; A has {len(a.records)}, B has {len(b.records)}')
        return 1
    print(f'identical: {len(a.records)} records')
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('binary')
    parser.add_argument('command', choices=['check', 'record', 'power-cut', 'faults', 'damage', 'layouts', 'known', 'bench', 'compare'])
    parser.add_argument('logs', nargs='*')
    parser.add_argument('--full', action='store_true')
    parser.add_argument('--record', action='store_true', help='power-cut and bench: write the baseline')
    parser.add_argument('--only', default='')
    parser.add_argument('--keep', type=Path)
    parser.add_argument('--variant', default='cpp')
    parser.add_argument('--part', default='1/1', help='damage: run only part i of n, for example 2/4')
    parser.add_argument('--jobs', type=int, default=4)
    parser.add_argument('--shm', default='/dev/shm' if os.path.isdir('/dev/shm') else tempfile.gettempdir())
    arguments = parser.parse_args()
    if arguments.command == 'compare':
        return compare(*arguments.logs)
    with tempfile.TemporaryDirectory(prefix='brook-ext2-replay-', dir=arguments.shm) as scratch:
        bench = Bench(arguments, Path(scratch))
        if arguments.command == 'record':
            bench.check(record=True)
        elif arguments.command == 'damage':
            damage.run(bench)
        elif arguments.command == 'layouts':
            damage.layouts(bench)
        elif arguments.command == 'known':
            known.run(bench)
        else:
            getattr(bench, arguments.command.replace('-', '_'))()
        print(f'{arguments.command}: ' + (f'{len(bench.failures)} FAILURES' if bench.failures else 'ok'))
        return 1 if bench.failures else 0


if __name__ == '__main__':
    sys.exit(main())
