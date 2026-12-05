"""Use a deterministic public fixture seed to exercise the boot-pair wire format."""

import hashlib
import struct
import unittest

from nacl.signing import SigningKey

import signed_boot_pair as pair
import boot_compression


TEST_SIGNER = SigningKey(bytes(range(32)))  # public test fixture, never a release key
INVENTORY = b"brook-test-inventory\n"


def fixture():
    kernel = bytearray(128)
    initrd = bytearray(512)
    kernel[:7] = b"\x7fELF\x02\x01\x01"
    base = 0xffffffff80000000
    struct.pack_into("<HHIQQ", kernel, 16, 2, 62, 1, base + 120, 64)
    struct.pack_into("<HHH", kernel, 52, 64, 56, 1)
    struct.pack_into("<IIQQQQQ", kernel, 64, 1, 1, 0, base, 0, len(kernel), len(kernel))
    initrd[510:] = b"\x55\xaa"
    return bytes(kernel), bytes(initrd)


class SignedBootPair(unittest.TestCase):
    def setUp(self):
        self.kernel, self.initrd = fixture()
        self.key = TEST_SIGNER.verify_key.encode()
        self.raw = pair.make_manifest(pair.NORMAL, self.kernel, self.initrd, INVENTORY, TEST_SIGNER)

    def verify(self, data=None, role=pair.NORMAL, key=None):
        return pair.verify_manifest(self.raw if data is None else data,
                                    self.key if key is None else key, role)

    def test_normal_pair_and_inventory(self):
        seen = self.verify()
        self.assertEqual(seen.manifest_id, hashlib.sha256(self.raw).digest())
        self.assertEqual(seen.kernel_size, len(self.kernel))
        seen.verify_payloads(self.kernel, self.initrd)
        seen.verify_inventory(INVENTORY)
        with self.assertRaisesRegex(ValueError, "inventory hash mismatch"):
            seen.verify_inventory(INVENTORY + b"extra")
        with self.assertRaisesRegex(ValueError, "invalid inventory"):
            seen.verify_inventory(None)
        with self.assertRaisesRegex(ValueError, "kernel hash mismatch"):
            seen.verify_payloads(bytes(len(self.kernel)), self.initrd)
        with self.assertRaisesRegex(ValueError, "initrd hash mismatch"):
            seen.verify_payloads(self.kernel, bytes(len(self.initrd)))
        with self.assertRaisesRegex(ValueError, "payload size mismatch"):
            seen.verify_payloads(self.kernel + b"extra", self.initrd)

    def test_role_path_and_signature(self):
        recovery = pair.make_manifest(pair.RECOVERY, self.kernel, self.initrd, None, TEST_SIGNER)
        self.verify(recovery, pair.RECOVERY).verify_inventory(None)
        with self.assertRaisesRegex(ValueError, "role mismatch"):
            self.verify(recovery)
        with self.assertRaisesRegex(ValueError, "role mismatch"):
            self.verify(role=pair.RECOVERY)
        with self.assertRaisesRegex(ValueError, "invalid inventory"):
            pair.make_manifest(pair.RECOVERY, self.kernel, self.initrd, INVENTORY, TEST_SIGNER)
        with self.assertRaisesRegex(ValueError, "invalid inventory"):
            pair.make_manifest(pair.NORMAL, self.kernel, self.initrd, None, TEST_SIGNER)
        with self.assertRaisesRegex(ValueError, "manifest size mismatch"):
            self.verify(self.raw + b"data")
        with self.assertRaisesRegex(ValueError, "invalid boot manifest signature"):
            self.verify(key=SigningKey(bytes(reversed(range(32)))).verify_key.encode())

    def test_size_from_signed_record_only(self):
        forged = bytearray(self.raw)
        struct.pack_into("<Q", forged, 16, pair.KERNEL_MAX + 1)
        with self.assertRaisesRegex(ValueError, "invalid boot manifest signature"):
            self.verify(bytes(forged))
        header = bytes(forged[:pair.HEADER.size])
        confirmed = header + TEST_SIGNER.sign(pair.SIGN_DOMAIN + header).signature
        with self.assertRaisesRegex(ValueError, "payload size outside limits"):
            self.verify(confirmed)

    def test_compression_flag_authenticates_the_stored_wrapper(self):
        # A one-byte body is enough to test wire signatures and byte hashes.
        # The C++ loader fixture tests the wrapper and LZ4 decode separately.
        wrapper = boot_compression.MAGIC + bytes(boot_compression.PREFIX_SIZE - 8) + b"\xaa"
        signed = pair.make_manifest(pair.NORMAL, self.kernel, wrapper, INVENTORY,
                                    TEST_SIGNER, initrd_is_compressed=True)
        seen = self.verify(signed)
        self.assertTrue(seen.initrd_is_compressed)
        self.assertEqual(seen.initrd_size, len(wrapper))
        seen.verify_payloads(self.kernel, wrapper)
        with self.assertRaisesRegex(ValueError, "initrd hash mismatch"):
            seen.verify_payloads(self.kernel, wrapper[:-1] + b"\x55")
        with self.assertRaisesRegex(ValueError, "compression flag mismatch"):
            pair.make_manifest(pair.NORMAL, self.kernel, self.initrd, INVENTORY,
                               TEST_SIGNER, initrd_is_compressed=True)
        with self.assertRaisesRegex(ValueError, "compression flag mismatch"):
            pair.make_manifest(pair.NORMAL, self.kernel,
                               boot_compression.MAGIC + self.initrd[8:], INVENTORY, TEST_SIGNER)
        forged = bytearray(signed)
        struct.pack_into("<I", forged, 12, pair.INITRD_LZ4 | 2)
        with self.assertRaisesRegex(ValueError, "invalid boot manifest signature"):
            self.verify(bytes(forged))
        header = bytes(forged[:pair.HEADER.size])
        with self.assertRaisesRegex(ValueError, "invalid boot manifest format"):
            self.verify(header + TEST_SIGNER.sign(pair.SIGN_DOMAIN + header).signature)


if __name__ == "__main__":
    unittest.main()
