#!/usr/bin/env python3
"""Tests for the BRKVOL1 prototype. Run inside tools/brookvol/shell.nix:

    nix-shell tools/brookvol/shell.nix --run 'python3 -I tools/brookvol/test_brookvol.py -v'
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import brookvol as bv  # noqa: E402

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes  # noqa: E402

FAST = bv.VECTOR_ARGON
PATTERN = bytes((i * 7 + 3) & 0xFF for i in range(bv.UNIT))


def make_tpm(name: bytes) -> bv.SoftTpm:
    t = bv.SoftTpm(bv.hkdf(name, b"t", b"seed", 32), bv.hkdf(name, b"t", b"bind", 16))
    t.extend(4, b"brook loader v1")
    t.extend(12, b"brook update authority v1")
    return t


class Fixture(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="brookvol-")
        self.path = os.path.join(self.dir, "vol.img")
        self.rec = os.urandom(32)
        self.tpm_a = make_tpm(b"machine A")
        self.escrow = bv.KemRecipient.generate()
        self.vol = bv.Volume.create(self.path, 32 * bv.UNIT, [
            bv.SlotSpec(bv.F_PASSPHRASE, "pw", passphrase="hunter2 is long now", argon=FAST),
            bv.SlotSpec(bv.F_RECOVERY, "recovery", recovery=self.rec),
            bv.SlotSpec(bv.F_TPM | bv.F_PASSPHRASE, "A tpm+pin", passphrase="1234",
                        argon=FAST, tpm=self.tpm_a),
            bv.SlotSpec(bv.F_KEM, "escrow", kem_public=self.escrow.public()),
        ], data_offset=2 * bv.COPY_BYTES)
        for u in range(self.vol.units()):
            self.vol.write_unit(u, bytes([u]) * 16 + PATTERN[16:])

    def tearDown(self):
        shutil.rmtree(self.dir)

    def raw(self) -> bytearray:
        with open(self.path, "rb") as fp:
            return bytearray(fp.read())

    def put(self, data):
        with open(self.path, "wb") as fp:
            fp.write(data)

    def expect_unit(self, v, u):
        self.assertEqual(v.read_unit(u), bytes([u]) * 16 + PATTERN[16:])


class Vectors(unittest.TestCase):
    def test_known_answers_reproduce(self):
        with open(os.path.join(HERE, "vectors.json")) as fp:
            want = json.load(fp)
        self.assertEqual(bv.build_vectors(), want)

    def test_vector_signature(self):
        with open(os.path.join(HERE, "vectors.json")) as fp:
            v = json.load(fp)
        pub, sig = bytes.fromhex(v["sig_public"]), bytes.fromhex(v["sig"])
        msg, ctx = v["sig_manifest"].encode(), v["sig_context"].encode()
        self.assertTrue(bv.hybrid_verify(pub, msg, sig, ctx))
        self.assertTrue(bv.hybrid_verify(pub, msg, sig, ctx, "pq-only"))
        self.assertFalse(bv.hybrid_verify(pub, msg + b"x", sig, ctx))
        self.assertFalse(bv.hybrid_verify(pub, msg, sig, b"other-context"))
        # Corrupt only the ECDSA half: hybrid policy must reject, pq-only accepts.
        bad = bytearray(sig)
        bad[20] ^= 1
        self.assertFalse(bv.hybrid_verify(pub, msg, bytes(bad), ctx))
        self.assertTrue(bv.hybrid_verify(pub, msg, bytes(bad), ctx, "pq-only"))
        # Corrupt only the ML-DSA half: both policies reject.
        bad = bytearray(sig)
        bad[-10] ^= 1
        self.assertFalse(bv.hybrid_verify(pub, msg, bytes(bad), ctx))
        self.assertFalse(bv.hybrid_verify(pub, msg, bytes(bad), ctx, "pq-only"))

    def test_vector_unlock_by_recovery_key_string(self):
        with open(os.path.join(HERE, "vectors.json")) as fp:
            v = json.load(fp)
        secret = bv.recovery_decode(v["recovery_key"])
        self.assertEqual(len(secret), 32)

    @unittest.skipUnless(shutil.which("cc"), "no C compiler for the Monocypher cross-check")
    def test_monocypher_argon2id_matches(self):
        with open(os.path.join(HERE, "vectors.json")) as fp:
            v = json.load(fp)
        mono = os.path.join(HERE, "..", "..", "src", "third_party", "monocypher")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "check")
            subprocess.run(["cc", "-O2", "-I", mono, os.path.join(HERE, "argon2_monocypher_check.c"),
                            os.path.join(mono, "monocypher.c"), "-o", exe], check=True)
            ad = (bv.LBL["pass"] + bytes.fromhex(v["volume_uuid"])).hex()
            m, t, p = v["argon_params_m_t_p"]
            out = subprocess.run([exe, v["passphrase"], v["argon2id_salt_slot0"], ad,
                                  str(m), str(t), str(p)], check=True, capture_output=True,
                                 text=True).stdout.strip()
        self.assertEqual(out, v["argon2id_passphrase_slot0"])


@unittest.skipUnless(os.environ.get("BROOKVOL_VECTORS"), "cryptography-vectors not available")
class NistXts(unittest.TestCase):
    def rsp(self, sub):
        base = os.environ["BROOKVOL_VECTORS"]
        for root, _, files in os.walk(base):
            if root.endswith(os.path.join("XTS", sub)) and "XTSGenAES256.rsp" in files:
                return os.path.join(root, "XTSGenAES256.rsp")
        self.skipTest("XTS vector file missing")

    def cases(self, path):
        mode, case = None, {}
        with open(path) as fp:
            for line in fp:
                line = line.strip()
                if line in ("[ENCRYPT]", "[DECRYPT]"):
                    mode = line
                elif " = " in line:
                    k, val = line.split(" = ", 1)
                    case[k] = val
                    if k in ("CT", "PT") and "CT" in case and "PT" in case:
                        yield mode, case
                        case = {}

    def run_file(self, sub, tweak_of):
        n = 0
        for mode, c in self.cases(self.rsp(sub)):
            if int(c["DataUnitLen"]) % 8:
                continue   # bit-granular units are outside our 4096-byte use
            key, pt, ct = (bytes.fromhex(c[k]) for k in ("Key", "PT", "CT"))
            cipher = Cipher(algorithms.AES(key), modes.XTS(tweak_of(c)))
            if mode == "[ENCRYPT]":
                self.assertEqual(cipher.encryptor().update(pt), ct)
            else:
                self.assertEqual(cipher.decryptor().update(ct), pt)
            n += 1
        self.assertGreater(n, 100)

    def test_xts_aes256_hex_tweak(self):
        self.run_file("tweak-128hexstr", lambda c: bytes.fromhex(c["i"]))

    def test_xts_aes256_data_unit_sequence_number(self):
        # Proves the BRKVOL1 tweak convention: data-unit number, 128-bit little endian.
        self.run_file("tweak-dataunitseqno",
                      lambda c: int(c["DataUnitSeqNumber"]).to_bytes(16, "little"))


class Lifecycle(Fixture):
    def test_each_factor_unlocks(self):
        for f in (bv.Factors(passphrase="hunter2 is long now"), bv.Factors(recovery=self.rec),
                  bv.Factors(passphrase="1234", tpm=self.tpm_a), bv.Factors(kem=self.escrow)):
            v = bv.Volume.unlock(self.path, f)
            self.assertEqual(v.vmk, self.vol.vmk)
            self.expect_unit(v, 7)

    def test_wrong_factors_fail(self):
        for f in (bv.Factors(passphrase="hunter3"), bv.Factors(recovery=os.urandom(32)),
                  bv.Factors(passphrase="1235", tpm=self.tpm_a), bv.Factors(tpm=self.tpm_a),
                  bv.Factors(kem=bv.KemRecipient.generate())):
            with self.assertRaises(bv.BrookVolError):
                bv.Volume.unlock(self.path, f)

    def test_tpm_policy_binds_measured_boot(self):
        tampered = make_tpm(b"machine A")
        tampered.extend(4, b"attacker loader")
        with self.assertRaises(bv.BrookVolError):
            bv.Volume.unlock(self.path, bv.Factors(passphrase="1234", tpm=tampered))
        # Post-unlock cap: once the kernel extends PCR 12, the slot is closed.
        capped = make_tpm(b"machine A")
        capped.extend(12, b"brook cap: volume unlocked")
        with self.assertRaises(bv.BrookVolError):
            bv.Volume.unlock(self.path, bv.Factors(passphrase="1234", tpm=capped))

    def test_portable_disk_other_machine(self):
        tpm_b = make_tpm(b"machine B")
        with self.assertRaises(bv.BrookVolError):
            bv.Volume.unlock(self.path, bv.Factors(passphrase="1234", tpm=tpm_b))
        # Owner confirms locally with the passphrase, then enrols machine B.
        v = bv.Volume.unlock(self.path, bv.Factors(passphrase="hunter2 is long now"))
        i = v.add_slot(bv.SlotSpec(bv.F_TPM | bv.F_PASSPHRASE, "B tpm+pin", passphrase="9876",
                                   argon=FAST, tpm=tpm_b))
        vb = bv.Volume.unlock(self.path, bv.Factors(passphrase="9876", tpm=tpm_b))
        self.assertEqual(vb.slot, i)
        va = bv.Volume.unlock(self.path, bv.Factors(passphrase="1234", tpm=self.tpm_a))
        self.assertEqual(va.slot, 2)

    def test_change_passphrase_and_rotate_recovery(self):
        v = bv.Volume.unlock(self.path, bv.Factors(passphrase="hunter2 is long now"))
        v.replace_slot(0, bv.SlotSpec(bv.F_PASSPHRASE, "pw", passphrase="new words", argon=FAST))
        rec2 = os.urandom(32)
        v.replace_slot(1, bv.SlotSpec(bv.F_RECOVERY, "recovery", recovery=rec2))
        for f in (bv.Factors(passphrase="hunter2 is long now"), bv.Factors(recovery=self.rec)):
            with self.assertRaises(bv.BrookVolError):
                bv.Volume.unlock(self.path, f)
        self.expect_unit(bv.Volume.unlock(self.path, bv.Factors(passphrase="new words")), 3)
        self.expect_unit(bv.Volume.unlock(self.path, bv.Factors(recovery=rec2)), 3)

    def test_last_slot_cannot_be_removed(self):
        v = bv.Volume.unlock(self.path, bv.Factors(passphrase="hunter2 is long now"))
        for i in (1, 2, 3):
            v.remove_slot(i)
        with self.assertRaises(bv.BrookVolError):
            v.remove_slot(0)

    def test_data_units_are_position_bound(self):
        raw = self.raw()
        off = self.vol.h.data_offset
        raw[off:off + bv.UNIT], raw[off + bv.UNIT:off + 2 * bv.UNIT] = \
            raw[off + bv.UNIT:off + 2 * bv.UNIT], raw[off:off + bv.UNIT]
        self.put(raw)
        v = bv.Volume.unlock(self.path, bv.Factors(recovery=self.rec))
        self.assertNotEqual(v.read_unit(0)[:16], bytes([1]) * 16)   # swapped units decrypt to noise

    def test_xts_malleability_is_local(self):
        # Documented XTS property: a flipped ciphertext bit garbles one 16-byte
        # block and leaves the rest of the unit intact. No integrity without a MAC.
        raw = self.raw()
        raw[self.vol.h.data_offset + 5 * bv.UNIT + 100] ^= 1
        self.put(raw)
        got = bv.Volume.unlock(self.path, bv.Factors(recovery=self.rec)).read_unit(5)
        want = bytes([5]) * 16 + PATTERN[16:]
        diff = [i for i in range(bv.UNIT) if got[i] != want[i]]
        self.assertTrue(diff and min(diff) >= 96 and max(diff) < 112)


class Tamper(Fixture):
    def test_kdf_downgrade_rejected(self):
        raw = self.raw()
        for off in bv.COPY_OFFSETS:   # attacker rewrites both copies + checksums
            s = off + bv.SLOT_REGION + bv.S_ARGON
            raw[s:s + 12] = (8).to_bytes(4, "little") + (1).to_bytes(4, "little") * 2
            self._fix_checksum(raw, off)
        self.put(raw)
        with self.assertRaises(bv.BrookVolError):
            bv.Volume.unlock(self.path, bv.Factors(passphrase="hunter2 is long now"))

    def test_header_field_tamper_detected_by_mac(self):
        raw = self.raw()
        for off in bv.COPY_OFFSETS:
            raw[off + 44] ^= 0x80   # flags: not in any slot AAD
            self._fix_checksum(raw, off)
        self.put(raw)
        with self.assertRaisesRegex(bv.BrookVolError, "tampered"):
            bv.Volume.unlock(self.path, bv.Factors(recovery=self.rec))

    def test_torn_copy_falls_back(self):
        raw = self.raw()
        raw[100] ^= 1   # corrupt copy 0 without fixing its checksum
        self.put(raw)
        self.expect_unit(bv.Volume.unlock(self.path, bv.Factors(recovery=self.rec)), 2)

    def test_newest_copy_wins_over_stale(self):
        old_header = bytes(self.raw()[:bv.COPY_BYTES])
        v = bv.Volume.unlock(self.path, bv.Factors(recovery=self.rec))
        v.remove_slot(0)
        raw = self.raw()
        raw[bv.COPY_OFFSETS[1]:bv.COPY_OFFSETS[1] + bv.COPY_BYTES] = old_header  # one stale copy
        self.put(raw)
        with self.assertRaises(bv.BrookVolError):
            bv.Volume.unlock(self.path, bv.Factors(passphrase="hunter2 is long now"))

    def test_slot_removal_is_not_revocation_until_rekey(self):
        old_header = bytes(self.raw()[:bv.COPY_BYTES])
        v = bv.Volume.unlock(self.path, bv.Factors(recovery=self.rec))
        v.remove_slot(0)
        # An attacker holding an old header image restores BOTH copies.
        raw = self.raw()
        for off in bv.COPY_OFFSETS:
            raw[off:off + bv.COPY_BYTES] = old_header
        self.put(raw)
        resurrected = bv.Volume.unlock(self.path, bv.Factors(passphrase="hunter2 is long now"))
        self.assertEqual(resurrected.vmk, self.vol.vmk)   # documented weakness
        # After a VMK rekey, that old header's VMK no longer decrypts the data.
        cur = bv.Volume.unlock(self.path, bv.Factors(recovery=self.rec))
        cur.remove_slot(0)
        cur.rekey_begin({1: bv.SlotSpec(bv.F_RECOVERY, "recovery", recovery=self.rec)})
        self.assertTrue(cur.rekey_step())
        raw = self.raw()
        for off in bv.COPY_OFFSETS:
            raw[off:off + bv.COPY_BYTES] = old_header
        self.put(raw)
        stale = bv.Volume.unlock(self.path, bv.Factors(passphrase="hunter2 is long now"))
        self.assertNotEqual(stale.read_unit(4)[:16], bytes([4]) * 16)

    @staticmethod
    def _fix_checksum(raw, off):
        import hashlib
        z = bytearray(raw[off:off + bv.COPY_BYTES])
        z[bv.H_CHECKSUM:bv.H_MAC + 64] = bytes(128)
        raw[off + bv.H_CHECKSUM:off + bv.H_CHECKSUM + 64] = hashlib.sha512(bytes(z)).digest()


class Rekey(Fixture):
    def test_interrupted_rekey_resumes(self):
        v = bv.Volume.unlock(self.path, bv.Factors(passphrase="hunter2 is long now"))
        old_vmk = v.vmk
        v.rekey_begin({0: bv.SlotSpec(bv.F_PASSPHRASE, "pw", passphrase="hunter2 is long now",
                                      argon=FAST),
                       3: bv.SlotSpec(bv.F_KEM, "escrow", kem_public=self.escrow.public())})
        self.assertFalse(v.rekey_step(max_units=10, checkpoint=4))
        # "Crash": reopen from disk mid-way; both halves must read correctly.
        v2 = bv.Volume.unlock(self.path, bv.Factors(kem=self.escrow))
        self.assertNotEqual(v2.vmk, old_vmk)
        self.assertEqual(v2.h.reencrypt_ptr, 10)
        for u in (0, 9, 10, 31):
            self.expect_unit(v2, u)
        self.assertTrue(v2.rekey_step())
        v3 = bv.Volume.unlock(self.path, bv.Factors(passphrase="hunter2 is long now"))
        self.assertFalse(v3.h.flags & bv.FLAG_REENCRYPT)
        self.assertEqual(v3.h.epoch, 2)
        for u in range(v3.units()):
            self.expect_unit(v3, u)
        # Slots not carried forward (recovery, TPM) are gone.
        for f in (bv.Factors(recovery=self.rec), bv.Factors(passphrase="1234", tpm=self.tpm_a)):
            with self.assertRaises(bv.BrookVolError):
                bv.Volume.unlock(self.path, f)


class RecoveryKey(unittest.TestCase):
    def test_roundtrip_and_normalisation(self):
        s = os.urandom(32)
        text = bv.recovery_encode(s)
        self.assertEqual(len(text), 56 + 13)
        self.assertEqual(bv.recovery_decode(text), s)
        self.assertEqual(bv.recovery_decode(text.lower().replace("-", " ")), s)
        self.assertEqual(bv.recovery_decode(text.replace("0", "O").replace("1", "I")), s)

    def test_typos_detected(self):
        s = bytes(range(32))
        text = bv.recovery_encode(s)
        hits = 0
        for pos in range(len(text)):
            if text[pos] == "-":
                continue
            c = "2" if text[pos] != "2" else "3"
            try:
                bv.recovery_decode(text[:pos] + c + text[pos + 1:])
            except bv.BrookVolError:
                hits += 1
        self.assertGreaterEqual(hits, 54)   # 16-bit check; ~1 in 65536 slips


class HybridKem(unittest.TestCase):
    def test_roundtrip_and_component_binding(self):
        r = bv.KemRecipient.generate()
        ss, eph, ct = bv.kem_encapsulate(r.public())
        self.assertEqual(bv.kem_decapsulate(r, eph, ct), ss)
        bad_ct = bytearray(ct)
        bad_ct[0] ^= 1
        self.assertNotEqual(bv.kem_decapsulate(r, eph, bytes(bad_ct)), ss)
        other_eph = bv.p384_point(bv.ec.generate_private_key(bv.P384))
        self.assertNotEqual(bv.kem_decapsulate(r, other_eph, ct), ss)

    def test_private_key_serialisation(self):
        r = bv.KemRecipient.generate()
        r2 = bv.KemRecipient.from_private(r.private_bytes())
        self.assertEqual(r2.public(), r.public())


if __name__ == "__main__":
    unittest.main()
