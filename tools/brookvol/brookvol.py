#!/usr/bin/env python3
"""brookvol: host-only prototype of the Brook encrypted volume format (BRKVOL1).

Design: /data/Programming/Brook/notes/night-9dec/pq-encryption-design.md

This is a reference model for the key hierarchy and on-disk metadata, not a
production tool. Every primitive comes from a vetted library:

  * pyca/cryptography (OpenSSL): AES-256-XTS, AES-256-GCM, HKDF-SHA-512,
    Argon2id, ECDH/ECDSA P-384, SHA-384/512, HMAC-SHA-512.
  * liboqs (via ctypes, symbol-level calls only): ML-KEM-1024, ML-DSA-87.

The TPM factor uses SoftTpm, an explicit *simulation* that only models
"a per-machine sealed 32-byte secret released under a PCR policy". It does
not talk to any TPM.

Run it inside tools/brookvol/shell.nix (sets BROOKVOL_LIBOQS).
"""
from __future__ import annotations

import argparse
import contextlib
import ctypes
import ctypes.util
import getpass
import hashlib
import hmac
import json
import os
import struct
import sys
import unicodedata
import uuid as uuidlib
from dataclasses import dataclass, field

from cryptography.exceptions import InvalidSignature, InvalidTag
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.argon2 import Argon2id
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

# --------------------------------------------------------------------------
# Format constants (BRKVOL1, suite 1)
# --------------------------------------------------------------------------
MAGIC = b"BRKVOL1\0"
VERSION_MAJOR, VERSION_MINOR = 1, 0
COPY_BYTES = 64 * 1024            # one header copy
COPY_OFFSETS = (0, COPY_BYTES)    # two copies at the start of the partition
SLOT_REGION = 4096                # slots start here inside a copy
SLOT_BYTES = 4096
SLOT_COUNT = 8
DEFAULT_DATA_OFFSET = 16 * 1024 * 1024
SUITE_1 = 1   # AES-256-XTS-4096 data, HKDF-SHA-512, AES-256-GCM wraps,
              # Argon2id passphrases, ML-KEM-1024 + ECDH P-384 hybrid KEM
SECTOR_SHIFT = 12
UNIT = 1 << SECTOR_SHIFT
INTEGRITY_NONE = 0

FLAG_REENCRYPT = 1

# header field offsets
H_CHECKSUM = 448   # SHA-512, 64 bytes
H_MAC = 512        # HMAC-SHA-512 under the VMK-derived header key, 64 bytes
H_PREV_NONCE = 80  # 12 bytes: previous-epoch VMK wrap during re-encryption
H_PREV_CT = 92     # 48 bytes

# factor bits; a slot needs ALL of its factors (AND composition)
F_PASSPHRASE = 0x1
F_RECOVERY = 0x2
F_TPM = 0x4
F_KEM = 0x8
FACTOR_NAMES = {F_PASSPHRASE: "passphrase", F_RECOVERY: "recovery",
                F_TPM: "tpm", F_KEM: "hybrid-kem"}

# slot field offsets
S_STATE, S_FACTORS, S_UUID, S_LABEL, S_EPOCH = 0, 2, 4, 20, 52
S_KDF_SALT = 56
S_ARGON = 88          # m_kib u32, t u32, p u32
S_ARGON_SALT = 100
S_TPM_BIND = 132      # 16
S_TPM_BANK = 148      # u16 (0x000c = SHA-384 bank in this model)
S_TPM_MASK = 150      # u32 PCR selection
S_TPM_POLICY = 156    # 48: SHA-384 policy digest
S_TPM_LEN = 204       # u16
S_TPM_BLOB = 206      # up to 1008 bytes
TPM_BLOB_MAX = 1008
S_KEM_FPR = 1216      # SHA-384 of the recipient public key
S_KEM_ECDH = 1264     # 97-byte uncompressed P-384 ephemeral point
S_KEM_CT = 1368       # 1568-byte ML-KEM-1024 ciphertext
S_WRAP_NONCE = 2944
S_WRAP_CT = 2956      # 32-byte VMK + 16-byte tag
S_AAD_END = 2944

LBL = {
    "kek": b"BRKVOL1 kek",
    "xts": b"BRKVOL1 xts AES-256-XTS-4096",
    "hmac": b"BRKVOL1 header-mac",
    "prev": b"BRKVOL1 prev-vmk",
    "pass": b"BRKVOL1 passphrase",
    "rcheck": b"BRKVOL1 recovery-check",
    "kem": b"BRKVOL1 hybrid-kem ML-KEM-1024+ECDH-P384 v1",
    "kemkey": b"BRKKEM1\0",
}

ARGON_DEFAULT = (262144, 3, 4)   # 256 MiB, t=3, p=4; calibrate on the Dell


class BrookVolError(Exception):
    pass


# --------------------------------------------------------------------------
# Randomness. Production uses os.urandom; vectors use a seeded stream.
# --------------------------------------------------------------------------
class SystemRng:
    def bytes(self, n: int) -> bytes:
        return os.urandom(n)


class DetRng:
    """Deterministic byte stream for test vectors only (HKDF-SHA-512 expand)."""

    def __init__(self, seed: bytes):
        self.seed, self.counter = seed, 0

    def bytes(self, n: int) -> bytes:
        self.counter += 1
        return hkdf(self.seed, b"DetRng", struct.pack("<Q", self.counter), n)


# --------------------------------------------------------------------------
# Primitive wrappers (thin; no primitive is implemented here)
# --------------------------------------------------------------------------
def hkdf(ikm: bytes, salt: bytes, info: bytes, n: int) -> bytes:
    return HKDF(algorithm=hashes.SHA512(), length=n, salt=salt, info=info).derive(ikm)


def argon2id(secret: bytes, salt: bytes, m_kib: int, t: int, p: int, ad: bytes) -> bytes:
    return Argon2id(salt=salt, length=32, iterations=t, lanes=p,
                    memory_cost=m_kib, ad=ad).derive(secret)


def normalise_passphrase(text: str) -> bytes:
    return unicodedata.normalize("NFC", text).encode("utf-8")


def xts_unit(key64: bytes, unit: int, data: bytes, encrypt: bool) -> bytes:
    if len(data) != UNIT:
        raise BrookVolError("XTS data unit must be 4096 bytes")
    tweak = unit.to_bytes(16, "little")   # == dm-crypt plain64 with --iv-large-sectors
    c = Cipher(algorithms.AES(key64), modes.XTS(tweak))
    op = c.encryptor() if encrypt else c.decryptor()
    return op.update(data) + op.finalize()


def gcm_seal(key: bytes, nonce: bytes, pt: bytes, aad: bytes) -> bytes:
    return AESGCM(key).encrypt(nonce, pt, aad)


def gcm_open(key: bytes, nonce: bytes, ct: bytes, aad: bytes) -> bytes | None:
    try:
        return AESGCM(key).decrypt(nonce, ct, aad)
    except InvalidTag:
        return None


