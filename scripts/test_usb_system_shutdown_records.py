#!/usr/bin/env python3
"""Host test for the p1 check of test_usb_system_qemu.py: the kernel's shutdown
records are accepted, every other new or changed file still fails. Needs
mtools, mkfs.fat and a C++ compiler (CXX); starts no virtual machine."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

import test_usb_system_qemu as fixture

ROOT = Path(__file__).resolve().parent.parent
BOOTS = ("0123456789abcdef0123456789abcdef", "fedcba9876543210fedcba9876543210", "11111111222222223333333344444444")
# The record comes from the kernel's own encoder, so a changed layout fails here.
ENCODER = """
#include "tpm_shutdown_log.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
int main(int, char** argv) {
    brook::TpmShutdownLog record{};
    record.sequence = std::strtoull(argv[1], nullptr, 10);
    std::memcpy(record.bootId, argv[2], 32);
    record.attempt.result = brook::TpmResult::Absent;
    uint8_t bytes[brook::TpmShutdownLogBytes];
    brook::TpmShutdownLogEncode(bytes, record);
    return std::fwrite(bytes, 1, sizeof(bytes), stdout) == sizeof(bytes) ? 0 : 1;
}
"""


class ShutdownRecords(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.directory.cleanup)
        cls.base = Path(cls.directory.name)
        (cls.base / "encode.cpp").write_text(ENCODER)
        cls.encoder = cls.base / "encode"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-iquote", ROOT / "src/kernel/src",
                        cls.base / "encode.cpp", "-o", cls.encoder], check=True)

    def record(self, sequence, boot):
        return subprocess.check_output([self.encoder, str(sequence), boot])

    def setUp(self):
        self.disk = self.base / f"{self._testMethodName}.raw"
        self.volume = f"{self.disk}@@{fixture.ESP_FIRST * fixture.SECTOR}"
        size = (fixture.BACKUP_FIRST + fixture.BACKUP_SECTORS + 2048) * fixture.SECTOR
        with self.disk.open("xb") as disk:
            disk.truncate(size)   # sparse; only p1 holds data
        fixture.run("mkfs.fat", "-F", "32", "--offset", str(fixture.ESP_FIRST), self.disk,
                    str(fixture.ESP_SECTORS // 2), stdout=subprocess.DEVNULL)
        self.put("SET.BIN", b"set")
        self.fresh = fixture.esp_files_digest(self.disk)

    def put(self, name, data):
        subprocess.run(["mcopy", "-o", "-i", self.volume, "-", f"::/{name}"], input=data, check=True)

    def digest(self, *boots):
        return fixture.esp_files_digest(self.disk, boots)

    def test_records_of_one_two_and_three_shutdowns(self):
        for sequence, boot in enumerate(BOOTS, 1):
            self.put(f"TPMSD{(sequence - 1) % 2}.BIN", self.record(sequence, boot))
            self.assertEqual(self.digest(*BOOTS[:sequence]), self.fresh)

    def test_extra_file_changes_the_digest(self):
        self.put("TPMSD0.BIN", self.record(1, BOOTS[0]))
        self.put("EXTRA.BIN", b"x")
        self.assertNotEqual(self.digest(BOOTS[0]), self.fresh)

    def test_changed_file_changes_the_digest(self):
        self.put("TPMSD0.BIN", self.record(1, BOOTS[0]))
        self.put("SET.BIN", b"sat")
        self.assertNotEqual(self.digest(BOOTS[0]), self.fresh)

    def test_record_in_a_subdirectory_changes_the_digest(self):
        self.put("TPMSD0.BIN", self.record(1, BOOTS[0]))
        fixture.run("mmd", "-i", self.volume, "::SUB")
        self.put("SUB/TPMSD0.BIN", self.record(1, BOOTS[0]))
        self.assertNotEqual(self.digest(BOOTS[0]), self.fresh)

    def refused(self, reason, *boots):
        with self.assertRaisesRegex(AssertionError, reason):
            self.digest(*boots)

    def test_every_damaged_byte_is_refused(self):
        good = self.record(1, BOOTS[0])
        for at in range(len(good)):
            damaged = bytearray(good)
            damaged[at] ^= 1
            with self.assertRaises(AssertionError, msg=f"byte {at}"):
                fixture.check_shutdown_record(bytes(damaged), 1, BOOTS[0], "record")

    def test_damaged_record_on_disk_is_refused(self):
        damaged = bytearray(self.record(1, BOOTS[0]))
        damaged[68] ^= 1
        self.put("TPMSD0.BIN", bytes(damaged))
        self.refused("checksum", BOOTS[0])

    def test_wrong_size_is_refused(self):
        self.put("TPMSD0.BIN", self.record(1, BOOTS[0]) + b"\0")
        self.refused("101 bytes", BOOTS[0])

    def test_record_of_another_boot_is_refused(self):
        self.put("TPMSD0.BIN", self.record(1, BOOTS[1]))
        self.refused("boot id", BOOTS[0])

    def test_missing_and_unexpected_records_are_refused(self):
        self.refused("shutdown records", BOOTS[0])
        self.put("TPMSD0.BIN", self.record(1, BOOTS[0]))
        self.refused("shutdown records")
        self.put("TPMSD1.BIN", self.record(2, BOOTS[1]))
        self.refused("shutdown records", BOOTS[0])


if __name__ == "__main__":
    unittest.main()
