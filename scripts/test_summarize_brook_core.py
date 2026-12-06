#!/usr/bin/env python3
"""Exercise bounded metadata-only reading against small sparse Brook core fixtures."""

import os
import struct
import tempfile
import unittest
from unittest.mock import patch

import summarize_brook_core as core


def note(kind, value):
    return core.NOTE_HEADER.pack(5, len(value), kind) + b"CORE\0\0\0\0" + value + bytes(-len(value) % 4)


def thread(tid, pc):
    body = bytearray(336)
    struct.pack_into("<i", body, 32, tid)
    struct.pack_into("<QQQ", body, 112 + 15 * 8, 202, pc, 0x2b)
    return note(core.NT_PRSTATUS, body)


def mappings(overlap=False):
    first = core.FILE_ENTRY.pack(0x1000, 0x4000, 2)
    second = core.FILE_ENTRY.pack(0x2000, 0x3000, 1) if overlap else core.FILE_ENTRY.pack(0x5000, 0x7000, 4)
    return note(core.NT_FILE, core.FILE_HEADER.pack(2, 4096) + first + second + b"/private/game\0/nix/lib.so\0")


class CoreMetadata(unittest.TestCase):
    def check_core(self, notes):
        load = 0x200000
        offset = core.ELF_HEADER.size + 2 * core.PROGRAM_HEADER.size
        ident = b"\x7fELF\x02\x01\x01" + bytes(9)
        header = core.ELF_HEADER.pack(ident, 4, 62, 1, 0, core.ELF_HEADER.size, 0,
                                      0, core.ELF_HEADER.size, core.PROGRAM_HEADER.size, 2, 0, 0, 0)
        programs = (core.PROGRAM_HEADER.pack(4, 0, offset, 0, 0, len(notes), 0, 4)
                    + core.PROGRAM_HEADER.pack(1, 6, load, 0x1000, 0, 1 << 30, 1 << 30, 4096))
        with tempfile.TemporaryFile() as file:
            file.write(header + programs + notes)
            file.truncate(load + (1 << 30))
            file.flush()
            pread = os.pread

            def notes_only(fd, size, at):
                self.assertLessEqual(at + size, offset + len(notes))
                return pread(fd, size, at)

            with patch.object(core.os, "pread", notes_only):
                return core.summarize(file.fileno(), file.seek(0, os.SEEK_END))

    def test_reads_note_prefix_of_sparse_core_only(self):
        threads = self.check_core(thread(17, 0x2010) + thread(11, 0x9999) + mappings())
        self.assertEqual(threads[0]["mapping"], "unavailable")
        self.assertEqual(threads[1]["module"], "game")
        self.assertEqual(threads[1]["instruction_file_offset"], "0x3010")
        self.assertEqual(threads[1]["orig_rax"], "0xca")

    def test_brook_extended_program_count(self):
        notes = thread(17, 0x2010)
        ph_count = 0x10000
        shoff = core.ELF_HEADER.size + ph_count * core.PROGRAM_HEADER.size
        note_offset = shoff + core.SECTION_HEADER.size
        ident = b"\x7fELF\x02\x01\x01" + bytes(9)
        header = core.ELF_HEADER.pack(ident, 4, 62, 1, 0, core.ELF_HEADER.size, shoff, 0,
                                      core.ELF_HEADER.size, core.PROGRAM_HEADER.size, 0xffff,
                                      core.SECTION_HEADER.size, 1, 0)
        with tempfile.TemporaryFile() as file:
            file.write(header)
            file.write(core.PROGRAM_HEADER.pack(4, 0, note_offset, 0, 0, len(notes), 0, 4))
            file.seek(shoff)
            file.write(core.SECTION_HEADER.pack(0, 0, 0, 0, 0, 0, 0, ph_count, 0, 0))
            file.write(notes)
            file.flush()
            result, = core.summarize(file.fileno(), file.tell())
        self.assertEqual(result["tid"], 17)

    def test_overlapping_mappings_do_not_guess(self):
        result, = self.check_core(thread(17, 0x2100) + mappings(True))
        self.assertEqual(result["mapping"], "ambiguous")
        self.assertNotIn("module", result)

    def test_duplicate_tid_and_truncated_note(self):
        for notes in (thread(17, 0x2010) * 2, thread(17, 0x2010)[:-1]):
            with self.subTest(size=len(notes)), self.assertRaises(ValueError):
                self.check_core(notes)

    def test_duplicate_file_notes(self):
        with self.assertRaisesRegex(ValueError, "duplicate NT_FILE"):
            self.check_core(thread(17, 0x2010) + mappings() * 2)


if __name__ == "__main__":
    unittest.main()