# --------------------------------------------------------------------------
# liboqs (ML-KEM-1024, ML-DSA-87) through exported symbols
# --------------------------------------------------------------------------
class Oqs:
    KEM_PK, KEM_SK, KEM_CT, KEM_SS = 1568, 3168, 1568, 32
    DSA_PK, DSA_SK, DSA_SIG = 2592, 4896, 4627
    _lib = None
    _cb = None

    @classmethod
    def lib(cls):
        if cls._lib is None:
            path = os.environ.get("BROOKVOL_LIBOQS") or ctypes.util.find_library("oqs")
            if not path:
                raise BrookVolError("liboqs not found; run inside tools/brookvol/shell.nix")
            cls._lib = ctypes.CDLL(path)
        return cls._lib

    @staticmethod
    def _ok(rc: int, what: str):
        if rc != 0:
            raise BrookVolError(f"liboqs {what} failed")

    @classmethod
    def kem_keypair(cls, seed64: bytes | None = None) -> tuple[bytes, bytes]:
        pk, sk = ctypes.create_string_buffer(cls.KEM_PK), ctypes.create_string_buffer(cls.KEM_SK)
        if seed64 is None:
            cls._ok(cls.lib().OQS_KEM_ml_kem_1024_keypair(pk, sk), "keypair")
        else:
            assert len(seed64) == 64
            cls._ok(cls.lib().OQS_KEM_ml_kem_1024_keypair_derand(pk, sk, seed64), "keypair")
        return pk.raw, sk.raw

    @classmethod
    def kem_encaps(cls, pk: bytes, seed32: bytes | None = None) -> tuple[bytes, bytes]:
        if len(pk) != cls.KEM_PK:
            raise BrookVolError("bad ML-KEM public key size")
        ct, ss = ctypes.create_string_buffer(cls.KEM_CT), ctypes.create_string_buffer(cls.KEM_SS)
        if seed32 is None:
            cls._ok(cls.lib().OQS_KEM_ml_kem_1024_encaps(ct, ss, pk), "encaps")
        else:
            assert len(seed32) == 32
            cls._ok(cls.lib().OQS_KEM_ml_kem_1024_encaps_derand(ct, ss, pk, seed32), "encaps")
        return ct.raw, ss.raw

    @classmethod
    def kem_decaps(cls, ct: bytes, sk: bytes) -> bytes:
        ss = ctypes.create_string_buffer(cls.KEM_SS)
        cls._ok(cls.lib().OQS_KEM_ml_kem_1024_decaps(ss, ct, sk), "decaps")
        return ss.raw   # implicit rejection: a bad ct yields a pseudorandom ss

    @classmethod
    @contextlib.contextmanager
    def deterministic(cls, rng: DetRng):
        """Route liboqs randomness through rng (test vectors only)."""
        cb_type = ctypes.CFUNCTYPE(None, ctypes.POINTER(ctypes.c_uint8), ctypes.c_size_t)

        def fill(buf, n):
            ctypes.memmove(buf, rng.bytes(n), n)
        cls._cb = cb_type(fill)
        cls.lib().OQS_randombytes_custom_algorithm(cls._cb)
        try:
            yield
        finally:
            cls._ok(cls.lib().OQS_randombytes_switch_algorithm(b"system"), "rng reset")
            cls._cb = None

    @classmethod
    def dsa_keypair(cls) -> tuple[bytes, bytes]:
        pk, sk = ctypes.create_string_buffer(cls.DSA_PK), ctypes.create_string_buffer(cls.DSA_SK)
        cls._ok(cls.lib().OQS_SIG_ml_dsa_87_keypair(pk, sk), "sig keypair")
        return pk.raw, sk.raw

    @classmethod
    def dsa_sign(cls, msg: bytes, ctx: bytes, sk: bytes) -> bytes:
        sig, n = ctypes.create_string_buffer(cls.DSA_SIG), ctypes.c_size_t(0)
        cls._ok(cls.lib().OQS_SIG_ml_dsa_87_sign_with_ctx_str(
            sig, ctypes.byref(n), msg, ctypes.c_size_t(len(msg)), ctx,
            ctypes.c_size_t(len(ctx)), sk), "sign")
        return sig.raw[:n.value]

    @classmethod
    def dsa_verify(cls, msg: bytes, sig: bytes, ctx: bytes, pk: bytes) -> bool:
        if len(pk) != cls.DSA_PK:
            return False
        return cls.lib().OQS_SIG_ml_dsa_87_verify_with_ctx_str(
            msg, ctypes.c_size_t(len(msg)), sig, ctypes.c_size_t(len(sig)), ctx,
            ctypes.c_size_t(len(ctx)), pk) == 0


# --------------------------------------------------------------------------
# Hybrid KEM: ML-KEM-1024 + ECDH P-384 (CNSA 2.0 + CNSA 1.0 transition pair)
# --------------------------------------------------------------------------
P384 = ec.SECP384R1()
P384_ORDER = int("ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf"
                 "581a0db248b0a77aecec196accc52973", 16)


def p384_from_bytes(raw48: bytes) -> ec.EllipticCurvePrivateKey:
    return ec.derive_private_key(int.from_bytes(raw48, "big") % (P384_ORDER - 1) + 1, P384)


def p384_point(key) -> bytes:
    pub = key.public_key() if hasattr(key, "public_key") else key
    return pub.public_bytes(serialization.Encoding.X962,
                            serialization.PublicFormat.UncompressedPoint)


@dataclass
class KemRecipient:
    ecdh: ec.EllipticCurvePrivateKey
    mlkem_pk: bytes
    mlkem_sk: bytes

    @classmethod
    def generate(cls, rng=None) -> "KemRecipient":
        if rng is None:
            pk, sk = Oqs.kem_keypair()
            return cls(ec.generate_private_key(P384), pk, sk)
        pk, sk = Oqs.kem_keypair(rng.bytes(64))
        return cls(p384_from_bytes(rng.bytes(48)), pk, sk)

    def public(self) -> bytes:
        return LBL["kemkey"] + p384_point(self.ecdh) + self.mlkem_pk

    def private_bytes(self) -> bytes:
        d = self.ecdh.private_numbers().private_value.to_bytes(48, "big")
        return b"BRKKEMS1" + d + self.mlkem_pk + self.mlkem_sk

    @classmethod
    def from_private(cls, raw: bytes) -> "KemRecipient":
        if raw[:8] != b"BRKKEMS1" or len(raw) != 8 + 48 + Oqs.KEM_PK + Oqs.KEM_SK:
            raise BrookVolError("bad KEM private key file")
        d = int.from_bytes(raw[8:56], "big")
        return cls(ec.derive_private_key(d, P384), raw[56:56 + Oqs.KEM_PK], raw[56 + Oqs.KEM_PK:])


def kem_split_public(pub: bytes) -> tuple[ec.EllipticCurvePublicKey, bytes]:
    if len(pub) != 8 + 97 + Oqs.KEM_PK or pub[:8] != LBL["kemkey"]:
        raise BrookVolError("bad hybrid KEM public key")
    return ec.EllipticCurvePublicKey.from_encoded_point(P384, pub[8:105]), pub[105:]


