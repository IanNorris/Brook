#!/usr/bin/env python3
"""check_wire_schema.py refuses a userland binary whose wire marker differs from the kernel's."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_wire_schema as wires  # noqa: E402

GOOD = b'BROOK_SHELL_SCHEMA wire=33 hash=0123456789abcdef sections=67'
OTHER = b'BROOK_SHELL_SCHEMA wire=33 hash=fedcba9876543210 sections=68'


class CheckWireSchemaTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def file(self, name, *chunks):
        path = self.dir / name
        path.write_bytes(b'\x7fELF' + b'\0pad\0'.join(chunks) + b'\0')
        return path

    def test_matching(self):
        kernel = self.file('BROOK.elf', b'x', GOOD)
        shell = self.file('CWSHELL.ELF', GOOD, b'y')
        self.assertEqual(wires.check(kernel, {'CWSHELL.ELF': shell}), [])
        self.assertEqual(wires.require_matching_wires(kernel, {'CWSHELL.ELF': shell}),
                         {'CWSHELL.ELF': GOOD.decode()})

    def test_different_hash_fails(self):
        kernel = self.file('BROOK.elf', GOOD)
        shell = self.file('CWSHELL.ELF', OTHER)
        problems = wires.check(kernel, {'CWSHELL.ELF': shell})
        self.assertEqual(len(problems), 1)
        self.assertIn('Rebuild CWSHELL.ELF from the kernel commit', problems[0])
        with self.assertRaises(SystemExit):
            wires.require_matching_wires(kernel, {'CWSHELL.ELF': shell})

    def test_pre_wire33_shell_fails(self):
        kernel = self.file('BROOK.elf', GOOD)
        shell = self.file('CWSHELL.ELF', b'CLEARWATER_SHELL_HANDSHAKE_REJECT wire=%lu')
        self.assertIn('none (built before wire 33)', wires.check(kernel, {'CWSHELL.ELF': shell})[0])

    def test_kernel_without_marker_fails(self):
        kernel = self.file('BROOK.elf', b'old kernel')
        shell = self.file('CWSHELL.ELF', GOOD)
        self.assertIn('carries 0 schema markers', wires.check(kernel, {'CWSHELL.ELF': shell})[0])

    def test_unknown_binary_fails(self):
        kernel = self.file('BROOK.elf', GOOD)
        other = self.file('OTHER.ELF', GOOD)
        self.assertIn('no wire schema is known', wires.check(kernel, {'OTHER.ELF': other})[0])


if __name__ == '__main__':
    unittest.main()
