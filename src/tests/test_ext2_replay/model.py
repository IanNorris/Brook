"""The expected tree after a list of operations, computed without the driver.

An operation that failed changes nothing; a write that stopped early counts for
the bytes it reported. The results themselves are checked against the list.
"""
import struct
from functools import lru_cache

MASK = (1 << 64) - 1


@lru_cache(maxsize=256)
def pattern(seed, offset, length):
    """The bytes main.cpp's Pattern() makes for this seed and range."""
    first, last = offset >> 3, (offset + length + 7) >> 3
    salt = seed * 0xc2b2ae3d27d4eb4f & MASK
    words = []
    for index in range(first, last):
        word = index * 0x9e3779b97f4a7c15 & MASK ^ salt
        words.append(word ^ (word >> 61) * 0x0101010101010101)
    start = offset - (first << 3)
    return struct.pack(f'<{len(words)}Q', *words)[start:start + length]


class Node:
    def __init__(self, kind, mode, target=None):
        self.kind, self.mode, self.uid, self.gid, self.links = kind, mode, 0, 0, 1
        self.data, self.target = bytearray(), target

    def put(self, offset, data):
        if len(self.data) < offset:
            self.data.extend(bytes(offset - len(self.data)))
        self.data[offset:offset + len(data)] = data


class Model:
    """paths maps every name to its node; two hard links share one node."""

    def __init__(self):
        self.paths = {'/': Node('dir', 0o755)}
        self.open = {}

    def node(self, path):
        if not path.startswith('/'):
            return self.open[path]
        node = self.paths[path]
        while node.kind == 'symlink':     # the lists only link to siblings and below
            path = path.rsplit('/', 1)[0] + '/' + node.target
            node = self.paths[path]
        return node

    def apply(self, words, result):
        """Returns (nodes whose bytes changed, names that changed)."""
        verb, args = words[0], words[1:]
        if result < 0 or verb in ('sync', 'background', 'fsync', 'verify', 'list'):
            return [], []
        if verb == 'open':
            self.open[args[0]] = self.node(args[1])
        elif verb == 'close':
            del self.open[args[0]]
        elif verb in ('create', 'fifo', 'socket', 'mkdir'):
            self.paths[args[0]] = Node({'create': 'file', 'mkdir': 'dir'}.get(verb, verb), int(args[1], 8))
            return [self.paths[args[0]]], [args[0]]
        elif verb == 'symlink':
            self.paths[args[0]] = Node('symlink', 0o777, args[1])
            return [self.paths[args[0]]], [args[0]]
        elif verb == 'link':
            node = self.paths[args[0]]
            node.links += 1
            self.paths[args[1]] = node
            return [], [args[1]]
        elif verb in ('unlink', 'rmdir'):
            node = self.paths.pop(args[0])
            node.links -= 1
            return [], [args[0]]
        elif verb == 'rename':
            old, new = args
            if self.paths.get(new) is self.paths[old]:
                return [], []
            if new in self.paths:
                self.paths[new].links -= 1
            moved = [p for p in self.paths if p == old or p.startswith(old + '/')]
            for path in moved:
                self.paths[new + path[len(old):]] = self.paths.pop(path)
            return [], moved + [new + path[len(old):] for path in moved]
        elif verb == 'chmod':
            self.paths[args[0]].mode = int(args[1], 8)
        elif verb == 'chown':
            node = self.paths[args[0]]
            node.uid, node.gid = int(args[1]), int(args[2])
            if node.kind == 'file':       # set-ID bits do not survive a new owner
                node.mode &= ~0o4000
                if node.mode & 0o010:
                    node.mode &= ~0o2000
        else:
            node = self.node(args[0])
            if verb in ('write', 'osync'):
                node.put(int(args[1]), pattern(int(args[3]), int(args[1]), result))
            elif verb in ('append', 'log'):
                node.put(len(node.data), pattern(int(args[2]), len(node.data), result))
            elif verb == 'fill':
                node.put(len(node.data), pattern(int(args[2]), len(node.data), result))
            elif verb == 'truncate':
                self.resize(node, int(args[1]))
            elif verb == 'allocate':
                self.resize(node, max(len(node.data), int(args[1]) + int(args[2])))
            else:
                raise ValueError(f'unknown operation {verb}')
            return [node], []
        return [], []

    @staticmethod
    def resize(node, size):
        if size < len(node.data):
            del node.data[size:]
        else:
            node.data.extend(bytes(size - len(node.data)))

    def tree(self):
        """{path: (kind, mode, uid, gid, links, contents or target)}"""
        out = {}
        for path, node in self.paths.items():
            if path == '/':
                continue
            links = node.links
            if node.kind == 'dir':
                links = 2 + sum(1 for p, n in self.paths.items() if n.kind == 'dir' and p != '/' and p.rsplit('/', 1)[0] == path)
            body = bytes(node.data) if node.kind == 'file' else node.target
            out[path] = (node.kind, node.mode, node.uid, node.gid, links, body)
        return out