def kem_fingerprint(pub: bytes) -> bytes:
    return hashlib.sha384(pub).digest()


def _kem_combine(ss_m: bytes, ss_e: bytes, ct: bytes, eph: bytes, pub: bytes) -> bytes:
    # Secure if EITHER component is (dual-PRF style combiner over the whole
    # transcript, both shared secrets as IKM). SHA-2 only, per CNSA 2.0.
    transcript = hashlib.sha512(ct + eph + pub).digest()
    return hkdf(ss_m + ss_e, LBL["kem"], transcript, 64)


def kem_encapsulate(pub: bytes, rng=None) -> tuple[bytes, bytes, bytes]:
    peer_e, mlkem_pk = kem_split_public(pub)
    if rng is None:
        eph = ec.generate_private_key(P384)
        ct, ss_m = Oqs.kem_encaps(mlkem_pk)
    else:
        eph = p384_from_bytes(rng.bytes(48))
        ct, ss_m = Oqs.kem_encaps(mlkem_pk, rng.bytes(32))
    ss_e = eph.exchange(ec.ECDH(), peer_e)
    eph_pt = p384_point(eph)
    return _kem_combine(ss_m, ss_e, ct, eph_pt, pub), eph_pt, ct


def kem_decapsulate(rec: KemRecipient, eph_pt: bytes, ct: bytes) -> bytes:
    peer = ec.EllipticCurvePublicKey.from_encoded_point(P384, eph_pt)
    ss_e = rec.ecdh.exchange(ec.ECDH(), peer)
    ss_m = Oqs.kem_decaps(ct, rec.mlkem_sk)
    return _kem_combine(ss_m, ss_e, ct, eph_pt, rec.public())


# --------------------------------------------------------------------------
# Hybrid signatures: ML-DSA-87 (+ ECDSA P-384/SHA-384 during transition)
# --------------------------------------------------------------------------
SIG_MAGIC = b"BRKSIG1\0"
SIG_KEY_MAGIC = b"BRKSPK1\0"
SIG_DOMAIN = b"BRKSIG1 ML-DSA-87+ECDSA-P384\0"


@dataclass
class HybridSigner:
    ecdsa: ec.EllipticCurvePrivateKey
    mldsa_pk: bytes
    mldsa_sk: bytes

    @classmethod
    def generate(cls, rng=None) -> "HybridSigner":
        if rng is None:
            pk, sk = Oqs.dsa_keypair()
            return cls(ec.generate_private_key(P384), pk, sk)
        with Oqs.deterministic(rng):
            pk, sk = Oqs.dsa_keypair()
        return cls(p384_from_bytes(rng.bytes(48)), pk, sk)

    def public(self) -> bytes:
        return SIG_KEY_MAGIC + p384_point(self.ecdsa) + self.mldsa_pk

    def sign(self, msg: bytes, context: bytes, rng=None) -> bytes:
        bound = _sig_bound(self.public(), msg)
        if rng is None:
            mldsa = Oqs.dsa_sign(bound, context, self.mldsa_sk)
        else:
            with Oqs.deterministic(rng):
                mldsa = Oqs.dsa_sign(bound, context, self.mldsa_sk)
        ecdsa = self.ecdsa.sign(context + b"\0" + bound,
                                ec.ECDSA(hashes.SHA384(), deterministic_signing=True))
        return (SIG_MAGIC + struct.pack("<H", len(ecdsa)) + ecdsa +
                struct.pack("<H", len(mldsa)) + mldsa)


def _sig_bound(pub: bytes, msg: bytes) -> bytes:
    # Bind both component signatures to the full composite key (no stripping).
    return SIG_DOMAIN + hashlib.sha512(pub).digest() + hashlib.sha512(msg).digest()


def hybrid_verify(pub: bytes, msg: bytes, sig: bytes, context: bytes,
                  policy: str = "hybrid") -> bool:
    """policy: 'hybrid' (both must verify) or 'pq-only' (ML-DSA-87 alone; end state)."""
    if len(pub) != 8 + 97 + Oqs.DSA_PK or pub[:8] != SIG_KEY_MAGIC or sig[:8] != SIG_MAGIC:
        return False
    try:
        (n_e,) = struct.unpack_from("<H", sig, 8)
        ecdsa = sig[10:10 + n_e]
        (n_m,) = struct.unpack_from("<H", sig, 10 + n_e)
        mldsa = sig[12 + n_e:12 + n_e + n_m]
    except struct.error:
        return False
    if 12 + n_e + n_m != len(sig):
        return False
    bound = _sig_bound(pub, msg)
    if not Oqs.dsa_verify(bound, mldsa, context, pub[105:]):
        return False
    if policy == "pq-only":
        return True
    try:
        key = ec.EllipticCurvePublicKey.from_encoded_point(P384, pub[8:105])
        key.verify(ecdsa, context + b"\0" + bound, ec.ECDSA(hashes.SHA384()))
    except (InvalidSignature, ValueError):
        return False
    return True


# --------------------------------------------------------------------------
# Recovery key: 256-bit secret, Crockford base32, 14 groups of 4
# --------------------------------------------------------------------------
CROCKFORD = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"


def recovery_encode(secret: bytes) -> str:
    assert len(secret) == 32
    check = hashlib.sha512(LBL["rcheck"] + b"\x01" + secret).digest()[:2]
    n = int.from_bytes(b"\x01" + secret + check, "big")   # 280 bits
    chars = "".join(CROCKFORD[(n >> (5 * i)) & 31] for i in reversed(range(56)))
    return "-".join(chars[i:i + 4] for i in range(0, 56, 4))


def recovery_decode(text: str) -> bytes:
    s = text.upper().replace("-", "").replace(" ", "")
    s = s.translate(str.maketrans({"O": "0", "I": "1", "L": "1"}))
    if len(s) != 56 or any(c not in CROCKFORD for c in s):
        raise BrookVolError("recovery key must be 56 base32 characters")
    n = 0
    for c in s:
        n = (n << 5) | CROCKFORD.index(c)
    raw = n.to_bytes(35, "big")
    if raw[0] != 1:
        raise BrookVolError("unknown recovery key version")
    secret = raw[1:33]
    if not hmac.compare_digest(hashlib.sha512(LBL["rcheck"] + b"\x01" + secret).digest()[:2],
                               raw[33:]):
        raise BrookVolError("recovery key checksum mismatch (typo?)")
    return secret


# --------------------------------------------------------------------------
# SoftTpm: SIMULATION of a per-machine TPM sealed object with a PCR policy
# --------------------------------------------------------------------------
class SoftTpm:
    """Models TPM2_Create(sealed data, PolicyPCR) / TPM2_Unseal only.

    A real TPM keeps the storage seed internally and evaluates PolicyPCR
    against live PCRs. Here a machine seed plays the storage seed and the
    caller supplies 'current' PCR values. Never use this for real data.
    """

    def __init__(self, machine_seed: bytes, binding_id: bytes):
        self.seed, self.binding_id = machine_seed, binding_id
        self.pcrs: dict[int, bytes] = {i: bytes(48) for i in range(24)}

    def extend(self, index: int, data: bytes):
        self.pcrs[index] = hashlib.sha384(self.pcrs[index] + hashlib.sha384(data).digest()).digest()

    def policy_digest(self, mask: int) -> bytes:
        sel = b"".join(self.pcrs[i] for i in range(24) if mask >> i & 1)
        return hashlib.sha384(struct.pack("<I", mask) + sel).digest()

    def _key(self) -> bytes:
        return hkdf(self.seed, b"SoftTpm storage", b"sealed-object", 32)

    def seal(self, secret: bytes, mask: int, policy: bytes, rng) -> bytes:
        nonce = rng.bytes(12)
        return nonce + gcm_seal(self._key(), nonce, secret, policy)

    def unseal(self, blob: bytes, mask: int, policy: bytes) -> bytes | None:
        if not hmac.compare_digest(self.policy_digest(mask), policy):
            return None   # PolicyPCR mismatch
        return gcm_open(self._key(), blob[:12], blob[12:], policy)


# --------------------------------------------------------------------------
# Header and keyslots
# --------------------------------------------------------------------------
@dataclass
class Header:
    uuid: bytes
    data_offset: int
    data_bytes: int
    seqno: int = 0
    flags: int = 0
    epoch: int = 1
    reencrypt_ptr: int = 0
    prev_nonce: bytes = bytes(12)
    prev_ct: bytes = bytes(48)
    slots: list = field(default_factory=lambda: [bytes(SLOT_BYTES)] * SLOT_COUNT)

    def aad(self) -> bytes:
        # Immutable geometry/identity only: no seqno/flags/epoch/pointer.
        return (MAGIC + struct.pack("<HHI", VERSION_MAJOR, VERSION_MINOR, COPY_BYTES) + self.uuid +
                struct.pack("<HBBQQHH", SUITE_1, SECTOR_SHIFT, INTEGRITY_NONE,
                            self.data_offset, self.data_bytes, SLOT_COUNT, SLOT_BYTES))

    def pack(self, vmk: bytes) -> bytes:
        b = bytearray(COPY_BYTES)
        struct.pack_into("<8sHHIQ16sHBBIQQHHIQ", b, 0, MAGIC, VERSION_MAJOR, VERSION_MINOR,
                         COPY_BYTES, self.seqno, self.uuid, SUITE_1, SECTOR_SHIFT, INTEGRITY_NONE,
                         self.flags, self.data_offset, self.data_bytes, SLOT_COUNT, SLOT_BYTES,
                         self.epoch, self.reencrypt_ptr)
        b[H_PREV_NONCE:H_PREV_NONCE + 12] = self.prev_nonce
        b[H_PREV_CT:H_PREV_CT + 48] = self.prev_ct
        for i, s in enumerate(self.slots):
            b[SLOT_REGION + i * SLOT_BYTES:SLOT_REGION + (i + 1) * SLOT_BYTES] = s
        b[H_CHECKSUM:H_CHECKSUM + 64] = hashlib.sha512(bytes(b)).digest()
        b[H_MAC:H_MAC + 64] = hmac.new(header_mac_key(vmk, self), _mac_input(b), "sha512").digest()
        return bytes(b)

    @classmethod
    def parse(cls, b: bytes) -> "Header | None":
        """Structural parse + corruption checksum. Authenticity needs the VMK."""
        if len(b) != COPY_BYTES or b[:8] != MAGIC:
            return None
        z = bytearray(b)
        z[H_CHECKSUM:H_MAC + 64] = bytes(128)
        if not hmac.compare_digest(hashlib.sha512(bytes(z)).digest(), b[H_CHECKSUM:H_CHECKSUM + 64]):
            return None
        (magic, vmaj, vmin, hb, seq, uid, suite, shift, integ, flags, doff, dbytes, sc, sb,
         epoch, ptr) = struct.unpack_from("<8sHHIQ16sHBBIQQHHIQ", b, 0)
        if (vmaj, hb, suite, shift, integ, sc, sb) != (VERSION_MAJOR, COPY_BYTES, SUITE_1,
                                                       SECTOR_SHIFT, INTEGRITY_NONE,
                                                       SLOT_COUNT, SLOT_BYTES):
            return None   # unknown major/suite: refuse rather than guess
        if doff % UNIT or dbytes % UNIT or doff < 2 * COPY_BYTES:
            return None
        h = cls(uid, doff, dbytes, seq, flags, epoch, ptr,
                bytes(b[H_PREV_NONCE:H_PREV_NONCE + 12]), bytes(b[H_PREV_CT:H_PREV_CT + 48]),
                [bytes(b[SLOT_REGION + i * SLOT_BYTES:SLOT_REGION + (i + 1) * SLOT_BYTES])
                 for i in range(SLOT_COUNT)])
        h._raw = bytes(b)
        return h

    def mac_ok(self, vmk: bytes) -> bool:
        want = hmac.new(header_mac_key(vmk, self), _mac_input(self._raw), "sha512").digest()
        return hmac.compare_digest(want, self._raw[H_MAC:H_MAC + 64])


def _mac_input(b) -> bytes:
    z = bytearray(b)
    z[H_MAC:H_MAC + 64] = bytes(64)
    return bytes(z)


def header_mac_key(vmk: bytes, h: Header) -> bytes:
    return hkdf(vmk, h.uuid, LBL["hmac"], 64)


def xts_key(vmk: bytes, h: Header, epoch: int) -> bytes:
    k = hkdf(vmk, h.uuid, LBL["xts"] + struct.pack("<I", epoch), 64)
    if hmac.compare_digest(k[:32], k[32:]):
        raise BrookVolError("XTS key halves equal")   # 2^-256; FIPS IG check
    return k


@dataclass
class Factors:
    passphrase: str | None = None
    recovery: bytes | None = None
    tpm: SoftTpm | None = None
    kem: KemRecipient | None = None


@dataclass
class SlotView:
    index: int
    factors: int
    label: str
    epoch: int
    raw: bytes


def slot_view(i: int, raw: bytes) -> SlotView | None:
    if raw[S_STATE] != 1:
        return None
    (factors,) = struct.unpack_from("<H", raw, S_FACTORS)
    label = raw[S_LABEL:S_LABEL + 32].rstrip(b"\0").decode("utf-8", "replace")
    (epoch,) = struct.unpack_from("<I", raw, S_EPOCH)
    return SlotView(i, factors, label, epoch, raw)


def _factor_material(raw: bytes, h: Header, f: Factors, need: int) -> bytes | None:
    # Cheap presence checks first so a slot we cannot open never costs Argon2id.
    if ((need & F_PASSPHRASE and f.passphrase is None) or (need & F_RECOVERY and f.recovery is None)
            or (need & F_TPM and (f.tpm is None or
                                  f.tpm.binding_id != raw[S_TPM_BIND:S_TPM_BIND + 16]))
            or (need & F_KEM and (f.kem is None or
                                  kem_fingerprint(f.kem.public()) != raw[S_KEM_FPR:S_KEM_FPR + 48]))):
        return None
    parts = []
    if need & F_PASSPHRASE:
        if f.passphrase is None:
            return None
        m, t, p = struct.unpack_from("<III", raw, S_ARGON)
        if m < 8 or t < 1 or p < 1:
            return None
        secret = argon2id(normalise_passphrase(f.passphrase), raw[S_ARGON_SALT:S_ARGON_SALT + 32],
                          m, t, p, LBL["pass"] + h.uuid)
        parts.append((F_PASSPHRASE, secret))
    if need & F_RECOVERY:
        if f.recovery is None:
            return None
        parts.append((F_RECOVERY, f.recovery))
    if need & F_TPM:
        if f.tpm is None or f.tpm.binding_id != raw[S_TPM_BIND:S_TPM_BIND + 16]:
            return None
        (mask,) = struct.unpack_from("<I", raw, S_TPM_MASK)
        (n,) = struct.unpack_from("<H", raw, S_TPM_LEN)
        secret = f.tpm.unseal(raw[S_TPM_BLOB:S_TPM_BLOB + n], mask,
                              raw[S_TPM_POLICY:S_TPM_POLICY + 48])
        if secret is None:
            return None
        parts.append((F_TPM, secret))
    if need & F_KEM:
        if f.kem is None or kem_fingerprint(f.kem.public()) != raw[S_KEM_FPR:S_KEM_FPR + 48]:
            return None
        ss = kem_decapsulate(f.kem, raw[S_KEM_ECDH:S_KEM_ECDH + 97],
                             raw[S_KEM_CT:S_KEM_CT + Oqs.KEM_CT])
        parts.append((F_KEM, ss))
    return b"".join(struct.pack("<HH", bit, len(s)) + s for bit, s in parts)


def slot_kek(raw: bytes, h: Header, f: Factors) -> bytes | None:
    (need,) = struct.unpack_from("<H", raw, S_FACTORS)
    ikm = _factor_material(raw, h, f, need)
    if ikm is None:
        return None
    info = LBL["kek"] + h.uuid + struct.pack("<H", need) + raw[S_UUID:S_UUID + 16]
    return hkdf(ikm, raw[S_KDF_SALT:S_KDF_SALT + 32], info, 32)


def slot_aad(h: Header, index: int, raw: bytes) -> bytes:
    return h.aad() + bytes([index]) + raw[:S_AAD_END]


def unwrap_slot(h: Header, index: int, f: Factors) -> bytes | None:
    raw = h.slots[index]
    v = slot_view(index, raw)
    if v is None or v.epoch != h.epoch:
        return None
    kek = slot_kek(raw, h, f)
    if kek is None:
        return None
    return gcm_open(kek, raw[S_WRAP_NONCE:S_WRAP_NONCE + 12], raw[S_WRAP_CT:S_WRAP_CT + 48],
                    slot_aad(h, index, raw))


@dataclass
class SlotSpec:
    """What to enrol. Secrets for TPM/KEM are generated during enrolment."""
    factors: int
    label: str = ""
    passphrase: str | None = None
    argon: tuple = ARGON_DEFAULT
    recovery: bytes | None = None
    tpm: SoftTpm | None = None
    tpm_mask: int = (1 << 4) | (1 << 7) | (1 << 12)
    kem_public: bytes | None = None


def build_slot(h: Header, index: int, vmk: bytes, spec: SlotSpec, rng) -> tuple[bytes, Factors]:
    """Returns slot bytes and the Factors that unlock it (for self-check)."""
    s = bytearray(SLOT_BYTES)
    s[S_STATE] = 1
    struct.pack_into("<H", s, S_FACTORS, spec.factors)
    s[S_UUID:S_UUID + 16] = rng.bytes(16)
    lab = spec.label.encode("utf-8")[:32]
    s[S_LABEL:S_LABEL + len(lab)] = lab
    struct.pack_into("<I", s, S_EPOCH, h.epoch)
    s[S_KDF_SALT:S_KDF_SALT + 32] = rng.bytes(32)
    f = Factors()
    if spec.factors & F_PASSPHRASE:
        if not spec.passphrase:
            raise BrookVolError("passphrase factor needs a passphrase")
        struct.pack_into("<III", s, S_ARGON, *spec.argon)
        s[S_ARGON_SALT:S_ARGON_SALT + 32] = rng.bytes(32)
        f.passphrase = spec.passphrase
    if spec.factors & F_RECOVERY:
        if spec.recovery is None or len(spec.recovery) != 32:
            raise BrookVolError("recovery factor needs a 32-byte secret")
        f.recovery = spec.recovery
    if spec.factors & F_TPM:
        tpm = spec.tpm
        if tpm is None:
            raise BrookVolError("TPM factor needs a TPM")
        policy = tpm.policy_digest(spec.tpm_mask)
        blob = tpm.seal(rng.bytes(32), spec.tpm_mask, policy, rng)
        if len(blob) > TPM_BLOB_MAX:
            raise BrookVolError("sealed blob too large")
        s[S_TPM_BIND:S_TPM_BIND + 16] = tpm.binding_id
        struct.pack_into("<HI", s, S_TPM_BANK, 0x000C, spec.tpm_mask)
        s[S_TPM_POLICY:S_TPM_POLICY + 48] = policy
        struct.pack_into("<H", s, S_TPM_LEN, len(blob))
        s[S_TPM_BLOB:S_TPM_BLOB + len(blob)] = blob
        f.tpm = tpm
    if spec.factors & F_KEM:
        if spec.kem_public is None:
            raise BrookVolError("KEM factor needs a recipient public key")
        ss, eph, ct = kem_encapsulate(spec.kem_public, None if isinstance(rng, SystemRng) else rng)
        s[S_KEM_FPR:S_KEM_FPR + 48] = kem_fingerprint(spec.kem_public)
        s[S_KEM_ECDH:S_KEM_ECDH + 97] = eph
        s[S_KEM_CT:S_KEM_CT + Oqs.KEM_CT] = ct
        f.kem = _EncapsulatedOnly(spec.kem_public, ss)
    if spec.factors == 0 or spec.factors & ~0xF:
        raise BrookVolError("bad factor set")
    kek = _slot_kek_enrol(bytes(s), h, f)
    nonce = rng.bytes(12)
    s[S_WRAP_NONCE:S_WRAP_NONCE + 12] = nonce
    s[S_WRAP_CT:S_WRAP_CT + 48] = gcm_seal(kek, nonce, vmk, slot_aad(h, index, bytes(s)))
    return bytes(s), f


class _EncapsulatedOnly:
    """Encrypt side of the KEM slot: knows the shared secret, not the private key."""

    def __init__(self, pub: bytes, ss: bytes):
        self._pub, self.ss = pub, ss

    def public(self) -> bytes:
        return self._pub


def _slot_kek_enrol(raw: bytes, h: Header, f: Factors) -> bytes:
    if isinstance(f.kem, _EncapsulatedOnly):
        # Substitute the already-known KEM secret; decapsulation is not possible here.
        ss, real = f.kem.ss, f.kem
        try:
            f.kem = None
            (need,) = struct.unpack_from("<H", raw, S_FACTORS)
            ikm = _factor_material(raw, h, f, need & ~F_KEM) or b""
            parts = ikm + struct.pack("<HH", F_KEM, len(ss)) + ss
            # keep canonical ascending order: F_KEM is the highest bit
            info = LBL["kek"] + h.uuid + struct.pack("<H", need) + raw[S_UUID:S_UUID + 16]
            return hkdf(parts, raw[S_KDF_SALT:S_KDF_SALT + 32], info, 32)
        finally:
            f.kem = real
    kek = slot_kek(raw, h, f)
    if kek is None:
        raise BrookVolError("could not derive KEK during enrolment")
    return kek


# --------------------------------------------------------------------------
# Volume (an image file stands in for the partition)
# --------------------------------------------------------------------------
class Volume:
    def __init__(self, path: str, header: Header, vmk: bytes, slot: int):
        self.path, self.h, self.vmk, self.slot = path, header, vmk, slot

    # ---- header I/O ----
    @staticmethod
    def read_copies(path: str) -> list:
        with open(path, "rb") as fp:
            out = []
            for off in COPY_OFFSETS:
                fp.seek(off)
                out.append(Header.parse(fp.read(COPY_BYTES)))
            return out

    def commit(self):
        """Write seqno+1 to both copies, older copy first (torn-write safe)."""
        self.h.seqno += 1
        blob = self.h.pack(self.vmk)
        first = COPY_OFFSETS[self.h.seqno % 2]
        with open(self.path, "r+b") as fp:
            for off in (first, COPY_OFFSETS[1 - COPY_OFFSETS.index(first)]):
                fp.seek(off)
                fp.write(blob)
                fp.flush()
                os.fsync(fp.fileno())
        self.h = Header.parse(blob)

    # ---- lifecycle ----
    @classmethod
    def create(cls, path: str, data_bytes: int, specs: list, rng=None,
               data_offset: int = DEFAULT_DATA_OFFSET) -> "Volume":
        rng = rng or SystemRng()
        if data_bytes % UNIT or not specs:
            raise BrookVolError("data size must be a multiple of 4096 and a slot is required")
        h = Header(bytes(rng.bytes(16)), data_offset, data_bytes)
        vmk = rng.bytes(32)
        for i, spec in enumerate(specs):
            h.slots[i], _ = build_slot(h, i, vmk, spec, rng)
        with open(path, "wb") as fp:
            fp.truncate(data_offset + data_bytes)
        v = cls(path, h, vmk, 0)
        v.commit()
        return v

    @classmethod
    def unlock(cls, path: str, f: Factors) -> "Volume":
        copies = [c for c in cls.read_copies(path) if c is not None]
        if not copies:
            raise BrookVolError("no valid header copy")
        newest = max(copies, key=lambda c: c.seqno)
        # Only the newest checksum-valid copy is eligible. Falling back to an
        # older copy on MAC failure would let an attacker resurrect a removed slot.
        for i in range(SLOT_COUNT):
            vmk = unwrap_slot(newest, i, f)
            if vmk is not None:
                if not newest.mac_ok(vmk):
                    raise BrookVolError("header authentication failed (tampered header)")
                return cls(path, newest, vmk, i)
        raise BrookVolError("no keyslot matches the supplied factors")

    # ---- slot management (all require an unlocked volume) ----
    def add_slot(self, spec: SlotSpec, rng=None) -> int:
        rng = rng or SystemRng()
        free = [i for i, s in enumerate(self.h.slots) if s[S_STATE] != 1]
        if not free:
            raise BrookVolError("no free keyslot")
        i = free[0]
        self.h.slots[i], _ = build_slot(self.h, i, self.vmk, spec, rng)
        self.commit()
        return i

    def remove_slot(self, index: int):
        active = [i for i, s in enumerate(self.h.slots) if s[S_STATE] == 1]
        if index not in active:
            raise BrookVolError("slot not active")
        if len(active) == 1:
            raise BrookVolError("refusing to remove the last keyslot")
        self.h.slots[index] = bytes(SLOT_BYTES)   # zeroised in both copies by commit
        self.commit()

    def replace_slot(self, index: int, spec: SlotSpec, rng=None):
        """Rotate one slot's factor (e.g. change passphrase, new recovery key)."""
        rng = rng or SystemRng()
        if self.h.slots[index][S_STATE] != 1:
            raise BrookVolError("slot not active")
        self.h.slots[index], _ = build_slot(self.h, index, self.vmk, spec, rng)
        self.commit()

    def slots(self) -> list:
        return [v for i, s in enumerate(self.h.slots) if (v := slot_view(i, s))]

    # ---- data ----
    def _key_for(self, unit: int) -> bytes:
        if self.h.flags & FLAG_REENCRYPT and unit >= self.h.reencrypt_ptr:
            return xts_key(self._prev_vmk(), self.h, self.h.epoch - 1)
        return xts_key(self.vmk, self.h, self.h.epoch)

    def _prev_vmk(self) -> bytes:
        k = hkdf(self.vmk, self.h.uuid, LBL["prev"] + struct.pack("<I", self.h.epoch), 32)
        out = gcm_open(k, self.h.prev_nonce, self.h.prev_ct, self.h.aad())
        if out is None:
            raise BrookVolError("previous-epoch key unavailable")
        return out

    def units(self) -> int:
        return self.h.data_bytes // UNIT

    def read_unit(self, unit: int) -> bytes:
        if not 0 <= unit < self.units():
            raise BrookVolError("unit out of range")
        with open(self.path, "rb") as fp:
            fp.seek(self.h.data_offset + unit * UNIT)
            return xts_unit(self._key_for(unit), unit, fp.read(UNIT), False)

    def write_unit(self, unit: int, data: bytes):
        if not 0 <= unit < self.units():
            raise BrookVolError("unit out of range")
        ct = xts_unit(self._key_for(unit), unit, data, True)
        with open(self.path, "r+b") as fp:
            fp.seek(self.h.data_offset + unit * UNIT)
            fp.write(ct)

    # ---- VMK rotation (re-encryption) ----
    def rekey_begin(self, rewrap: dict, rng=None):
        """Start re-encryption under a new VMK.

        rewrap maps slot index -> SlotSpec for slots to carry forward (the
        caller must supply their factors; KEM slots need only the public key).
        Every other slot is dropped: it could only unwrap the old VMK.
        """
        rng = rng or SystemRng()
        if self.h.flags & FLAG_REENCRYPT:
            raise BrookVolError("re-encryption already in progress")
        if not rewrap:
            raise BrookVolError("at least one slot must survive a rekey")
        old_vmk, new_vmk = self.vmk, rng.bytes(32)
        self.h.epoch += 1
        self.h.flags |= FLAG_REENCRYPT
        self.h.reencrypt_ptr = 0
        k = hkdf(new_vmk, self.h.uuid, LBL["prev"] + struct.pack("<I", self.h.epoch), 32)
        self.h.prev_nonce = rng.bytes(12)
        self.h.prev_ct = gcm_seal(k, self.h.prev_nonce, old_vmk, self.h.aad())
        new_slots = [bytes(SLOT_BYTES)] * SLOT_COUNT
        for i, spec in rewrap.items():
            new_slots[i], _ = build_slot(self.h, i, new_vmk, spec, rng)
        self.h.slots, self.vmk = new_slots, new_vmk
        self.commit()

    def rekey_step(self, max_units: int | None = None, checkpoint: int = 64) -> bool:
        """Advance re-encryption; returns True when finished.

        Prototype limitation: a crash between rewriting unit p and the next
        checkpoint can leave units in [ptr, p] under the new key while the
        header still says old. Production needs a resilience hotzone
        (journal or checksum of the in-flight segment), see the design doc.
        """
        if not self.h.flags & FLAG_REENCRYPT:
            return True
        old = xts_key(self._prev_vmk(), self.h, self.h.epoch - 1)
        new = xts_key(self.vmk, self.h, self.h.epoch)
        done = 0
        with open(self.path, "r+b") as fp:
            while self.h.reencrypt_ptr < self.units():
                if max_units is not None and done >= max_units:
                    self.commit()
                    return False
                u = self.h.reencrypt_ptr
                fp.seek(self.h.data_offset + u * UNIT)
                pt = xts_unit(old, u, fp.read(UNIT), False)
                fp.seek(self.h.data_offset + u * UNIT)
                fp.write(xts_unit(new, u, pt, True))
                self.h.reencrypt_ptr += 1
                done += 1
                if done % checkpoint == 0:
                    fp.flush()
                    os.fsync(fp.fileno())
                    self.commit()
        self.h.flags &= ~FLAG_REENCRYPT
        self.h.reencrypt_ptr = 0
        self.h.prev_nonce, self.h.prev_ct = bytes(12), bytes(48)
        self.commit()
        return True


# --------------------------------------------------------------------------
# Test vectors
# --------------------------------------------------------------------------
VECTOR_ARGON = (8192, 2, 1)   # small, for fast tests only


def build_vectors(fixture_out: str | None = None) -> dict:
    """Deterministic known-answer data for the BRKVOL1 hierarchy.

    fixture_out: also write the vector image and the test-only SoftTpm
    secrets there (for the C reference implementation's ctest)."""
    import tempfile
    rng = DetRng(b"brookvol test vector seed v1")
    recovery_secret = rng.bytes(32)
    tpm = SoftTpm(rng.bytes(32), rng.bytes(16))
    tpm.extend(4, b"brook loader v1")
    tpm.extend(12, b"brook update authority v1")
    escrow = KemRecipient.generate(rng)
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "vec.img")
        specs = [
            SlotSpec(F_PASSPHRASE, "passphrase", passphrase="correct horse battery staple",
                     argon=VECTOR_ARGON),
            SlotSpec(F_RECOVERY, "recovery", recovery=recovery_secret),
            SlotSpec(F_TPM | F_PASSPHRASE, "rtx tpm+pin", passphrase="2468",
                     argon=VECTOR_ARGON, tpm=tpm),
            SlotSpec(F_KEM, "escrow", kem_public=escrow.public()),
        ]
        v = Volume.create(path, 16 * UNIT, specs, rng, data_offset=2 * COPY_BYTES)
        pattern = bytes((i * 7 + 3) & 0xFF for i in range(UNIT))
        v.write_unit(0, pattern)
        v.write_unit(5, pattern)
        with open(path, "rb") as fp:
            img = fp.read()
        h = v.h
        unit0 = img[h.data_offset:h.data_offset + UNIT]
        unit5 = img[h.data_offset + 5 * UNIT:h.data_offset + 6 * UNIT]
        keks = {}
        f_by_slot = [Factors(passphrase="correct horse battery staple"),
                     Factors(recovery=recovery_secret),
                     Factors(passphrase="2468", tpm=tpm),
                     Factors(kem=escrow)]
        for i, f in enumerate(f_by_slot):
            keks[str(i)] = slot_kek(h.slots[i], h, f).hex()
        signer = HybridSigner.generate(rng)
        manifest = b"brook update manifest example\n"
        sig = signer.sign(manifest, b"brook-update-manifest", rng)
        if fixture_out:
            with open(fixture_out + ".img", "wb") as fp:
                fp.write(img)
            with open(fixture_out + ".softtpm.json", "w") as fp:
                json.dump({"note": "SoftTpm simulation secrets for the vector image (test only)",
                           "machine_seed": tpm.seed.hex(), "binding_id": tpm.binding_id.hex(),
                           "recovery_secret": recovery_secret.hex()}, fp, indent=1)
        kem_rng = DetRng(b"brookvol kem vector")
        ss, eph, ct = kem_encapsulate(escrow.public(), kem_rng)
        return {
            "format": "BRKVOL1 suite 1",
            "seed": "brookvol test vector seed v1",
            "argon_params_m_t_p": list(VECTOR_ARGON),
            "passphrase": "correct horse battery staple",
            "pin": "2468",
            "recovery_key": recovery_encode(recovery_secret),
            "volume_uuid": h.uuid.hex(),
            "vmk": v.vmk.hex(),
            "xts_key_epoch1": xts_key(v.vmk, h, 1).hex(),
            "header_mac_key": header_mac_key(v.vmk, h).hex(),
            "header_copy_sha512": hashlib.sha512(img[:COPY_BYTES]).hexdigest(),
            "slot_kek": keks,
            "argon2id_passphrase_slot0": argon2id(
                normalise_passphrase("correct horse battery staple"),
                h.slots[0][S_ARGON_SALT:S_ARGON_SALT + 32], *VECTOR_ARGON,
                LBL["pass"] + h.uuid).hex(),
            "argon2id_salt_slot0": h.slots[0][S_ARGON_SALT:S_ARGON_SALT + 32].hex(),
            "data_pattern": "byte[i] = (7*i + 3) mod 256, 4096 bytes",
            "ciphertext_unit0_sha512": hashlib.sha512(unit0).hexdigest(),
            "ciphertext_unit0_first32": unit0[:32].hex(),
            "ciphertext_unit5_first32": unit5[:32].hex(),
            "kem_recipient_public_sha384": kem_fingerprint(escrow.public()).hex(),
            "kem_ecdh_ephemeral": eph.hex(),
            "kem_mlkem_ct_sha384": hashlib.sha384(ct).hexdigest(),
            "kem_combined_ss": ss.hex(),
            "sig_public_sha384": hashlib.sha384(signer.public()).hexdigest(),
            "sig_public": signer.public().hex(),
            "sig_manifest": manifest.decode(),
            "sig_context": "brook-update-manifest",
            "sig": sig.hex(),
        }


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------
def _secret_from_env(name: str, prompt: str) -> str:
    val = os.environ.get(name)
    return val if val is not None else getpass.getpass(prompt)


def _write_private(path: str, data: bytes):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as fp:
        fp.write(data)


def _factors(args) -> Factors:
    f = Factors()
    if getattr(args, "recovery", False):
        f.recovery = recovery_decode(_secret_from_env("BROOKVOL_RECOVERY", "Recovery key: "))
    elif getattr(args, "kem_key", None):
        with open(args.kem_key, "rb") as fp:
            f.kem = KemRecipient.from_private(fp.read())
    else:
        f.passphrase = _secret_from_env("BROOKVOL_PASSPHRASE", "Passphrase: ")
    return f


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("create", help="create an image with passphrase + recovery slots")
    c.add_argument("image")
    c.add_argument("--size-mib", type=int, default=64)
    c.add_argument("--argon", default=",".join(map(str, ARGON_DEFAULT)), help="m_kib,t,p")
    for name in ("info", "unlock"):
        p = sub.add_parser(name)
        p.add_argument("image")
        p.add_argument("--recovery", action="store_true")
        p.add_argument("--kem-key")
    p = sub.add_parser("change-passphrase")
    p.add_argument("image")
    p.add_argument("slot", type=int)
    p = sub.add_parser("rotate-recovery")
    p.add_argument("image")
    p.add_argument("slot", type=int)
    p = sub.add_parser("add-kem")
    p.add_argument("image")
    p.add_argument("public_key")
    p = sub.add_parser("remove-slot")
    p.add_argument("image")
    p.add_argument("slot", type=int)
    p = sub.add_parser("kem-keygen")
    p.add_argument("out_prefix")
    p = sub.add_parser("sig-keygen")
    p.add_argument("out_prefix")
    p = sub.add_parser("sign")
    p.add_argument("key")
    p.add_argument("file")
    p = sub.add_parser("verify")
    p.add_argument("public_key")
    p.add_argument("file")
    p.add_argument("signature")
    p.add_argument("--policy", choices=["hybrid", "pq-only"], default="hybrid")
    sub.add_parser("gen-vectors")
    p = sub.add_parser("gen-fixture", help="write the vector image for the C ctest")
    p.add_argument("out_prefix")
    args = ap.parse_args(argv)

    if args.cmd == "create":
        argon = tuple(int(x) for x in args.argon.split(","))
        pw = _secret_from_env("BROOKVOL_PASSPHRASE", "New passphrase: ")
        rec = os.urandom(32)
        Volume.create(args.image, args.size_mib << 20, [
            SlotSpec(F_PASSPHRASE, "passphrase", passphrase=pw, argon=argon),
            SlotSpec(F_RECOVERY, "recovery", recovery=rec)])
        print("Recovery key (write it down; shown once):")
        print(recovery_encode(rec))
        return 0
    if args.cmd in ("info", "unlock"):
        v = Volume.unlock(args.image, _factors(args))
        print(f"unlocked via slot {v.slot}; uuid {v.h.uuid.hex()} epoch {v.h.epoch} seq {v.h.seqno}")
        for s in v.slots():
            names = "+".join(n for b, n in FACTOR_NAMES.items() if s.factors & b)
            print(f"  slot {s.index}: {names:24} label={s.label!r}")
        return 0
    if args.cmd == "change-passphrase":
        v = Volume.unlock(args.image, Factors(passphrase=_secret_from_env(
            "BROOKVOL_PASSPHRASE", "Current passphrase: ")))
        new = _secret_from_env("BROOKVOL_NEW_PASSPHRASE", "New passphrase: ")
        old = struct.unpack_from("<III", v.h.slots[args.slot], S_ARGON)
        v.replace_slot(args.slot, SlotSpec(F_PASSPHRASE, "passphrase", passphrase=new, argon=old))
        print("passphrase slot rotated (old header copies may still exist on media: see design)")
        return 0
    if args.cmd == "rotate-recovery":
        v = Volume.unlock(args.image, Factors(passphrase=_secret_from_env(
            "BROOKVOL_PASSPHRASE", "Passphrase: ")))
        rec = os.urandom(32)
        v.replace_slot(args.slot, SlotSpec(F_RECOVERY, "recovery", recovery=rec))
        print(recovery_encode(rec))
        return 0
    if args.cmd == "add-kem":
        v = Volume.unlock(args.image, Factors(passphrase=_secret_from_env(
            "BROOKVOL_PASSPHRASE", "Passphrase: ")))
        with open(args.public_key, "rb") as fp:
            pub = fp.read()
        print("slot", v.add_slot(SlotSpec(F_KEM, "escrow", kem_public=pub)))
        return 0
    if args.cmd == "remove-slot":
        v = Volume.unlock(args.image, Factors(passphrase=_secret_from_env(
            "BROOKVOL_PASSPHRASE", "Passphrase: ")))
        v.remove_slot(args.slot)
        return 0
    if args.cmd == "kem-keygen":
        r = KemRecipient.generate()
        _write_private(args.out_prefix + ".kem.key", r.private_bytes())
        with open(args.out_prefix + ".kem.pub", "wb") as fp:
            fp.write(r.public())
        print("fingerprint", kem_fingerprint(r.public()).hex())
        return 0
    if args.cmd == "sig-keygen":
        s = HybridSigner.generate()
        d = s.ecdsa.private_numbers().private_value.to_bytes(48, "big")
        _write_private(args.out_prefix + ".sig.key", b"BRKSSK1\0" + d + s.mldsa_pk + s.mldsa_sk)
        with open(args.out_prefix + ".sig.pub", "wb") as fp:
            fp.write(s.public())
        return 0
    if args.cmd == "sign":
        raw = open(args.key, "rb").read()
        s = HybridSigner(ec.derive_private_key(int.from_bytes(raw[8:56], "big"), P384),
                         raw[56:56 + Oqs.DSA_PK], raw[56 + Oqs.DSA_PK:])
        sys.stdout.buffer.write(s.sign(open(args.file, "rb").read(), b"brook-update-manifest"))
        return 0
    if args.cmd == "verify":
        ok = hybrid_verify(open(args.public_key, "rb").read(), open(args.file, "rb").read(),
                           open(args.signature, "rb").read(), b"brook-update-manifest",
                           args.policy)
        print("OK" if ok else "BAD")
        return 0 if ok else 1
    if args.cmd == "gen-fixture":
        build_vectors(args.out_prefix)
        return 0
    if args.cmd == "gen-vectors":
        print(json.dumps(build_vectors(), indent=1))
        return 0
    return 2


if __name__ == "__main__":
    try:
        sys.exit(main())
    except BrookVolError as e:
        print(f"brookvol: {e}", file=sys.stderr)
        sys.exit(1)
